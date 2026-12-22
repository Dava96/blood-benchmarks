#![forbid(unsafe_code)]

use std::cmp::Reverse;
use std::collections::{BinaryHeap, HashSet};
use std::env;
use std::fs::{self, File};
use std::io::{self, ErrorKind, Read, Write};
use std::net::{Ipv4Addr, SocketAddr, SocketAddrV4};
use std::process::ExitCode;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Condvar, Mutex, OnceLock};
use std::thread;
use std::time::{Duration, Instant};

use mio::net::{TcpListener, TcpStream};
use mio::{Events, Interest, Poll, Token, Waker};
use socket2::{Domain, Protocol, Socket, Type};

const IMPL_NAME: &str = "rust-mio";
const LISTENER_TOKEN: Token = Token(usize::MAX);
const WAKER_TOKEN: Token = Token(usize::MAX - 1);
const LISTEN_BACKLOG: i32 = 4096;
const EVENTS_CAP: usize = 4096;
const ACCEPT_BATCH: usize = 512;
const ACCEPT_TRANSIENT_LIMIT: usize = 64;
const CONNECT_BATCH: usize = 256;
const MAX_READS_PER_EVENT: usize = 16;
const MAX_HEADER_BYTES: usize = 16 * 1024;
const MAX_WS_PAYLOAD: usize = 65_536;
const POLL_MAX_WAIT: Duration = Duration::from_millis(1);
const WS_GUID: &[u8] = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

const RESP_200_CLOSE: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
const RESP_200_KA: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok";
const RESP_503_CLOSE: &[u8] =
    b"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 5\r\nConnection: close\r\n\r\nretry";

const RESP_KIND_CLOSE: u8 = 0;
const RESP_KIND_KA: u8 = 1;
const RESP_KIND_503: u8 = 2;
const RESP_KIND_STOP: u8 = 3;

const WS_OP_TEXT: u8 = 1;
const WS_OP_BINARY: u8 = 2;
const WS_OP_CLOSE: u8 = 8;
const WS_OP_PING: u8 = 9;
const WS_OP_PONG: u8 = 10;

// Linux errno values for non-portable transient checks (no libc dependency).
#[cfg(target_os = "linux")]
const EPROTO: i32 = 71;
#[cfg(target_os = "linux")]
const EINPROGRESS: i32 = 115;

#[derive(Clone, Copy, PartialEq, Eq)]
enum HttpMode {
    Barrier,
    Active,
    Reconnect,
    Delay,
}

impl HttpMode {
    fn parse(s: &str, allow_delay: bool) -> Option<Self> {
        match s {
            "barrier" => Some(Self::Barrier),
            "active" => Some(Self::Active),
            "reconnect" => Some(Self::Reconnect),
            "delay" if allow_delay => Some(Self::Delay),
            _ => None,
        }
    }

    fn as_str(self) -> &'static str {
        match self {
            Self::Barrier => "barrier",
            Self::Active => "active",
            Self::Reconnect => "reconnect",
            Self::Delay => "delay",
        }
    }
}

struct Shared {
    in_flight: AtomicU64,
    peak: AtomicU64,
    released: AtomicBool,
    stop: AtomicBool,
    completed: AtomicU64,
    failed: AtomicU64,
    frames_ok: AtomicU64,
    checksum: AtomicU64,
    ready_shards: AtomicUsize,
    ready_mu: Mutex<()>,
    ready_cv: Condvar,
    wakers: Vec<OnceLock<Waker>>,
}

impl Shared {
    fn new(shards: usize, initial_released: bool) -> Arc<Self> {
        let mut wakers = Vec::with_capacity(shards);
        for _ in 0..shards {
            wakers.push(OnceLock::new());
        }
        Arc::new(Self {
            in_flight: AtomicU64::new(0),
            peak: AtomicU64::new(0),
            released: AtomicBool::new(initial_released),
            stop: AtomicBool::new(false),
            completed: AtomicU64::new(0),
            failed: AtomicU64::new(0),
            frames_ok: AtomicU64::new(0),
            checksum: AtomicU64::new(0),
            ready_shards: AtomicUsize::new(0),
            ready_mu: Mutex::new(()),
            ready_cv: Condvar::new(),
            wakers,
        })
    }

    fn register_waker(&self, shard: usize, waker: Waker) {
        let _ = self.wakers[shard].set(waker);
    }

    fn wake_all(&self) {
        for slot in &self.wakers {
            if let Some(w) = slot.get() {
                let _ = w.wake();
            }
        }
    }

    fn mark_ready(&self) {
        self.ready_shards.fetch_add(1, Ordering::AcqRel);
        let _g = self.ready_mu.lock().unwrap();
        self.ready_cv.notify_all();
    }

    fn wait_all_ready(&self, shards: usize) {
        let mut g = self.ready_mu.lock().unwrap();
        while self.ready_shards.load(Ordering::Acquire) < shards
            && !self.stop.load(Ordering::Acquire)
        {
            g = self.ready_cv.wait(g).unwrap();
        }
    }

    #[inline]
    fn enter(&self) -> u64 {
        let cur = self.in_flight.fetch_add(1, Ordering::AcqRel).wrapping_add(1);
        self.peak.fetch_max(cur, Ordering::AcqRel);
        cur
    }

    #[inline]
    fn leave(&self) {
        self.in_flight.fetch_sub(1, Ordering::AcqRel);
    }

    #[inline]
    fn release(&self) {
        if !self.released.swap(true, Ordering::AcqRel) {
            self.wake_all();
        }
    }

    #[inline]
    fn is_released(&self) -> bool {
        self.released.load(Ordering::Acquire)
    }

    #[inline]
    fn trigger_stop(&self) {
        if !self.stop.swap(true, Ordering::AcqRel) {
            self.wake_all();
            let _g = self.ready_mu.lock().unwrap();
            self.ready_cv.notify_all();
        }
    }

    #[inline]
    fn is_stopped(&self) -> bool {
        self.stop.load(Ordering::Acquire)
    }
}

struct Slab<T> {
    entries: Vec<Option<T>>,
    free: Vec<usize>,
}

impl<T> Slab<T> {
    fn new() -> Self {
        Self {
            entries: Vec::new(),
            free: Vec::new(),
        }
    }

    fn insert(&mut self, val: T) -> usize {
        if let Some(idx) = self.free.pop() {
            self.entries[idx] = Some(val);
            idx
        } else {
            let idx = self.entries.len();
            self.entries.push(Some(val));
            idx
        }
    }

    #[inline]
    fn get(&self, idx: usize) -> Option<&T> {
        self.entries.get(idx).and_then(Option::as_ref)
    }

    #[inline]
    fn get_mut(&mut self, idx: usize) -> Option<&mut T> {
        self.entries.get_mut(idx).and_then(Option::as_mut)
    }

    fn remove(&mut self, idx: usize) -> Option<T> {
        let prev = self.entries.get_mut(idx)?.take();
        if prev.is_some() {
            self.free.push(idx);
        }
        prev
    }
}

#[inline]
fn loopback_addr(shard: usize, port: u16) -> SocketAddr {
    let last = 1u8 + (shard % 250) as u8;
    SocketAddr::V4(SocketAddrV4::new(Ipv4Addr::new(127, 0, 0, last), port))
}

fn bind_listener(addr: SocketAddr) -> io::Result<TcpListener> {
    let sock = Socket::new(Domain::IPV4, Type::STREAM, Some(Protocol::TCP))?;
    sock.set_reuse_address(true)?;
    sock.set_nonblocking(true)?;
    sock.bind(&addr.into())?;
    sock.listen(LISTEN_BACKLOG)?;
    Ok(TcpListener::from_std(sock.into()))
}

#[inline]
fn shard_share(total: u64, shards: u64, s: u64) -> u64 {
    let base = total / shards;
    let rem = total % shards;
    if s < rem { base + 1 } else { base }
}

#[inline]
fn mix64(x: u64) -> u64 {
    let z = x.wrapping_add(0x9e37_79b9_7f4a_7c15);
    let a = (z ^ (z >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
    let b = (a ^ (a >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
    b ^ (b >> 31)
}

#[inline]
fn checksum_tag(id: u64, val: u64) -> u64 {
    mix64(id ^ mix64(val))
}

#[inline]
fn free_if_empty(buf: &mut Vec<u8>) {
    if buf.is_empty() && buf.capacity() > 0 {
        *buf = Vec::new();
    }
}

#[inline]
fn is_transient_accept(err: &io::Error) -> bool {
    if matches!(
        err.kind(),
        ErrorKind::ConnectionAborted
            | ErrorKind::ConnectionReset
            | ErrorKind::Interrupted
            | ErrorKind::InvalidInput
    ) {
        return true;
    }
    #[cfg(target_os = "linux")]
    if err.raw_os_error() == Some(EPROTO) {
        return true;
    }
    false
}

#[inline]
fn is_connect_pending(err: &io::Error) -> bool {
    if err.kind() == ErrorKind::NotConnected || err.kind() == ErrorKind::WouldBlock {
        return true;
    }
    #[cfg(target_os = "linux")]
    if err.raw_os_error() == Some(EINPROGRESS) {
        return true;
    }
    false
}

fn find_head_end(data: &[u8]) -> Option<usize> {
    if data.len() < 4 {
        return None;
    }
    for i in 0..=data.len() - 4 {
        if data[i] == b'\r' && data[i + 1] == b'\n' && data[i + 2] == b'\r' && data[i + 3] == b'\n'
        {
            return Some(i + 4);
        }
    }
    None
}

fn parse_get_target(head: &[u8]) -> Option<&str> {
    let rest = head.strip_prefix(b"GET ")?;
    let sp = rest.iter().position(|&b| b == b' ')?;
    std::str::from_utf8(&rest[..sp]).ok()
}

fn parse_header_ci<'a>(head: &'a [u8], name_lower: &str) -> Option<&'a str> {
    let mut pos = 0;
    let mut first = true;
    while pos < head.len() {
        let end = head[pos..]
            .windows(2)
            .position(|w| w == b"\r\n")
            .map(|o| pos + o)
            .unwrap_or(head.len());
        let line = &head[pos..end];
        pos = (end + 2).min(head.len());
        if first {
            first = false;
            continue;
        }
        if let Some(col) = line.iter().position(|&b| b == b':') {
            let k = std::str::from_utf8(&line[..col]).ok()?.trim();
            if k.eq_ignore_ascii_case(name_lower) {
                return Some(std::str::from_utf8(&line[col + 1..]).ok()?.trim());
            }
        }
    }
    None
}

// --- Inline RFC 3174 SHA-1 and RFC 4648 Base64 (no extra crates) ---

fn sha1(parts: &[&[u8]]) -> [u8; 20] {
    let mut h: [u32; 5] = [
        0x6745_2301,
        0xefcd_ab89,
        0x98ba_dcfe,
        0x1032_5476,
        0xc3d2_e1f0,
    ];
    let mut block = [0u8; 64];
    let mut filled = 0usize;
    let mut total_len = 0u64;

    let compress = |h: &mut [u32; 5], blk: &[u8; 64]| {
        let mut w = [0u32; 80];
        for i in 0..16 {
            let o = i * 4;
            w[i] = u32::from_be_bytes([blk[o], blk[o + 1], blk[o + 2], blk[o + 3]]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }
        let [mut a, mut b, mut c, mut d, mut e] = *h;
        for (i, &wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | ((!b) & d), 0x5a82_7999u32),
                20..=39 => (b ^ c ^ d, 0x6ed9_eba1u32),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8f1b_bcdcu32),
                _ => (b ^ c ^ d, 0xca62_c1d6u32),
            };
            let temp = a
                .rotate_left(5)
                .wrapping_add(f)
                .wrapping_add(e)
                .wrapping_add(k)
                .wrapping_add(wi);
            e = d;
            d = c;
            c = b.rotate_left(30);
            b = a;
            a = temp;
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
    };

    for &part in parts {
        total_len = total_len.wrapping_add(part.len() as u64);
        let mut p = part;
        if filled > 0 {
            let take = p.len().min(64 - filled);
            block[filled..filled + take].copy_from_slice(&p[..take]);
            filled += take;
            p = &p[take..];
            if filled == 64 {
                compress(&mut h, &block);
                filled = 0;
            }
        }
        while p.len() >= 64 {
            let blk: &[u8; 64] = p[..64].try_into().unwrap();
            compress(&mut h, blk);
            p = &p[64..];
        }
        if !p.is_empty() {
            block[..p.len()].copy_from_slice(p);
            filled = p.len();
        }
    }

    block[filled] = 0x80;
    filled += 1;
    if filled > 56 {
        block[filled..64].fill(0);
        compress(&mut h, &block);
        filled = 0;
    }
    block[filled..56].fill(0);
    let bit_len = total_len.wrapping_mul(8);
    block[56..64].copy_from_slice(&bit_len.to_be_bytes());
    compress(&mut h, &block);

    let mut out = [0u8; 20];
    for (i, word) in h.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
    }
    out
}

const B64: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

fn base64_encode_16(src: &[u8; 16]) -> [u8; 24] {
    let mut out = [b'='; 24];
    for i in 0..5 {
        let s = i * 3;
        let d = i * 4;
        let n = ((src[s] as u32) << 16) | ((src[s + 1] as u32) << 8) | (src[s + 2] as u32);
        out[d] = B64[((n >> 18) & 63) as usize];
        out[d + 1] = B64[((n >> 12) & 63) as usize];
        out[d + 2] = B64[((n >> 6) & 63) as usize];
        out[d + 3] = B64[(n & 63) as usize];
    }
    let last = (src[15] as u32) << 16;
    out[20] = B64[((last >> 18) & 63) as usize];
    out[21] = B64[((last >> 12) & 63) as usize];
    out
}

fn base64_encode_20(src: &[u8; 20]) -> [u8; 28] {
    let mut out = [b'='; 28];
    for i in 0..6 {
        let s = i * 3;
        let d = i * 4;
        let n = ((src[s] as u32) << 16) | ((src[s + 1] as u32) << 8) | (src[s + 2] as u32);
        out[d] = B64[((n >> 18) & 63) as usize];
        out[d + 1] = B64[((n >> 12) & 63) as usize];
        out[d + 2] = B64[((n >> 6) & 63) as usize];
        out[d + 3] = B64[(n & 63) as usize];
    }
    let last = ((src[18] as u32) << 16) | ((src[19] as u32) << 8);
    out[24] = B64[((last >> 18) & 63) as usize];
    out[25] = B64[((last >> 12) & 63) as usize];
    out[26] = B64[((last >> 6) & 63) as usize];
    out
}

fn ws_accept_key(key: &[u8]) -> [u8; 28] {
    let digest = sha1(&[key, WS_GUID]);
    base64_encode_20(&digest)
}

#[inline]
fn ws_nonce_for(id: u64) -> [u8; 16] {
    let lo = mix64(id.wrapping_add(0x1234));
    let hi = mix64(lo ^ 0x5678);
    let mut out = [0u8; 16];
    out[..8].copy_from_slice(&lo.to_le_bytes());
    out[8..].copy_from_slice(&hi.to_le_bytes());
    out
}

#[inline]
fn ws_mask_for(id: u64, round: u64) -> [u8; 4] {
    let m = mix64(id ^ mix64(round.wrapping_add(1)));
    let b = (m as u32).to_le_bytes();
    if b == [0, 0, 0, 0] {
        [1, 2, 3, 4]
    } else {
        b
    }
}

enum WsDecoded {
    Incomplete,
    Frame {
        opcode: u8,
        mask: Option<[u8; 4]>,
        payload_start: usize,
        payload_end: usize,
        consumed: usize,
    },
    Invalid,
}

fn ws_decode_frame(buf: &[u8], max_payload: usize) -> WsDecoded {
    if buf.len() < 2 {
        return WsDecoded::Incomplete;
    }
    let b0 = buf[0];
    let b1 = buf[1];
    let opcode = b0 & 0x0f;
    let masked = (b1 & 0x80) != 0;
    let len7 = b1 & 0x7f;
    let (payload_len, hdr_len) = if len7 <= 125 {
        (len7 as u64, 2usize)
    } else if len7 == 126 {
        if buf.len() < 4 {
            return WsDecoded::Incomplete;
        }
        (u16::from_be_bytes([buf[2], buf[3]]) as u64, 4usize)
    } else {
        if buf.len() < 10 {
            return WsDecoded::Incomplete;
        }
        let v = u64::from_be_bytes([
            buf[2], buf[3], buf[4], buf[5], buf[6], buf[7], buf[8], buf[9],
        ]);
        if (v >> 63) != 0 {
            return WsDecoded::Invalid;
        }
        (v, 10usize)
    };
    if payload_len > max_payload as u64 {
        return WsDecoded::Invalid;
    }
    let plen = payload_len as usize;
    let (mask, payload_start) = if masked {
        if buf.len() < hdr_len + 4 {
            return WsDecoded::Incomplete;
        }
        (
            Some([
                buf[hdr_len],
                buf[hdr_len + 1],
                buf[hdr_len + 2],
                buf[hdr_len + 3],
            ]),
            hdr_len + 4,
        )
    } else {
        (None, hdr_len)
    };
    let consumed = payload_start + plen;
    if buf.len() < consumed {
        return WsDecoded::Incomplete;
    }
    WsDecoded::Frame {
        opcode,
        mask,
        payload_start,
        payload_end: consumed,
        consumed,
    }
}

fn ws_encode_frame(
    out: &mut Vec<u8>,
    opcode: u8,
    payload: &[u8],
    src_mask: Option<[u8; 4]>,
    dst_mask: Option<[u8; 4]>,
) {
    let plen = payload.len();
    out.reserve(14 + plen);
    out.push(0x80 | (opcode & 0x0f));
    let mbit = if dst_mask.is_some() { 0x80u8 } else { 0u8 };
    if plen <= 125 {
        out.push(mbit | plen as u8);
    } else if plen <= u16::MAX as usize {
        out.push(mbit | 126);
        out.extend_from_slice(&(plen as u16).to_be_bytes());
    } else {
        out.push(mbit | 127);
        out.extend_from_slice(&(plen as u64).to_be_bytes());
    }
    if let Some(dm) = dst_mask {
        out.extend_from_slice(&dm);
    }
    let combined = match (src_mask, dst_mask) {
        (Some(a), Some(b)) => Some([a[0] ^ b[0], a[1] ^ b[1], a[2] ^ b[2], a[3] ^ b[3]]),
        (Some(a), None) | (None, Some(a)) => Some(a),
        (None, None) => None,
    };
    if let Some(m) = combined {
        let base = out.len();
        out.extend_from_slice(payload);
        for (i, b) in out[base..].iter_mut().enumerate() {
            *b ^= m[i & 3];
        }
    } else {
        out.extend_from_slice(payload);
    }
}

/// Formats `p-{id}-{round}` into a stack buffer with zero heap allocation.
#[inline]
fn fmt_ws_msg(buf: &mut [u8; 48], id: u64, round: u64) -> usize {
    let mut cur = io::Cursor::new(&mut buf[..]);
    let _ = write!(cur, "p-{id}-{round}");
    cur.position() as usize
}

// --- Telemetry & CLI helpers ---

fn read_vm_hwm_kib() -> u64 {
    let Ok(raw) = fs::read_to_string("/proc/self/status") else {
        return 0;
    };
    for line in raw.lines() {
        if let Some(rest) = line.strip_prefix("VmHWM:") {
            if let Some(tok) = rest.split_whitespace().next() {
                if let Ok(v) = tok.parse::<u64>() {
                    return v;
                }
            }
        }
    }
    0
}

fn read_cpu_ms() -> u64 {
    let Ok(raw) = fs::read("/proc/self/stat") else {
        return 0;
    };
    if raw.len() < 2 {
        return 0;
    }
    let mut rp = None;
    for i in (0..=raw.len() - 2).rev() {
        if raw[i] == b')' && raw[i + 1] == b' ' {
            rp = Some(i);
            break;
        }
    }
    let Some(idx) = rp else {
        return 0;
    };
    let Ok(tail) = std::str::from_utf8(&raw[idx + 2..]) else {
        return 0;
    };
    let mut it = tail.split(' ');
    let utime = it.nth(11).and_then(|s| s.parse::<u64>().ok()).unwrap_or(0);
    let stime = it.next().and_then(|s| s.parse::<u64>().ok()).unwrap_or(0);
    utime.wrapping_add(stime).wrapping_mul(10)
}

fn pct_sorted(sorted: &[u64], num: u64, den: u64) -> u64 {
    let n = sorted.len();
    if n == 0 {
        return 0;
    }
    let rank = ((n as u128) * (num as u128) + (den as u128) - 1) / (den as u128);
    let idx = (rank.saturating_sub(1) as usize).min(n - 1);
    sorted[idx]
}

fn write_ready_atomic(path: &str, content: &str) {
    if path.is_empty() {
        return;
    }
    let tmp = format!("{path}.tmp.{}", std::process::id());
    if let Ok(mut f) = File::create(&tmp) {
        if f.write_all(content.as_bytes()).is_ok() && f.flush().is_ok() {
            drop(f);
            let _ = fs::rename(&tmp, path);
            return;
        }
    }
    let _ = fs::remove_file(&tmp);
}

fn print_flushed(line: &str) {
    let stdout = io::stdout();
    let mut lock = stdout.lock();
    let _ = lock.write_all(line.as_bytes());
    let _ = lock.flush();
}

fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                let _ = std::fmt::Write::write_fmt(&mut out, format_args!("\\u{:04x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out
}

fn arg_str<'a>(args: &'a [String], name: &str) -> Option<&'a str> {
    let mut i = 2;
    while i < args.len() {
        let a = args[i].as_str();
        if let Some(rest) = a.strip_prefix("--") {
            if let Some((k, v)) = rest.split_once('=') {
                if k == name {
                    return Some(v);
                }
            } else if rest == name {
                return args.get(i + 1).map(String::as_str);
            }
        }
        i += 1;
    }
    None
}

fn arg_u64(args: &[String], name: &str, default: u64) -> u64 {
    arg_str(args, name)
        .and_then(|s| s.parse::<u64>().ok())
        .unwrap_or(default)
}

fn compute_deadline(start: Instant, timeout_ms: u64) -> Option<Instant> {
    if timeout_ms == 0 {
        None
    } else {
        start.checked_add(Duration::from_millis(timeout_ms))
    }
}

fn poll_timeout(
    now: Instant,
    more_pending: bool,
    next_timer: Option<Instant>,
    deadline: Option<Instant>,
) -> Option<Duration> {
    if more_pending {
        return Some(Duration::ZERO);
    }
    let mut wait = POLL_MAX_WAIT;
    if let Some(t) = next_timer {
        wait = wait.min(t.saturating_duration_since(now));
    }
    if let Some(d) = deadline {
        wait = wait.min(d.saturating_duration_since(now));
    }
    Some(wait)
}

/// Drains non-blocking writes on `data[off..]`. Returns `Ok(new_off)` (either `data.len()` or
/// stopped at `WouldBlock`), or `Err` on fatal error / zero-byte write.
#[inline]
fn write_nb(stream: &mut TcpStream, data: &[u8], mut off: usize) -> io::Result<usize> {
    while off < data.len() {
        match stream.write(&data[off..]) {
            Ok(0) => return Err(io::Error::new(ErrorKind::WriteZero, "write zero")),
            Ok(n) => off += n,
            Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(ref e) if e.kind() == ErrorKind::WouldBlock => break,
            Err(e) => return Err(e),
        }
    }
    Ok(off)
}

// --- Buffered tx helper for WS ---

struct TxBuf {
    buf: Vec<u8>,
    off: usize,
    reg_write: bool,
}

impl TxBuf {
    #[inline]
    fn new(reg_write: bool) -> Self {
        Self {
            buf: Vec::new(),
            off: 0,
            reg_write,
        }
    }

    #[inline]
    fn is_empty(&self) -> bool {
        self.off >= self.buf.len()
    }

    fn flush(&mut self, stream: &mut TcpStream, poll: &Poll, slot: usize) -> io::Result<()> {
        if self.off < self.buf.len() {
            self.off = write_nb(stream, &self.buf, self.off)?;
            if self.off >= self.buf.len() {
                self.buf = Vec::new();
                self.off = 0;
            } else if !self.reg_write {
                poll.registry().reregister(
                    stream,
                    Token(slot),
                    Interest::READABLE | Interest::WRITABLE,
                )?;
                self.reg_write = true;
            }
        }
        Ok(())
    }

    fn write_or_queue(
        &mut self,
        stream: &mut TcpStream,
        poll: &Poll,
        slot: usize,
        data: &[u8],
    ) -> io::Result<()> {
        if data.is_empty() {
            return Ok(());
        }
        if self.is_empty() {
            let sent = write_nb(stream, data, 0)?;
            if sent < data.len() {
                self.buf.extend_from_slice(&data[sent..]);
                self.off = 0;
                if !self.reg_write {
                    poll.registry().reregister(
                        stream,
                        Token(slot),
                        Interest::READABLE | Interest::WRITABLE,
                    )?;
                    self.reg_write = true;
                }
            }
            Ok(())
        } else {
            self.buf.extend_from_slice(data);
            Ok(())
        }
    }
}

// ============================================================================
// HTTP Server
// ============================================================================

#[derive(Clone, Copy, PartialEq, Eq)]
enum HttpSrvPhase {
    Reading,
    Held,
    Delayed,
    Writing,
}

struct HttpSrvConn {
    stream: TcpStream,
    phase: HttpSrvPhase,
    rx: Vec<u8>,
    resp_kind: u8,
    tx_off: u8,
    counted: bool,
    reg_write: bool,
    pending_read_after_write: bool,
    timer_gen: u64,
}

#[inline]
fn http_resp_bytes(kind: u8) -> &'static [u8] {
    match kind {
        RESP_KIND_KA => RESP_200_KA,
        RESP_KIND_503 => RESP_503_CLOSE,
        _ => RESP_200_CLOSE,
    }
}

#[derive(Clone, Copy)]
enum ReqTarget {
    Stop,
    Wf(u64),
    Other,
}

#[inline]
fn classify_get_target(head: &[u8]) -> ReqTarget {
    let Some(path) = parse_get_target(head) else {
        return ReqTarget::Other;
    };
    if path == "/__stop" {
        ReqTarget::Stop
    } else if let Some(rest) = path.strip_prefix("/wf/") {
        ReqTarget::Wf(rest.parse::<u64>().unwrap_or(1))
    } else {
        ReqTarget::Other
    }
}

struct HttpSrvState {
    poll: Poll,
    conns: Slab<HttpSrvConn>,
    held: Vec<usize>,
    timers: BinaryHeap<Reverse<(Instant, usize, u64)>>,
    next_timer_gen: u64,
    pending_reads: Vec<usize>,
    local_done: u64,
    ctrs: Arc<Shared>,
    seen_503: Arc<Mutex<HashSet<u64>>>,
    mode: HttpMode,
    target: u64,
    delay: Duration,
    retry_503: bool,
}

impl HttpSrvState {
    fn close_slot(&mut self, slot: usize) {
        if let Some(mut c) = self.conns.remove(slot) {
            if c.counted {
                self.ctrs.leave();
            }
            let _ = self.poll.registry().deregister(&mut c.stream);
        }
    }

    fn record_done(&mut self, kind: u8) {
        if kind != RESP_KIND_STOP {
            self.local_done += 1;
            if self.local_done >= 256 {
                self.ctrs.completed.fetch_add(self.local_done, Ordering::Relaxed);
                self.local_done = 0;
            }
        }
    }

    fn start_write(&mut self, slot: usize, kind: u8) {
        let wire = http_resp_bytes(kind);
        let Some(c) = self.conns.get_mut(slot) else {
            return;
        };
        c.resp_kind = kind;
        c.tx_off = 0;
        c.phase = HttpSrvPhase::Writing;
        match write_nb(&mut c.stream, wire, 0) {
            Ok(n) if n >= wire.len() => {
                let re_read = c.pending_read_after_write || !c.rx.is_empty();
                c.pending_read_after_write = false;
                if kind == RESP_KIND_KA {
                    c.phase = HttpSrvPhase::Reading;
                    c.tx_off = 0;
                    if c.counted {
                        self.ctrs.leave();
                        c.counted = false;
                    }
                    self.record_done(kind);
                    if re_read {
                        self.pending_reads.push(slot);
                    }
                } else {
                    self.record_done(kind);
                    self.close_slot(slot);
                }
            }
            Ok(n) => {
                c.tx_off = n as u8;
                if !c.reg_write {
                    if self
                        .poll
                        .registry()
                        .reregister(
                            &mut c.stream,
                            Token(slot),
                            Interest::READABLE | Interest::WRITABLE,
                        )
                        .is_err()
                    {
                        if kind != RESP_KIND_STOP {
                            self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                        }
                        self.close_slot(slot);
                        return;
                    }
                    c.reg_write = true;
                }
            }
            Err(_) => {
                if kind != RESP_KIND_STOP {
                    self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                }
                self.close_slot(slot);
            }
        }
    }

    fn continue_write(&mut self, slot: usize) {
        let Some(c) = self.conns.get_mut(slot) else {
            return;
        };
        if c.phase != HttpSrvPhase::Writing {
            return;
        }
        let kind = c.resp_kind;
        let wire = http_resp_bytes(kind);
        let off = c.tx_off as usize;
        match write_nb(&mut c.stream, wire, off) {
            Ok(n) if n >= wire.len() => {
                let re_read = c.pending_read_after_write || !c.rx.is_empty();
                c.pending_read_after_write = false;
                if kind == RESP_KIND_KA {
                    c.phase = HttpSrvPhase::Reading;
                    c.tx_off = 0;
                    if c.counted {
                        self.ctrs.leave();
                        c.counted = false;
                    }
                    self.record_done(kind);
                    if re_read {
                        self.pending_reads.push(slot);
                    }
                } else {
                    self.record_done(kind);
                    self.close_slot(slot);
                }
            }
            Ok(n) => {
                c.tx_off = n as u8;
            }
            Err(_) => {
                if kind != RESP_KIND_STOP {
                    self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                }
                self.close_slot(slot);
            }
        }
    }

    /// Returns `true` if `/__stop` was received.
    fn handle_request(&mut self, slot: usize, target: ReqTarget, now: Instant) -> bool {
        if matches!(target, ReqTarget::Stop) {
            self.ctrs.trigger_stop();
            self.start_write(slot, RESP_KIND_STOP);
            return true;
        }

        let cur = self.ctrs.enter();
        if let Some(c) = self.conns.get_mut(slot) {
            c.counted = true;
        }

        match self.mode {
            HttpMode::Barrier => {
                if cur >= self.target {
                    self.ctrs.release();
                }
                if self.ctrs.is_released() {
                    self.start_write(slot, RESP_KIND_CLOSE);
                } else if let Some(c) = self.conns.get_mut(slot) {
                    c.phase = HttpSrvPhase::Held;
                    self.held.push(slot);
                }
            }
            HttpMode::Active => {
                if self.target == 0 || cur >= self.target {
                    self.ctrs.release();
                }
                if self.ctrs.is_released() {
                    self.start_write(slot, RESP_KIND_KA);
                } else if let Some(c) = self.conns.get_mut(slot) {
                    c.phase = HttpSrvPhase::Held;
                    self.held.push(slot);
                }
            }
            HttpMode::Reconnect => {
                self.start_write(slot, RESP_KIND_CLOSE);
            }
            HttpMode::Delay => {
                let mut kind = RESP_KIND_CLOSE;
                if self.retry_503 {
                    if let ReqTarget::Wf(wf_id) = target {
                        if wf_id % 10 == 0 {
                            let first = self.seen_503.lock().unwrap().insert(wf_id);
                            if first {
                                kind = RESP_KIND_503;
                            }
                        }
                    }
                }
                if self.delay.is_zero() {
                    self.start_write(slot, kind);
                } else if let Some(due) = now.checked_add(self.delay) {
                    if let Some(c) = self.conns.get_mut(slot) {
                        let gen = self.next_timer_gen;
                        self.next_timer_gen = self.next_timer_gen.wrapping_add(1);
                        c.phase = HttpSrvPhase::Delayed;
                        c.resp_kind = kind;
                        c.timer_gen = gen;
                        self.timers.push(Reverse((due, slot, gen)));
                    }
                } else {
                    self.start_write(slot, kind);
                }
            }
        }
        false
    }

    /// Drains buffered and socket reads on `slot`. Returns `true` if `/__stop` was triggered.
    fn drain_read(&mut self, slot: usize, scratch: &mut [u8; 4096], now: Instant) -> bool {
        // First process any already-buffered pipelined request.
        loop {
            let Some(c) = self.conns.get(slot) else {
                return false;
            };
            if c.phase != HttpSrvPhase::Reading || c.rx.is_empty() {
                break;
            }
            let Some(hend) = find_head_end(&c.rx) else {
                break;
            };
            let target = classify_get_target(&c.rx[..hend]);
            let c = self.conns.get_mut(slot).unwrap();
            if hend == c.rx.len() {
                c.rx = Vec::new();
            } else {
                c.rx.drain(..hend);
            }
            if self.handle_request(slot, target, now) {
                return true;
            }
        }

        for _ in 0..MAX_READS_PER_EVENT {
            let Some(c) = self.conns.get_mut(slot) else {
                return false;
            };
            if c.phase == HttpSrvPhase::Writing {
                c.pending_read_after_write = true;
                return false;
            }
            let n = loop {
                match c.stream.read(scratch) {
                    Ok(n) => break Ok(n),
                    Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
                    Err(e) => break Err(e),
                }
            };
            match n {
                Ok(0) => {
                    self.close_slot(slot);
                    return false;
                }
                Err(ref e) if e.kind() == ErrorKind::WouldBlock => {
                    return false;
                }
                Err(_) => {
                    self.close_slot(slot);
                    return false;
                }
                Ok(n) => {
                    if c.phase != HttpSrvPhase::Reading {
                        if c.rx.len() + n > MAX_HEADER_BYTES {
                            self.close_slot(slot);
                            return false;
                        }
                        c.rx.extend_from_slice(&scratch[..n]);
                        continue;
                    }
                    if c.rx.is_empty() {
                        if let Some(hend) = find_head_end(&scratch[..n]) {
                            let target = classify_get_target(&scratch[..hend]);
                            if hend < n {
                                c.rx.extend_from_slice(&scratch[hend..n]);
                            }
                            if self.handle_request(slot, target, now) {
                                return true;
                            }
                            // Drain any remaining pipelined requests before next read().
                            loop {
                                let Some(c2) = self.conns.get(slot) else {
                                    return false;
                                };
                                if c2.phase != HttpSrvPhase::Reading || c2.rx.is_empty() {
                                    break;
                                }
                                let Some(h2) = find_head_end(&c2.rx) else {
                                    break;
                                };
                                let t2 = classify_get_target(&c2.rx[..h2]);
                                let c2 = self.conns.get_mut(slot).unwrap();
                                if h2 == c2.rx.len() {
                                    c2.rx = Vec::new();
                                } else {
                                    c2.rx.drain(..h2);
                                }
                                if self.handle_request(slot, t2, now) {
                                    return true;
                                }
                            }
                            // If connection stayed open in Reading, keep looping to reach WouldBlock.
                            if !matches!(
                                self.conns.get(slot).map(|c| c.phase),
                                Some(HttpSrvPhase::Reading)
                            ) {
                                return false;
                            }
                            continue;
                        }
                    }
                    if c.rx.len() + n > MAX_HEADER_BYTES {
                        self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                        self.close_slot(slot);
                        return false;
                    }
                    c.rx.extend_from_slice(&scratch[..n]);
                    loop {
                        let Some(c2) = self.conns.get(slot) else {
                            return false;
                        };
                        if c2.phase != HttpSrvPhase::Reading {
                            break;
                        }
                        let Some(hend) = find_head_end(&c2.rx) else {
                            break;
                        };
                        let target = classify_get_target(&c2.rx[..hend]);
                        let c2 = self.conns.get_mut(slot).unwrap();
                        if hend == c2.rx.len() {
                            c2.rx = Vec::new();
                        } else {
                            c2.rx.drain(..hend);
                        }
                        if self.handle_request(slot, target, now) {
                            return true;
                        }
                    }
                }
            }
        }
        // Hit per-event read cap before WouldBlock; revisit immediately without waiting.
        if self.conns.get(slot).is_some() {
            self.pending_reads.push(slot);
        }
        false
    }
}

#[allow(clippy::too_many_arguments)]
fn http_server_shard(
    shard: usize,
    port: u16,
    mode: HttpMode,
    target: u64,
    delay_ms: u64,
    retry_503: bool,
    timeout_ms: u64,
    port_tx: Option<mpsc::SyncSender<u16>>,
    ctrs: Arc<Shared>,
    seen_503: Arc<Mutex<HashSet<u64>>>,
) {
    let fail_init = |ctrs: &Shared, port_tx: Option<mpsc::SyncSender<u16>>| {
        if let Some(tx) = port_tx {
            let _ = tx.send(0);
        }
        ctrs.failed.fetch_add(1, Ordering::Relaxed);
        ctrs.trigger_stop();
    };

    let Ok(mut listener) = bind_listener(loopback_addr(shard, port)) else {
        fail_init(&ctrs, port_tx);
        return;
    };
    let bound_port = listener.local_addr().map(|a| a.port()).unwrap_or(port);
    let Ok(poll) = Poll::new() else {
        fail_init(&ctrs, port_tx);
        return;
    };
    if poll
        .registry()
        .register(&mut listener, LISTENER_TOKEN, Interest::READABLE)
        .is_err()
    {
        fail_init(&ctrs, port_tx);
        return;
    }
    if let Ok(waker) = Waker::new(poll.registry(), WAKER_TOKEN) {
        ctrs.register_waker(shard, waker);
    }
    ctrs.mark_ready();
    if let Some(tx) = port_tx {
        let _ = tx.send(bound_port);
    }

    let mut st = HttpSrvState {
        poll,
        conns: Slab::new(),
        held: Vec::new(),
        timers: BinaryHeap::new(),
        next_timer_gen: 1,
        pending_reads: Vec::new(),
        local_done: 0,
        ctrs: ctrs.clone(),
        seen_503,
        mode,
        target,
        delay: Duration::from_millis(delay_ms),
        retry_503,
    };

    let mut events = Events::with_capacity(EVENTS_CAP);
    let mut scratch = [0u8; 4096];
    let mut flushed_barrier = false;
    let start = Instant::now();
    let deadline = compute_deadline(start, timeout_ms);
    let mut listener_pending = true;
    let mut retry_slots = Vec::new();

    while !ctrs.is_stopped() {
        let now = Instant::now();
        if deadline.is_some_and(|d| now >= d) {
            ctrs.trigger_stop();
            break;
        }

        // Drain pending accepts (bounded per tick for fairness; retry with 0ms if saturated).
        let mut acc_n = 0usize;
        if listener_pending {
            let mut transients = 0usize;
            listener_pending = false;
            while acc_n < ACCEPT_BATCH {
                match listener.accept() {
                    Ok((stream, _)) => {
                        let _ = stream.set_nodelay(true);
                        let slot = st.conns.insert(HttpSrvConn {
                            stream,
                            phase: HttpSrvPhase::Reading,
                            rx: Vec::new(),
                            resp_kind: RESP_KIND_CLOSE,
                            tx_off: 0,
                            counted: false,
                            reg_write: false,
                            pending_read_after_write: false,
                            timer_gen: 0,
                        });
                        if st
                            .poll
                            .registry()
                            .register(
                                &mut st.conns.get_mut(slot).unwrap().stream,
                                Token(slot),
                                Interest::READABLE,
                            )
                            .is_err()
                        {
                            ctrs.failed.fetch_add(1, Ordering::Relaxed);
                            st.close_slot(slot);
                            break;
                        }
                        acc_n += 1;
                    }
                    Err(ref e) if e.kind() == ErrorKind::WouldBlock => break,
                    Err(ref e) if is_transient_accept(e) => {
                        transients += 1;
                        if transients >= ACCEPT_TRANSIENT_LIMIT {
                            listener_pending = true;
                            break;
                        }
                    }
                    Err(_) => {
                        ctrs.failed.fetch_add(1, Ordering::Relaxed);
                        ctrs.trigger_stop();
                        break;
                    }
                }
            }
            if acc_n >= ACCEPT_BATCH {
                listener_pending = true;
            }
        }
        if ctrs.is_stopped() {
            break;
        }

        // Release barrier-held requests once target is reached.
        if !flushed_barrier
            && matches!(mode, HttpMode::Barrier | HttpMode::Active)
            && ctrs.is_released()
        {
            flushed_barrier = true;
            let kind = if mode == HttpMode::Active {
                RESP_KIND_KA
            } else {
                RESP_KIND_CLOSE
            };
            let held = std::mem::take(&mut st.held);
            for hs in held {
                if st.conns.get(hs).is_some_and(|c| c.phase == HttpSrvPhase::Held) {
                    st.start_write(hs, kind);
                }
            }
        }

        // Fire due delay timers.
        while let Some(&Reverse((due, ds, gen))) = st.timers.peek() {
            if due > now {
                break;
            }
            st.timers.pop();
            if let Some(c) = st.conns.get(ds) {
                if c.phase == HttpSrvPhase::Delayed && c.timer_gen == gen {
                    let kind = c.resp_kind;
                    st.start_write(ds, kind);
                }
            }
        }

        // Drain reads deferred from the previous tick.
        if !st.pending_reads.is_empty() {
            std::mem::swap(&mut retry_slots, &mut st.pending_reads);
            for slot in retry_slots.drain(..) {
                if st.drain_read(slot, &mut scratch, now) {
                    break;
                }
            }
            if ctrs.is_stopped() {
                break;
            }
        }

        let next_timer = st.timers.peek().map(|r| r.0 .0);
        let more_pending = listener_pending || !st.pending_reads.is_empty();
        let wait = poll_timeout(now, more_pending, next_timer, deadline);
        match st.poll.poll(&mut events, wait) {
            Ok(()) => {}
            Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(_) => {
                ctrs.failed.fetch_add(1, Ordering::Relaxed);
                ctrs.trigger_stop();
                break;
            }
        }
        let ev_now = Instant::now();
        for ev in events.iter() {
            let tok = ev.token();
            if tok == LISTENER_TOKEN {
                listener_pending = true;
                continue;
            }
            if tok == WAKER_TOKEN {
                continue;
            }
            let slot = tok.0;
            let Some(phase) = st.conns.get(slot).map(|c| c.phase) else {
                continue;
            };
            if phase == HttpSrvPhase::Writing {
                if ev.is_readable() || ev.is_read_closed() {
                    if let Some(c) = st.conns.get_mut(slot) {
                        c.pending_read_after_write = true;
                    }
                }
                if ev.is_writable() || ev.is_error() || ev.is_write_closed() {
                    st.continue_write(slot);
                }
                continue;
            }
            if ev.is_readable() || ev.is_read_closed() || ev.is_error() {
                if st.drain_read(slot, &mut scratch, ev_now) {
                    break;
                }
            }
        }
    }

    if st.local_done > 0 {
        ctrs.completed.fetch_add(st.local_done, Ordering::Relaxed);
    }
}

#[allow(clippy::too_many_arguments)]
fn run_http_server(
    port: u16,
    shards_in: u64,
    mode: HttpMode,
    target: u64,
    delay_ms: u64,
    retry_503: bool,
    timeout_ms: u64,
    ready_file: &str,
) -> ExitCode {
    let shards = shards_in.clamp(1, 63) as usize;
    let initial_released = target == 0 && matches!(mode, HttpMode::Barrier | HttpMode::Active);
    let ctrs = Shared::new(shards, initial_released);
    let seen_503 = Arc::new(Mutex::new(HashSet::new()));
    let (port_tx, port_rx) = mpsc::sync_channel::<u16>(1);

    let mut handles = Vec::with_capacity(shards);
    {
        let c = ctrs.clone();
        let s5 = seen_503.clone();
        handles.push(thread::spawn(move || {
            http_server_shard(
                0,
                port,
                mode,
                target,
                delay_ms,
                retry_503,
                timeout_ms,
                Some(port_tx),
                c,
                s5,
            );
        }));
    }

    let actual_port = port_rx.recv().unwrap_or(0);
    if actual_port != 0 {
        for s in 1..shards {
            let c = ctrs.clone();
            let s5 = seen_503.clone();
            handles.push(thread::spawn(move || {
                http_server_shard(
                    s,
                    actual_port,
                    mode,
                    target,
                    delay_ms,
                    retry_503,
                    timeout_ms,
                    None,
                    c,
                    s5,
                );
            }));
        }
        ctrs.wait_all_ready(shards);
        if !ctrs.is_stopped() {
            let ready = format!("READY port={actual_port} shards={shards}\n");
            write_ready_atomic(ready_file, &ready);
            print_flushed(&ready);
        }
    }

    for h in handles {
        let _ = h.join();
    }

    let peak = ctrs.peak.load(Ordering::Acquire);
    let released = ctrs.released.load(Ordering::Acquire);
    let completed = ctrs.completed.load(Ordering::Acquire);
    let failed = ctrs.failed.load(Ordering::Acquire);
    let line = format!(
        "{{\"suite\":\"http\",\"role\":\"server\",\"impl\":\"{IMPL_NAME}\",\"mode\":\"{}\",\"target\":{target},\"shards\":{shards},\"peak_open\":{peak},\"barrier_met\":{released},\"completed\":{completed},\"failed\":{failed},\"rss_kib\":{},\"cpu_ms\":{}}}\n",
        mode.as_str(),
        read_vm_hwm_kib(),
        read_cpu_ms(),
    );
    print_flushed(&line);

    let need_barrier = matches!(mode, HttpMode::Barrier | HttpMode::Active) && target > 0;
    if failed > 0 || (need_barrier && !released) {
        ExitCode::from(1)
    } else {
        ExitCode::SUCCESS
    }
}

// ============================================================================
// HTTP Client
// ============================================================================

#[derive(Clone, Copy, PartialEq, Eq)]
enum HttpCliPhase {
    Connecting,
    Writing,
    Reading,
}

struct HttpCliConn {
    stream: TcpStream,
    phase: HttpCliPhase,
    tx_off: u8,
    rx: Vec<u8>,
    rounds_left: u64,
    req_start: Instant,
    id: u64,
}

#[allow(clippy::too_many_arguments)]
fn http_client_shard(
    shard: usize,
    shards: usize,
    port: u16,
    mode: HttpMode,
    conc: u64,
    total_reqs: u64,
    rounds: u64,
    timeout_ms: u64,
    ctrs: Arc<Shared>,
    lats_out: Arc<Mutex<Vec<u64>>>,
) {
    if conc == 0 || total_reqs == 0 {
        return;
    }
    let addr = loopback_addr(shard, port);
    let ka = mode == HttpMode::Active;
    let conn_hdr = if ka { "keep-alive" } else { "close" };
    let req_wire = format!(
        "GET /b HTTP/1.1\r\nHost: 127.0.0.{}\r\nConnection: {conn_hdr}\r\n\r\n",
        1 + (shard % 250)
    );
    let req_bytes = req_wire.as_bytes();

    let Ok(mut poll) = Poll::new() else {
        ctrs.failed.fetch_add(total_reqs, Ordering::Relaxed);
        return;
    };

    let mut conns: Slab<HttpCliConn> = Slab::new();
    let mut events = Events::with_capacity(EVENTS_CAP);
    let mut scratch = [0u8; 4096];
    let mut local_lats = Vec::new();
    let lat_total = if ka {
        total_reqs.saturating_mul(rounds)
    } else {
        total_reqs
    };
    let lat_stride = (lat_total / 4096).max(1);

    let mut started = 0u64;
    let mut active = 0u64;
    let mut local_done = 0u64;
    let mut local_fail = 0u64;
    let mut local_ck = 0u64;
    let mut req_seq = 0u64;
    let start = Instant::now();
    let deadline = compute_deadline(start, timeout_ms);

    let close_conn = |slot: usize,
                      conns: &mut Slab<HttpCliConn>,
                      poll: &Poll,
                      ctrs: &Shared,
                      active: &mut u64| {
        if let Some(mut c) = conns.remove(slot) {
            let _ = poll.registry().deregister(&mut c.stream);
            ctrs.leave();
            *active -= 1;
        }
    };

    while started < total_reqs || active > 0 {
        let now = Instant::now();
        if deadline.is_some_and(|d| now >= d) {
            break;
        }

        let mut batch = 0usize;
        while started < total_reqs && active < conc && batch < CONNECT_BATCH {
            let gid = (shard as u64) + started * (shards as u64);
            started += 1;
            batch += 1;
            match TcpStream::connect(addr) {
                Ok(stream) => {
                    let _ = stream.set_nodelay(true);
                    let slot = conns.insert(HttpCliConn {
                        stream,
                        phase: HttpCliPhase::Connecting,
                        tx_off: 0,
                        rx: Vec::new(),
                        rounds_left: if ka { rounds } else { 1 },
                        req_start: now,
                        id: gid,
                    });
                    if poll
                        .registry()
                        .register(
                            &mut conns.get_mut(slot).unwrap().stream,
                            Token(slot),
                            Interest::READABLE | Interest::WRITABLE,
                        )
                        .is_err()
                    {
                        conns.remove(slot);
                        local_fail += 1;
                        continue;
                    }
                    active += 1;
                    ctrs.enter();
                }
                Err(_) => {
                    local_fail += 1;
                }
            }
        }

        if active == 0 && started >= total_reqs {
            break;
        }

        let more_pending = started < total_reqs && active < conc;
        let wait = poll_timeout(now, more_pending, None, deadline);
        match poll.poll(&mut events, wait) {
            Ok(()) => {}
            Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(_) => break,
        }
        let ev_now = Instant::now();

        for ev in events.iter() {
            let slot = ev.token().0;
            let Some(c) = conns.get_mut(slot) else {
                continue;
            };
            let mut failed = false;

            if c.phase == HttpCliPhase::Connecting {
                match c.stream.take_error() {
                    Ok(None) => {}
                    _ => {
                        failed = true;
                    }
                }
                if !failed && ev.is_error() {
                    failed = true;
                }
                if !failed {
                    if !ev.is_writable() {
                        if ev.is_write_closed() {
                            failed = true;
                        } else {
                            continue;
                        }
                    } else {
                        match c.stream.peer_addr() {
                            Ok(_) => {
                                c.phase = HttpCliPhase::Writing;
                                c.tx_off = 0;
                            }
                            Err(ref e) if is_connect_pending(e) && !ev.is_write_closed() => {
                                continue;
                            }
                            Err(_) => {
                                failed = true;
                            }
                        }
                    }
                }
            }

            if !failed && c.phase == HttpCliPhase::Writing {
                match write_nb(&mut c.stream, req_bytes, c.tx_off as usize) {
                    Ok(n) if n >= req_bytes.len() => {
                        c.tx_off = 0;
                        c.phase = HttpCliPhase::Reading;
                    }
                    Ok(n) => {
                        c.tx_off = n as u8;
                    }
                    Err(_) => {
                        failed = true;
                    }
                }
            }

            if !failed
                && c.phase == HttpCliPhase::Reading
                && (ev.is_readable() || ev.is_read_closed() || ev.is_error())
            {
                let mut done_conn = false;
                loop {
                    let n = loop {
                        match c.stream.read(&mut scratch) {
                            Ok(n) => break Ok(n),
                            Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
                            Err(e) => break Err(e),
                        }
                    };
                    match n {
                        Ok(0) => {
                            failed = true;
                            break;
                        }
                        Err(ref e) if e.kind() == ErrorKind::WouldBlock => break,
                        Err(_) => {
                            failed = true;
                            break;
                        }
                        Ok(n) => {
                            let ok_resp = if c.rx.is_empty() {
                                if let Some(hend) = find_head_end(&scratch[..n]) {
                                    let total_len = hend + 2;
                                    if n >= total_len {
                                        let is_200 = hend >= 12 && &scratch[9..12] == b"200";
                                        let body_ok = &scratch[hend..total_len] == b"ok";
                                        if n > total_len {
                                            c.rx.extend_from_slice(&scratch[total_len..n]);
                                        }
                                        Some(is_200 && body_ok)
                                    } else {
                                        c.rx.extend_from_slice(&scratch[..n]);
                                        None
                                    }
                                } else {
                                    if n > MAX_HEADER_BYTES {
                                        Some(false)
                                    } else {
                                        c.rx.extend_from_slice(&scratch[..n]);
                                        None
                                    }
                                }
                            } else {
                                if c.rx.len() + n > MAX_HEADER_BYTES {
                                    Some(false)
                                } else {
                                    c.rx.extend_from_slice(&scratch[..n]);
                                    if let Some(hend) = find_head_end(&c.rx) {
                                        let total_len = hend + 2;
                                        if c.rx.len() >= total_len {
                                            let is_200 = hend >= 12 && &c.rx[9..12] == b"200";
                                            let body_ok = &c.rx[hend..total_len] == b"ok";
                                            if c.rx.len() == total_len {
                                                c.rx = Vec::new();
                                            } else {
                                                c.rx.drain(..total_len);
                                            }
                                            Some(is_200 && body_ok)
                                        } else {
                                            None
                                        }
                                    } else {
                                        None
                                    }
                                }
                            };

                            match ok_resp {
                                None => continue,
                                Some(false) => {
                                    failed = true;
                                    break;
                                }
                                Some(true) => {
                                    local_done += 1;
                                    local_ck = local_ck
                                        .wrapping_add(checksum_tag(c.id, c.rounds_left));
                                    if req_seq % lat_stride == 0 && local_lats.len() < 4096 {
                                        local_lats.push(
                                            ev_now.saturating_duration_since(c.req_start).as_micros()
                                                as u64,
                                        );
                                    }
                                    req_seq += 1;
                                    c.rounds_left -= 1;
                                    if c.rounds_left > 0 {
                                        c.req_start = ev_now;
                                        c.tx_off = 0;
                                        c.phase = HttpCliPhase::Writing;
                                        match write_nb(&mut c.stream, req_bytes, 0) {
                                            Ok(wn) if wn >= req_bytes.len() => {
                                                c.phase = HttpCliPhase::Reading;
                                                continue;
                                            }
                                            Ok(wn) => {
                                                c.tx_off = wn as u8;
                                                break;
                                            }
                                            Err(_) => {
                                                failed = true;
                                                break;
                                            }
                                        }
                                    } else {
                                        done_conn = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                if done_conn {
                    close_conn(slot, &mut conns, &poll, &ctrs, &mut active);
                    continue;
                }
            }

            if failed {
                local_fail += 1;
                close_conn(slot, &mut conns, &poll, &ctrs, &mut active);
            }
        }
    }

    if active > 0 {
        local_fail += active;
    }
    if started < total_reqs {
        local_fail += total_reqs - started;
    }
    ctrs.completed.fetch_add(local_done, Ordering::Relaxed);
    ctrs.failed.fetch_add(local_fail, Ordering::Relaxed);
    ctrs.checksum.fetch_add(local_ck, Ordering::Relaxed);
    lats_out.lock().unwrap().extend_from_slice(&local_lats);
}

#[allow(clippy::too_many_arguments)]
fn run_http_client(
    port: u16,
    shards_in: u64,
    mode: HttpMode,
    target: u64,
    total_in: u64,
    rounds_in: u64,
    driver: &str,
    timeout_ms: u64,
) -> ExitCode {
    let shards = shards_in.clamp(1, 63) as usize;
    let rounds = rounds_in.max(1);
    let total = if mode == HttpMode::Reconnect && total_in > target {
        total_in
    } else {
        target
    };
    let ctrs = Shared::new(shards, false);
    let lats = Arc::new(Mutex::new(Vec::<u64>::new()));
    let t0 = Instant::now();

    let mut handles = Vec::with_capacity(shards);
    for s in 0..shards {
        let sc = shard_share(target, shards as u64, s as u64);
        let st = shard_share(total, shards as u64, s as u64);
        let c = ctrs.clone();
        let l = lats.clone();
        handles.push(thread::spawn(move || {
            http_client_shard(s, shards, port, mode, sc, st, rounds, timeout_ms, c, l);
        }));
    }
    for h in handles {
        let _ = h.join();
    }

    let wall_ns = t0.elapsed().as_nanos().max(1) as u64;
    let wall_ms = wall_ns / 1_000_000;
    let (p50, p99) = {
        let mut v = lats.lock().unwrap();
        v.sort_unstable();
        (pct_sorted(&v, 50, 100), pct_sorted(&v, 99, 100))
    };

    let peak = ctrs.peak.load(Ordering::Acquire);
    let completed = ctrs.completed.load(Ordering::Acquire);
    let failed = ctrs.failed.load(Ordering::Acquire);
    let checksum = ctrs.checksum.load(Ordering::Acquire);
    let rps = ((completed as f64) * 1e9 / (wall_ns as f64)) as u64;

    let line = format!(
        "{{\"suite\":\"http\",\"role\":\"client\",\"impl\":\"{IMPL_NAME}\",\"mode\":\"{}\",\"driver\":\"{}\",\"target\":{target},\"total\":{total},\"rounds\":{rounds},\"shards\":{shards},\"peak_open\":{peak},\"completed\":{completed},\"failed\":{failed},\"wall_ms\":{wall_ms},\"rps\":{rps},\"p50_us\":{p50},\"p99_us\":{p99},\"checksum\":{checksum},\"rss_kib\":{},\"cpu_ms\":{}}}\n",
        mode.as_str(),
        json_escape(driver),
        read_vm_hwm_kib(),
        read_cpu_ms(),
    );
    print_flushed(&line);

    let expected = if mode == HttpMode::Active {
        target.checked_mul(rounds)
    } else {
        Some(total)
    };
    if failed > 0 || expected != Some(completed) {
        ExitCode::from(1)
    } else {
        ExitCode::SUCCESS
    }
}

// ============================================================================
// WebSocket Server
// ============================================================================

#[derive(Clone, Copy, PartialEq, Eq)]
enum WsSrvPhase {
    Handshake,
    Open,
}

struct WsSrvConn {
    stream: TcpStream,
    phase: WsSrvPhase,
    rx: Vec<u8>,
    tx: TxBuf,
    counted: bool,
    closing: bool,
}

struct WsSrvState {
    poll: Poll,
    conns: Slab<WsSrvConn>,
    pending_reads: Vec<usize>,
    local_done: u64,
    local_frames: u64,
    ctrs: Arc<Shared>,
    target: u64,
}

impl WsSrvState {
    fn close_slot(&mut self, slot: usize) {
        if let Some(mut c) = self.conns.remove(slot) {
            if c.counted {
                self.ctrs.leave();
            }
            let _ = self.poll.registry().deregister(&mut c.stream);
        }
    }

    fn flush_slot(&mut self, slot: usize) -> bool {
        let Some(c) = self.conns.get_mut(slot) else {
            return false;
        };
        c.tx.flush(&mut c.stream, &self.poll, slot).is_ok()
    }

    /// Processes decoded bytes from `data` (either a scratch slice or owned `rx` slice).
    /// Returns `(consumed, stop_triggered, closed_slot)`.
    fn process_bytes(&mut self, slot: usize, data: &[u8]) -> (usize, bool, bool) {
        let mut pos = 0usize;

        if self.conns.get(slot).map(|c| c.phase) == Some(WsSrvPhase::Handshake) {
            let Some(hend) = find_head_end(data) else {
                return (0, false, false);
            };
            let head = &data[..hend];
            let req_path = parse_get_target(head).unwrap_or("/");
            if req_path == "/__stop" {
                self.ctrs.trigger_stop();
                if let Some(c) = self.conns.get_mut(slot) {
                    let _ = c
                        .tx
                        .write_or_queue(&mut c.stream, &self.poll, slot, RESP_200_CLOSE);
                }
                self.close_slot(slot);
                return (hend, true, true);
            }
            let Some(key) = parse_header_ci(head, "sec-websocket-key") else {
                self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                self.close_slot(slot);
                return (hend, false, true);
            };
            let accept = ws_accept_key(key.as_bytes());
            let mut reply = [0u8; 160];
            let rlen = {
                let mut cur = io::Cursor::new(&mut reply[..]);
                let _ = cur.write_all(
                    b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ",
                );
                let _ = cur.write_all(&accept);
                let _ = cur.write_all(b"\r\n\r\n");
                cur.position() as usize
            };
            let cur_open = self.ctrs.enter();
            if self.target == 0 || cur_open >= self.target {
                self.ctrs.release();
            }
            let write_ok = {
                let c = self.conns.get_mut(slot).unwrap();
                c.phase = WsSrvPhase::Open;
                c.counted = true;
                c.tx.write_or_queue(&mut c.stream, &self.poll, slot, &reply[..rlen])
                    .is_ok()
            };
            if !write_ok {
                self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                self.close_slot(slot);
                return (hend, false, true);
            }
            pos = hend;
        }

        if self.conns.get(slot).map(|c| c.phase) == Some(WsSrvPhase::Open) && pos < data.len() {
            let mut queued = false;
            let mut drop_conn = false;
            let mut closing = false;
            while pos < data.len() {
                match ws_decode_frame(&data[pos..], MAX_WS_PAYLOAD) {
                    WsDecoded::Incomplete => break,
                    WsDecoded::Invalid => {
                        drop_conn = true;
                        break;
                    }
                    WsDecoded::Frame {
                        opcode,
                        mask,
                        payload_start,
                        payload_end,
                        consumed,
                    } => {
                        let payload = &data[pos + payload_start..pos + payload_end];
                        pos += consumed;
                        if opcode == WS_OP_CLOSE {
                            let c = self.conns.get_mut(slot).unwrap();
                            c.closing = true;
                            closing = true;
                            if c.tx
                                .write_or_queue(
                                    &mut c.stream,
                                    &self.poll,
                                    slot,
                                    &[0x80 | WS_OP_CLOSE, 0],
                                )
                                .is_err()
                            {
                                self.local_done += 1;
                                self.close_slot(slot);
                                return (pos, false, true);
                            }
                            break;
                        } else if opcode == WS_OP_PING {
                            let c = self.conns.get_mut(slot).unwrap();
                            ws_encode_frame(&mut c.tx.buf, WS_OP_PONG, payload, mask, None);
                            self.local_frames += 1;
                            queued = true;
                        } else if opcode == WS_OP_TEXT || opcode == WS_OP_BINARY {
                            let plen = payload.len();
                            let c = self.conns.get_mut(slot).unwrap();
                            if c.tx.is_empty() && plen <= 125 {
                                // Fast zero-alloc stack echo for small frames.
                                let mut tmp = [0u8; 127];
                                tmp[0] = 0x80 | opcode;
                                tmp[1] = plen as u8;
                                tmp[2..2 + plen].copy_from_slice(payload);
                                if let Some(m) = mask {
                                    for (i, b) in tmp[2..2 + plen].iter_mut().enumerate() {
                                        *b ^= m[i & 3];
                                    }
                                }
                                if c.tx
                                    .write_or_queue(
                                        &mut c.stream,
                                        &self.poll,
                                        slot,
                                        &tmp[..2 + plen],
                                    )
                                    .is_err()
                                {
                                    drop_conn = true;
                                    break;
                                }
                            } else {
                                ws_encode_frame(&mut c.tx.buf, opcode, payload, mask, None);
                                queued = true;
                            }
                            self.local_frames += 1;
                        }
                    }
                }
            }
            if drop_conn {
                self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                self.close_slot(slot);
                return (pos, false, true);
            }
            if queued && !self.flush_slot(slot) {
                if closing {
                    self.local_done += 1;
                } else {
                    self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                }
                self.close_slot(slot);
                return (pos, false, true);
            }
            if closing && self.conns.get(slot).is_none_or(|c| c.tx.is_empty()) {
                self.local_done += 1;
                self.close_slot(slot);
                return (pos, false, true);
            }
        }

        (pos, false, false)
    }

    fn drain_read(&mut self, slot: usize, scratch: &mut [u8; 4096]) -> bool {
        for _ in 0..MAX_READS_PER_EVENT {
            let Some(c) = self.conns.get_mut(slot) else {
                return false;
            };
            let n = loop {
                match c.stream.read(scratch) {
                    Ok(n) => break Ok(n),
                    Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
                    Err(e) => break Err(e),
                }
            };
            match n {
                Ok(0) => {
                    if c.phase == WsSrvPhase::Open {
                        self.local_done += 1;
                    }
                    self.close_slot(slot);
                    return false;
                }
                Err(ref e) if e.kind() == ErrorKind::WouldBlock => return false,
                Err(_) => {
                    if c.closing {
                        self.local_done += 1;
                    } else {
                        self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                    }
                    self.close_slot(slot);
                    return false;
                }
                Ok(n) => {
                    if c.rx.is_empty() {
                        let (consumed, stop, closed) = self.process_bytes(slot, &scratch[..n]);
                        if stop {
                            return true;
                        }
                        if closed {
                            return false;
                        }
                        if consumed < n {
                            let c2 = self.conns.get_mut(slot).unwrap();
                            if c2.phase == WsSrvPhase::Handshake && (n - consumed) > MAX_HEADER_BYTES
                            {
                                self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                                self.close_slot(slot);
                                return false;
                            }
                            c2.rx.extend_from_slice(&scratch[consumed..n]);
                        }
                    } else {
                        let mut rx = std::mem::take(&mut c.rx);
                        rx.extend_from_slice(&scratch[..n]);
                        let (consumed, stop, closed) = self.process_bytes(slot, &rx);
                        if stop {
                            return true;
                        }
                        if closed {
                            return false;
                        }
                        if consumed == rx.len() {
                            // Leave c.rx as Vec::new() so idle buffer memory is freed.
                        } else {
                            if consumed > 0 {
                                rx.drain(..consumed);
                            }
                            let c2 = self.conns.get_mut(slot).unwrap();
                            if c2.phase == WsSrvPhase::Handshake && rx.len() > MAX_HEADER_BYTES {
                                self.ctrs.failed.fetch_add(1, Ordering::Relaxed);
                                self.close_slot(slot);
                                return false;
                            }
                            free_if_empty(&mut rx);
                            c2.rx = rx;
                        }
                    }
                }
            }
        }
        if self.conns.get(slot).is_some() {
            self.pending_reads.push(slot);
        }
        false
    }
}

fn ws_server_shard(
    shard: usize,
    port: u16,
    target: u64,
    timeout_ms: u64,
    port_tx: Option<mpsc::SyncSender<u16>>,
    ctrs: Arc<Shared>,
) {
    let fail_init = |ctrs: &Shared, port_tx: Option<mpsc::SyncSender<u16>>| {
        if let Some(tx) = port_tx {
            let _ = tx.send(0);
        }
        ctrs.failed.fetch_add(1, Ordering::Relaxed);
        ctrs.trigger_stop();
    };

    let Ok(mut listener) = bind_listener(loopback_addr(shard, port)) else {
        fail_init(&ctrs, port_tx);
        return;
    };
    let bound_port = listener.local_addr().map(|a| a.port()).unwrap_or(port);
    let Ok(poll) = Poll::new() else {
        fail_init(&ctrs, port_tx);
        return;
    };
    if poll
        .registry()
        .register(&mut listener, LISTENER_TOKEN, Interest::READABLE)
        .is_err()
    {
        fail_init(&ctrs, port_tx);
        return;
    }
    if let Ok(waker) = Waker::new(poll.registry(), WAKER_TOKEN) {
        ctrs.register_waker(shard, waker);
    }
    ctrs.mark_ready();
    if let Some(tx) = port_tx {
        let _ = tx.send(bound_port);
    }

    let mut st = WsSrvState {
        poll,
        conns: Slab::new(),
        pending_reads: Vec::new(),
        local_done: 0,
        local_frames: 0,
        ctrs: ctrs.clone(),
        target,
    };

    let mut events = Events::with_capacity(EVENTS_CAP);
    let mut scratch = [0u8; 4096];
    let mut retry_slots = Vec::new();
    let deadline = compute_deadline(Instant::now(), timeout_ms);
    let mut listener_pending = true;

    while !ctrs.is_stopped() {
        let now = Instant::now();
        if deadline.is_some_and(|d| now >= d) {
            ctrs.trigger_stop();
            break;
        }

        let mut acc_n = 0usize;
        if listener_pending {
            let mut transients = 0usize;
            listener_pending = false;
            while acc_n < ACCEPT_BATCH {
                match listener.accept() {
                    Ok((stream, _)) => {
                        let _ = stream.set_nodelay(true);
                        let slot = st.conns.insert(WsSrvConn {
                            stream,
                            phase: WsSrvPhase::Handshake,
                            rx: Vec::new(),
                            tx: TxBuf::new(false),
                            counted: false,
                            closing: false,
                        });
                        if st
                            .poll
                            .registry()
                            .register(
                                &mut st.conns.get_mut(slot).unwrap().stream,
                                Token(slot),
                                Interest::READABLE,
                            )
                            .is_err()
                        {
                            ctrs.failed.fetch_add(1, Ordering::Relaxed);
                            st.close_slot(slot);
                            break;
                        }
                        acc_n += 1;
                    }
                    Err(ref e) if e.kind() == ErrorKind::WouldBlock => break,
                    Err(ref e) if is_transient_accept(e) => {
                        transients += 1;
                        if transients >= ACCEPT_TRANSIENT_LIMIT {
                            listener_pending = true;
                            break;
                        }
                    }
                    Err(_) => {
                        ctrs.failed.fetch_add(1, Ordering::Relaxed);
                        ctrs.trigger_stop();
                        break;
                    }
                }
            }
            if acc_n >= ACCEPT_BATCH {
                listener_pending = true;
            }
        }
        if ctrs.is_stopped() {
            break;
        }

        if !st.pending_reads.is_empty() {
            std::mem::swap(&mut retry_slots, &mut st.pending_reads);
            for slot in retry_slots.drain(..) {
                if st.drain_read(slot, &mut scratch) {
                    break;
                }
            }
            if ctrs.is_stopped() {
                break;
            }
        }

        let more_pending = listener_pending || !st.pending_reads.is_empty();
        let wait = poll_timeout(now, more_pending, None, deadline);
        match st.poll.poll(&mut events, wait) {
            Ok(()) => {}
            Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(_) => {
                ctrs.failed.fetch_add(1, Ordering::Relaxed);
                ctrs.trigger_stop();
                break;
            }
        }

        for ev in events.iter() {
            let tok = ev.token();
            if tok == LISTENER_TOKEN {
                listener_pending = true;
                continue;
            }
            if tok == WAKER_TOKEN {
                continue;
            }
            let slot = tok.0;
            if st.conns.get(slot).is_none() {
                continue;
            }
            if (ev.is_writable() || ev.is_write_closed() || ev.is_error())
                && st.conns.get(slot).is_some_and(|c| !c.tx.is_empty())
            {
                let closing = st.conns.get(slot).unwrap().closing;
                if !st.flush_slot(slot) {
                    if closing {
                        st.local_done += 1;
                    } else {
                        ctrs.failed.fetch_add(1, Ordering::Relaxed);
                    }
                    st.close_slot(slot);
                    continue;
                }
                if closing && st.conns.get(slot).is_some_and(|c| c.tx.is_empty()) {
                    st.local_done += 1;
                    st.close_slot(slot);
                    continue;
                }
            }
            if ev.is_readable() || ev.is_read_closed() || ev.is_error() {
                if st.drain_read(slot, &mut scratch) {
                    break;
                }
            }
        }
    }

    ctrs.completed.fetch_add(st.local_done, Ordering::Relaxed);
    ctrs.frames_ok.fetch_add(st.local_frames, Ordering::Relaxed);
}

fn run_ws_server(
    port: u16,
    shards_in: u64,
    target: u64,
    timeout_ms: u64,
    ready_file: &str,
) -> ExitCode {
    let shards = shards_in.clamp(1, 63) as usize;
    let ctrs = Shared::new(shards, target == 0);
    let (port_tx, port_rx) = mpsc::sync_channel::<u16>(1);

    let mut handles = Vec::with_capacity(shards);
    {
        let c = ctrs.clone();
        handles.push(thread::spawn(move || {
            ws_server_shard(0, port, target, timeout_ms, Some(port_tx), c);
        }));
    }

    let actual_port = port_rx.recv().unwrap_or(0);
    if actual_port != 0 {
        for s in 1..shards {
            let c = ctrs.clone();
            handles.push(thread::spawn(move || {
                ws_server_shard(s, actual_port, target, timeout_ms, None, c);
            }));
        }
        ctrs.wait_all_ready(shards);
        if !ctrs.is_stopped() {
            let ready = format!("READY port={actual_port} shards={shards}\n");
            write_ready_atomic(ready_file, &ready);
            print_flushed(&ready);
        }
    }

    for h in handles {
        let _ = h.join();
    }

    let peak = ctrs.peak.load(Ordering::Acquire);
    let released = ctrs.released.load(Ordering::Acquire);
    let closed_conns = ctrs.completed.load(Ordering::Acquire);
    let frames_ok = ctrs.frames_ok.load(Ordering::Acquire);
    let failed = ctrs.failed.load(Ordering::Acquire);
    let line = format!(
        "{{\"suite\":\"ws\",\"role\":\"server\",\"impl\":\"{IMPL_NAME}\",\"target\":{target},\"shards\":{shards},\"peak_open\":{peak},\"barrier_met\":{released},\"closed_conns\":{closed_conns},\"frames_ok\":{frames_ok},\"failed\":{failed},\"rss_kib\":{},\"cpu_ms\":{}}}\n",
        read_vm_hwm_kib(),
        read_cpu_ms(),
    );
    print_flushed(&line);

    if failed > 0 || (target > 0 && !released) {
        ExitCode::from(1)
    } else {
        ExitCode::SUCCESS
    }
}

// ============================================================================
// WebSocket Client
// ============================================================================

#[derive(Clone, Copy, PartialEq, Eq)]
enum WsCliPhase {
    Connecting,
    Handshaking,
    WaitingBarrier,
    Messaging,
    Closing,
}

struct WsCliConn {
    stream: TcpStream,
    phase: WsCliPhase,
    rx: Vec<u8>,
    tx: TxBuf,
    id: u64,
    round_sent: u64,
    counted: bool,
    msg_start: Instant,
}

struct WsCliState {
    poll: Poll,
    conns: Slab<WsCliConn>,
    waiting: Vec<usize>,
    pending_reads: Vec<usize>,
    local_lats: Vec<u64>,
    lat_stride: u64,
    host_last_octet: u8,
    global_target: u64,
    rounds: u64,
    active: u64,
    local_done: u64,
    local_fail: u64,
    local_frames: u64,
    local_ck: u64,
    ctrs: Arc<Shared>,
}

impl WsCliState {
    fn close_slot(&mut self, slot: usize) {
        if let Some(mut c) = self.conns.remove(slot) {
            if c.counted {
                self.ctrs.leave();
            }
            let _ = self.poll.registry().deregister(&mut c.stream);
            self.active -= 1;
        }
    }

    fn finish_conn(&mut self, slot: usize, id: u64) {
        self.local_done += 1;
        if self.rounds == 0 {
            self.local_ck = self.local_ck.wrapping_add(checksum_tag(id, 0));
        }
        self.close_slot(slot);
    }

    fn send_upgrade(&mut self, slot: usize) -> bool {
        let Some(c) = self.conns.get_mut(slot) else {
            return false;
        };
        let key_b64 = base64_encode_16(&ws_nonce_for(c.id));
        let mut req = [0u8; 224];
        let len = {
            let mut cur = io::Cursor::new(&mut req[..]);
            let _ = write!(
                cur,
                "GET /ws HTTP/1.1\r\nHost: 127.0.0.{}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ",
                self.host_last_octet
            );
            let _ = cur.write_all(&key_b64);
            let _ = cur.write_all(b"\r\nSec-WebSocket-Version: 13\r\n\r\n");
            cur.position() as usize
        };
        c.phase = WsCliPhase::Handshaking;
        c.tx.write_or_queue(&mut c.stream, &self.poll, slot, &req[..len])
            .is_ok()
    }

    fn send_masked_text(&mut self, slot: usize, id: u64, round: u64, now: Instant) -> bool {
        let mut msg = [0u8; 48];
        let mlen = fmt_ws_msg(&mut msg, id, round);
        let mask = ws_mask_for(id, round);
        let mut frame = [0u8; 64];
        frame[0] = 0x80 | WS_OP_TEXT;
        frame[1] = 0x80 | (mlen as u8);
        frame[2..6].copy_from_slice(&mask);
        for i in 0..mlen {
            frame[6 + i] = msg[i] ^ mask[i & 3];
        }
        let Some(c) = self.conns.get_mut(slot) else {
            return false;
        };
        c.phase = WsCliPhase::Messaging;
        c.round_sent = round;
        c.msg_start = now;
        c.tx.write_or_queue(&mut c.stream, &self.poll, slot, &frame[..6 + mlen])
            .is_ok()
    }

    fn begin_close(&mut self, slot: usize, id: u64, mask_round: u64) {
        let mask = ws_mask_for(id, mask_round);
        let frame = [
            0x80 | WS_OP_CLOSE,
            0x80 | 2,
            mask[0],
            mask[1],
            mask[2],
            mask[3],
            0x03 ^ mask[0],
            0xe8 ^ mask[1],
        ];
        let res = {
            let Some(c) = self.conns.get_mut(slot) else {
                return;
            };
            c.tx.write_or_queue(&mut c.stream, &self.poll, slot, &frame)
        };
        match res {
            Err(_) => {
                self.local_fail += 1;
                self.close_slot(slot);
            }
            Ok(()) => {
                if self.conns.get(slot).is_some_and(|c| c.tx.is_empty()) {
                    self.finish_conn(slot, id);
                } else if let Some(c) = self.conns.get_mut(slot) {
                    c.phase = WsCliPhase::Closing;
                }
            }
        }
    }

    fn start_after_barrier(&mut self, slot: usize, now: Instant) {
        let Some(id) = self.conns.get(slot).map(|c| c.id) else {
            return;
        };
        if self.rounds == 0 {
            self.begin_close(slot, id, 0);
        } else if !self.send_masked_text(slot, id, 1, now) {
            self.local_fail += 1;
            self.close_slot(slot);
        }
    }

    /// Returns `(consumed, closed_slot)`.
    fn process_bytes(&mut self, slot: usize, data: &[u8], now: Instant) -> (usize, bool) {
        let mut pos = 0usize;

        if self.conns.get(slot).map(|c| c.phase) == Some(WsCliPhase::Handshaking) {
            let Some(hend) = find_head_end(data) else {
                return (0, false);
            };
            let head = &data[..hend];
            let id = self.conns.get(slot).unwrap().id;
            let expected_accept = ws_accept_key(&base64_encode_16(&ws_nonce_for(id)));
            let status_ok = hend >= 12 && &head[9..12] == b"101";
            let accept_ok = parse_header_ci(head, "sec-websocket-accept")
                .is_some_and(|v| v.as_bytes() == expected_accept);
            if !status_ok || !accept_ok {
                self.local_fail += 1;
                self.close_slot(slot);
                return (hend, true);
            }
            {
                let c = self.conns.get_mut(slot).unwrap();
                if !c.counted {
                    c.counted = true;
                    let cur = self.ctrs.enter();
                    if cur >= self.global_target {
                        self.ctrs.release();
                    }
                }
            }
            if self.ctrs.is_released() {
                self.start_after_barrier(slot, now);
                if self.conns.get(slot).is_none() {
                    return (hend, true);
                }
            } else if let Some(c) = self.conns.get_mut(slot) {
                c.phase = WsCliPhase::WaitingBarrier;
                self.waiting.push(slot);
            }
            pos = hend;
        }

        if self.conns.get(slot).map(|c| c.phase) == Some(WsCliPhase::Messaging) && pos < data.len()
        {
            while pos < data.len() {
                match ws_decode_frame(&data[pos..], MAX_WS_PAYLOAD) {
                    WsDecoded::Incomplete => break,
                    WsDecoded::Invalid => {
                        self.local_fail += 1;
                        self.close_slot(slot);
                        return (pos, true);
                    }
                    WsDecoded::Frame {
                        opcode,
                        mask,
                        payload_start,
                        payload_end,
                        consumed,
                    } => {
                        if mask.is_some() {
                            self.local_fail += 1;
                            self.close_slot(slot);
                            return (pos, true);
                        }
                        let payload = &data[pos + payload_start..pos + payload_end];
                        pos += consumed;
                        match opcode {
                            WS_OP_TEXT => {
                                let (id, round_sent, msg_start) = {
                                    let c = self.conns.get(slot).unwrap();
                                    (c.id, c.round_sent, c.msg_start)
                                };
                                let mut exp = [0u8; 48];
                                let elen = fmt_ws_msg(&mut exp, id, round_sent);
                                if payload != &exp[..elen] {
                                    self.local_fail += 1;
                                    self.close_slot(slot);
                                    return (pos, true);
                                }
                                self.local_frames += 1;
                                self.local_ck =
                                    self.local_ck.wrapping_add(checksum_tag(id, round_sent));
                                if self.local_frames % self.lat_stride == 0
                                    && self.local_lats.len() < 4096
                                {
                                    self.local_lats.push(
                                        now.saturating_duration_since(msg_start).as_micros() as u64,
                                    );
                                }
                                if round_sent >= self.rounds {
                                    self.begin_close(slot, id, self.rounds.wrapping_add(1));
                                    return (pos, self.conns.get(slot).is_none());
                                } else if !self.send_masked_text(slot, id, round_sent + 1, now) {
                                    self.local_fail += 1;
                                    self.close_slot(slot);
                                    return (pos, true);
                                }
                            }
                            WS_OP_PING | WS_OP_PONG => {}
                            _ => {
                                self.local_fail += 1;
                                self.close_slot(slot);
                                return (pos, true);
                            }
                        }
                    }
                }
            }
        }

        (pos, false)
    }

    fn drain_read(&mut self, slot: usize, scratch: &mut [u8; 4096], now: Instant) {
        for _ in 0..MAX_READS_PER_EVENT {
            let Some(c) = self.conns.get_mut(slot) else {
                return;
            };
            let n = loop {
                match c.stream.read(scratch) {
                    Ok(n) => break Ok(n),
                    Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
                    Err(e) => break Err(e),
                }
            };
            match n {
                Ok(0) => {
                    let (phase, id, tx_empty) = (c.phase, c.id, c.tx.is_empty());
                    if phase == WsCliPhase::Closing && tx_empty {
                        self.finish_conn(slot, id);
                    } else {
                        self.local_fail += 1;
                        self.close_slot(slot);
                    }
                    return;
                }
                Err(ref e) if e.kind() == ErrorKind::WouldBlock => return,
                Err(_) => {
                    self.local_fail += 1;
                    self.close_slot(slot);
                    return;
                }
                Ok(n) => {
                    if c.phase == WsCliPhase::Closing {
                        continue;
                    }
                    if c.rx.is_empty() {
                        let (consumed, closed) = self.process_bytes(slot, &scratch[..n], now);
                        if closed {
                            return;
                        }
                        if consumed < n {
                            let c2 = self.conns.get_mut(slot).unwrap();
                            if c2.phase == WsCliPhase::Handshaking
                                && (n - consumed) > MAX_HEADER_BYTES
                            {
                                self.local_fail += 1;
                                self.close_slot(slot);
                                return;
                            }
                            c2.rx.extend_from_slice(&scratch[consumed..n]);
                        }
                    } else {
                        let mut rx = std::mem::take(&mut c.rx);
                        rx.extend_from_slice(&scratch[..n]);
                        let (consumed, closed) = self.process_bytes(slot, &rx, now);
                        if closed {
                            return;
                        }
                        if consumed < rx.len() {
                            if consumed > 0 {
                                rx.drain(..consumed);
                            }
                            let c2 = self.conns.get_mut(slot).unwrap();
                            if c2.phase == WsCliPhase::Handshaking && rx.len() > MAX_HEADER_BYTES {
                                self.local_fail += 1;
                                self.close_slot(slot);
                                return;
                            }
                            free_if_empty(&mut rx);
                            c2.rx = rx;
                        }
                    }
                }
            }
        }
        if self.conns.get(slot).is_some() {
            self.pending_reads.push(slot);
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn ws_client_shard(
    shard: usize,
    shards: usize,
    port: u16,
    count: u64,
    global_target: u64,
    rounds: u64,
    timeout_ms: u64,
    ctrs: Arc<Shared>,
    lats_out: Arc<Mutex<Vec<u64>>>,
) {
    if count == 0 {
        return;
    }
    let addr = loopback_addr(shard, port);
    let Ok(poll) = Poll::new() else {
        ctrs.failed.fetch_add(count, Ordering::Relaxed);
        return;
    };
    if let Ok(waker) = Waker::new(poll.registry(), WAKER_TOKEN) {
        ctrs.register_waker(shard, waker);
    }

    let lat_stride = (count.saturating_mul(rounds.max(1)) / 4096).max(1);
    let start = Instant::now();
    let deadline = compute_deadline(start, timeout_ms);
    let mut st = WsCliState {
        poll,
        conns: Slab::new(),
        waiting: Vec::new(),
        pending_reads: Vec::new(),
        local_lats: Vec::new(),
        lat_stride,
        host_last_octet: 1 + (shard % 250) as u8,
        global_target,
        rounds,
        active: 0,
        local_done: 0,
        local_fail: 0,
        local_frames: 0,
        local_ck: 0,
        ctrs: ctrs.clone(),
    };

    let mut events = Events::with_capacity(EVENTS_CAP);
    let mut scratch = [0u8; 4096];
    let mut retry_slots = Vec::new();
    let mut started = 0u64;
    let mut barrier_started = false;

    while started < count || st.active > 0 {
        let now = Instant::now();
        if deadline.is_some_and(|d| now >= d) {
            break;
        }

        let mut batch = 0usize;
        while started < count && batch < CONNECT_BATCH {
            let gid = (shard as u64) + started * (shards as u64);
            started += 1;
            batch += 1;
            match TcpStream::connect(addr) {
                Ok(stream) => {
                    let _ = stream.set_nodelay(true);
                    let slot = st.conns.insert(WsCliConn {
                        stream,
                        phase: WsCliPhase::Connecting,
                        rx: Vec::new(),
                        tx: TxBuf::new(true),
                        id: gid,
                        round_sent: 0,
                        counted: false,
                        msg_start: now,
                    });
                    if st
                        .poll
                        .registry()
                        .register(
                            &mut st.conns.get_mut(slot).unwrap().stream,
                            Token(slot),
                            Interest::READABLE | Interest::WRITABLE,
                        )
                        .is_err()
                    {
                        st.conns.remove(slot);
                        st.local_fail += 1;
                        continue;
                    }
                    st.active += 1;
                }
                Err(_) => {
                    st.local_fail += 1;
                }
            }
        }

        if !barrier_started && ctrs.is_released() {
            barrier_started = true;
            let waiting = std::mem::take(&mut st.waiting);
            for s in waiting {
                if st
                    .conns
                    .get(s)
                    .is_some_and(|c| c.phase == WsCliPhase::WaitingBarrier)
                {
                    st.start_after_barrier(s, now);
                }
            }
        }

        if !st.pending_reads.is_empty() {
            std::mem::swap(&mut retry_slots, &mut st.pending_reads);
            for slot in retry_slots.drain(..) {
                st.drain_read(slot, &mut scratch, now);
            }
        }

        if st.active == 0 && started >= count {
            break;
        }

        let more_pending = started < count || !st.pending_reads.is_empty();
        let wait = poll_timeout(now, more_pending, None, deadline);
        match st.poll.poll(&mut events, wait) {
            Ok(()) => {}
            Err(ref e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(_) => break,
        }
        let ev_now = Instant::now();

        for ev in events.iter() {
            let tok = ev.token();
            if tok == WAKER_TOKEN {
                continue;
            }
            let slot = tok.0;
            let Some(phase) = st.conns.get(slot).map(|c| c.phase) else {
                continue;
            };

            if phase == WsCliPhase::Connecting {
                let c = st.conns.get_mut(slot).unwrap();
                let mut err = !matches!(c.stream.take_error(), Ok(None)) || ev.is_error();
                if !err {
                    if !ev.is_writable() {
                        if ev.is_write_closed() {
                            err = true;
                        } else {
                            continue;
                        }
                    } else {
                        match c.stream.peer_addr() {
                            Ok(_) => {}
                            Err(ref e) if is_connect_pending(e) && !ev.is_write_closed() => {
                                continue;
                            }
                            Err(_) => err = true,
                        }
                    }
                }
                if err || !st.send_upgrade(slot) {
                    st.local_fail += 1;
                    st.close_slot(slot);
                    continue;
                }
            }

            if (ev.is_writable() || ev.is_write_closed() || ev.is_error())
                && st.conns.get(slot).is_some_and(|c| !c.tx.is_empty())
            {
                let flush_ok = {
                    let c = st.conns.get_mut(slot).unwrap();
                    c.tx.flush(&mut c.stream, &st.poll, slot).is_ok()
                };
                if !flush_ok {
                    st.local_fail += 1;
                    st.close_slot(slot);
                    continue;
                }
                if let Some(c) = st.conns.get(slot) {
                    if c.phase == WsCliPhase::Closing && c.tx.is_empty() {
                        let id = c.id;
                        st.finish_conn(slot, id);
                        continue;
                    }
                }
            }

            if ev.is_readable() || ev.is_read_closed() || ev.is_error() {
                st.drain_read(slot, &mut scratch, ev_now);
            }
        }
    }

    if st.active > 0 {
        st.local_fail += st.active;
    }
    if started < count {
        st.local_fail += count - started;
    }
    ctrs.completed.fetch_add(st.local_done, Ordering::Relaxed);
    ctrs.failed.fetch_add(st.local_fail, Ordering::Relaxed);
    ctrs.frames_ok.fetch_add(st.local_frames, Ordering::Relaxed);
    ctrs.checksum.fetch_add(st.local_ck, Ordering::Relaxed);
    lats_out.lock().unwrap().extend_from_slice(&st.local_lats);
}

fn run_ws_client(
    port: u16,
    shards_in: u64,
    target: u64,
    rounds: u64,
    timeout_ms: u64,
) -> ExitCode {
    let shards = shards_in.clamp(1, 63) as usize;
    let ctrs = Shared::new(shards, target == 0);
    let lats = Arc::new(Mutex::new(Vec::<u64>::new()));
    let t0 = Instant::now();

    let mut handles = Vec::with_capacity(shards);
    for s in 0..shards {
        let sc = shard_share(target, shards as u64, s as u64);
        let c = ctrs.clone();
        let l = lats.clone();
        handles.push(thread::spawn(move || {
            ws_client_shard(s, shards, port, sc, target, rounds, timeout_ms, c, l);
        }));
    }
    for h in handles {
        let _ = h.join();
    }

    let wall_ns = t0.elapsed().as_nanos().max(1) as u64;
    let wall_ms = wall_ns / 1_000_000;
    let (p50, p99) = {
        let mut v = lats.lock().unwrap();
        v.sort_unstable();
        (pct_sorted(&v, 50, 100), pct_sorted(&v, 99, 100))
    };

    let peak = ctrs.peak.load(Ordering::Acquire);
    let completed = ctrs.completed.load(Ordering::Acquire);
    let frames_ok = ctrs.frames_ok.load(Ordering::Acquire);
    let failed = ctrs.failed.load(Ordering::Acquire);
    let checksum = ctrs.checksum.load(Ordering::Acquire);

    let line = format!(
        "{{\"suite\":\"ws\",\"role\":\"client\",\"impl\":\"{IMPL_NAME}\",\"target\":{target},\"rounds\":{rounds},\"shards\":{shards},\"peak_open\":{peak},\"completed\":{completed},\"frames_ok\":{frames_ok},\"failed\":{failed},\"wall_ms\":{wall_ms},\"p50_us\":{p50},\"p99_us\":{p99},\"checksum\":{checksum},\"rss_kib\":{},\"cpu_ms\":{}}}\n",
        read_vm_hwm_kib(),
        read_cpu_ms(),
    );
    print_flushed(&line);

    if failed > 0 || completed != target || target.checked_mul(rounds) != Some(frames_ok) {
        ExitCode::from(1)
    } else {
        ExitCode::SUCCESS
    }
}

fn send_stop(port: u16) -> ExitCode {
    if let Ok(mut stream) = std::net::TcpStream::connect(loopback_addr(0, port)) {
        let _ = stream.write_all(b"GET /__stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
        let _ = stream.flush();
    }
    ExitCode::SUCCESS
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().collect();
    let sub = args.get(1).map(String::as_str).unwrap_or("help");
    match sub {
        "http-server" => {
            let port = arg_u64(&args, "port", 0) as u16;
            let shards = arg_u64(&args, "shards", 1);
            let mode_s = arg_str(&args, "mode").unwrap_or("barrier");
            let Some(mode) = HttpMode::parse(mode_s, true) else {
                eprintln!(
                    "error: unknown --mode '{mode_s}' (expected barrier, active, reconnect, delay)"
                );
                return ExitCode::from(2);
            };
            let target = arg_u64(&args, "target", 1000);
            let delay_ms = arg_u64(&args, "delay-ms", 0);
            let retry_503 = arg_u64(&args, "retry-503", 0) != 0;
            let timeout_ms = arg_u64(&args, "timeout-ms", 60_000);
            let ready_file = arg_str(&args, "ready-file").unwrap_or("");
            run_http_server(port, shards, mode, target, delay_ms, retry_503, timeout_ms, ready_file)
        }
        "http-client" => {
            let port = arg_u64(&args, "port", 18080) as u16;
            let shards = arg_u64(&args, "shards", 1);
            let mode_s = arg_str(&args, "mode").unwrap_or("barrier");
            let Some(mode) = HttpMode::parse(mode_s, false) else {
                eprintln!(
                    "error: unknown --mode '{mode_s}' (expected barrier, active, reconnect)"
                );
                return ExitCode::from(2);
            };
            let target = arg_u64(&args, "target", 1000);
            let total = arg_u64(&args, "total", target);
            let rounds = arg_u64(&args, "rounds", 1);
            let driver = arg_str(&args, "driver").unwrap_or("poll");
            let timeout_ms = arg_u64(&args, "timeout-ms", 60_000);
            run_http_client(port, shards, mode, target, total, rounds, driver, timeout_ms)
        }
        "stop" => {
            let port = arg_u64(&args, "port", 18080) as u16;
            send_stop(port)
        }
        "ws-server" => {
            let port = arg_u64(&args, "port", 0) as u16;
            let shards = arg_u64(&args, "shards", 1);
            let target = arg_u64(&args, "target", 1000);
            let timeout_ms = arg_u64(&args, "timeout-ms", 60_000);
            let ready_file = arg_str(&args, "ready-file").unwrap_or("");
            run_ws_server(port, shards, target, timeout_ms, ready_file)
        }
        "ws-client" => {
            let port = arg_u64(&args, "port", 18080) as u16;
            let shards = arg_u64(&args, "shards", 1);
            let target = arg_u64(&args, "target", 1000);
            let rounds = arg_u64(&args, "rounds", 1);
            let timeout_ms = arg_u64(&args, "timeout-ms", 60_000);
            run_ws_client(port, shards, target, rounds, timeout_ms)
        }
        _ => {
            eprintln!("usage: rust-mio-c10k <http-server|http-client|stop|ws-server|ws-client> [--flags]");
            ExitCode::from(2)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rfc6455_accept_vector() {
        let accept = ws_accept_key(b"dGhlIHNhbXBsZSBub25jZQ==");
        assert_eq!(&accept, b"s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    }

    #[test]
    fn base64_16_padding() {
        assert_eq!(&base64_encode_16(&[0u8; 16]), b"AAAAAAAAAAAAAAAAAAAAAA==");
        assert_eq!(&base64_encode_16(b"0123456789abcdef"), b"MDEyMzQ1Njc4OWFiY2RlZg==");
    }

    #[test]
    fn ws_frame_roundtrip_lengths() {
        for len in [0usize, 1, 125, 126, 127, 1000, 65536] {
            let payload: Vec<u8> = (0..len).map(|i| (i & 0xff) as u8).collect();
            let mask = [0x12, 0x34, 0x56, 0x78];
            let mut wire = Vec::new();
            ws_encode_frame(&mut wire, WS_OP_TEXT, &payload, None, Some(mask));
            match ws_decode_frame(&wire, MAX_WS_PAYLOAD) {
                WsDecoded::Frame {
                    opcode,
                    mask: m,
                    payload_start,
                    payload_end,
                    consumed,
                } => {
                    assert_eq!(opcode, WS_OP_TEXT);
                    assert_eq!(m, Some(mask));
                    assert_eq!(consumed, wire.len());
                    let mut out = Vec::new();
                    ws_encode_frame(&mut out, opcode, &wire[payload_start..payload_end], m, None);
                    match ws_decode_frame(&out, MAX_WS_PAYLOAD) {
                        WsDecoded::Frame {
                            payload_start: s2,
                            payload_end: e2,
                            ..
                        } => assert_eq!(&out[s2..e2], &payload[..]),
                        _ => panic!("decode unmasked failed for len {len}"),
                    }
                }
                _ => panic!("decode masked failed for len {len}"),
            }
        }
    }
}