#![forbid(unsafe_code)]

use std::collections::HashSet;
use std::env;
use std::fs::{self, File};
use std::io::{self, Write};
use std::net::{Ipv4Addr, SocketAddr, SocketAddrV4};
use std::path::Path;
use std::process::ExitCode;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use tokio::io::AsyncWriteExt;
use tokio::net::{TcpListener, TcpSocket, TcpStream};
use tokio::sync::{Notify, Semaphore};
use tokio::time::Instant as TokioInstant;

const IMPL: &str = "rust-tokio";
const LISTEN_BACKLOG: u32 = 4096;
const MAX_HEAD_BYTES: usize = 16 * 1024;
const MAX_WS_PAYLOAD: usize = 65_536;
const WS_GUID: &str = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
const CONNECT_CONCURRENCY_PER_SHARD: usize = 512;

const RESP_200_CLOSE: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
const RESP_200_KA: &[u8] =
    b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok";
const RESP_503_CLOSE: &[u8] =
    b"HTTP/1.1 503 Service Unavailable\r\nContent-Length: 5\r\nConnection: close\r\n\r\nretry";
const WS_EMPTY_CLOSE: &[u8] = &[0x88, 0x00];

#[derive(Clone, Copy, PartialEq, Eq)]
enum HttpMode {
    Barrier,
    Active,
    Reconnect,
    Delay,
}

impl HttpMode {
    fn parse(s: &str) -> Option<Self> {
        match s {
            "barrier" => Some(Self::Barrier),
            "active" => Some(Self::Active),
            "reconnect" => Some(Self::Reconnect),
            "delay" => Some(Self::Delay),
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

struct Gate {
    flag: AtomicBool,
    notify: Notify,
}

impl Gate {
    fn new(initial: bool) -> Self {
        Self {
            flag: AtomicBool::new(initial),
            notify: Notify::new(),
        }
    }

    fn set(&self) {
        if !self.flag.swap(true, Ordering::SeqCst) {
            self.notify.notify_waiters();
        }
    }

    fn is_set(&self) -> bool {
        self.flag.load(Ordering::Acquire)
    }

    async fn wait(&self) {
        if self.flag.load(Ordering::SeqCst) {
            return;
        }
        let notified = self.notify.notified();
        tokio::pin!(notified);
        notified.as_mut().enable();
        if self.flag.load(Ordering::SeqCst) {
            return;
        }
        notified.await;
    }
}

struct TaskTracker {
    active: AtomicUsize,
    done: Notify,
}

impl TaskTracker {
    fn new() -> Self {
        Self {
            active: AtomicUsize::new(0),
            done: Notify::new(),
        }
    }

    fn enter(self: &Arc<Self>) -> TaskGuard {
        self.active.fetch_add(1, Ordering::AcqRel);
        TaskGuard {
            tracker: Arc::clone(self),
        }
    }

    async fn wait_zero(&self) {
        loop {
            if self.active.load(Ordering::SeqCst) == 0 {
                return;
            }
            let notified = self.done.notified();
            tokio::pin!(notified);
            notified.as_mut().enable();
            if self.active.load(Ordering::SeqCst) == 0 {
                return;
            }
            notified.await;
        }
    }
}

struct TaskGuard {
    tracker: Arc<TaskTracker>,
}

impl Drop for TaskGuard {
    fn drop(&mut self) {
        if self.tracker.active.fetch_sub(1, Ordering::SeqCst) == 1 {
            self.tracker.done.notify_waiters();
        }
    }
}

struct InFlightGuard<'a> {
    counter: &'a AtomicU64,
}

impl<'a> InFlightGuard<'a> {
    fn enter(counter: &'a AtomicU64, peak: &AtomicU64) -> (Self, u64) {
        let cur = counter.fetch_add(1, Ordering::AcqRel) + 1;
        update_max(peak, cur);
        (Self { counter }, cur)
    }
}

impl Drop for InFlightGuard<'_> {
    fn drop(&mut self) {
        self.counter.fetch_sub(1, Ordering::AcqRel);
    }
}

fn update_max(at: &AtomicU64, val: u64) {
    let mut prev = at.load(Ordering::Relaxed);
    while val > prev {
        match at.compare_exchange_weak(prev, val, Ordering::AcqRel, Ordering::Relaxed) {
            Ok(_) => break,
            Err(cur) => prev = cur,
        }
    }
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
fn shard_share(total: u64, shards: u64, s: u64) -> u64 {
    let base = total / shards;
    let rem = total % shards;
    if s < rem {
        base + 1
    } else {
        base
    }
}

#[inline]
fn loopback_addr(shard: u64, port: u16) -> SocketAddr {
    let last = 1u8 + (shard % 250) as u8;
    SocketAddr::V4(SocketAddrV4::new(Ipv4Addr::new(127, 0, 0, last), port))
}

fn ws_mask_for(id: u64, round: u64) -> [u8; 4] {
    let m = mix64(id ^ mix64(round.wrapping_add(1)));
    let b = [
        m as u8,
        (m >> 8) as u8,
        (m >> 16) as u8,
        (m >> 24) as u8,
    ];
    if b == [0, 0, 0, 0] {
        [1, 2, 3, 4]
    } else {
        b
    }
}

fn ws_nonce_for(id: u64) -> [u8; 16] {
    let lo = mix64(id.wrapping_add(0x1234));
    let hi = mix64(lo ^ 0x5678);
    let mut out = [0u8; 16];
    out[..8].copy_from_slice(&lo.to_le_bytes());
    out[8..].copy_from_slice(&hi.to_le_bytes());
    out
}

// Inline RFC 3174 SHA-1 (wrapping arithmetic, safe with -C overflow-checks=yes).
fn sha1(data: &[u8]) -> [u8; 20] {
    let mut h0: u32 = 0x6745_2301;
    let mut h1: u32 = 0xefcd_ab89;
    let mut h2: u32 = 0x98ba_dcfe;
    let mut h3: u32 = 0x1032_5476;
    let mut h4: u32 = 0xc3d2_e1f0;

    let bit_len = (data.len() as u64).wrapping_mul(8);
    let mut msg = Vec::with_capacity(data.len() + 72);
    msg.extend_from_slice(data);
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bit_len.to_be_bytes());

    let mut w = [0u32; 80];
    for chunk in msg.chunks_exact(64) {
        for (i, word) in chunk.chunks_exact(4).enumerate() {
            w[i] = u32::from_be_bytes([word[0], word[1], word[2], word[3]]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }

        let (mut a, mut b, mut c, mut d, mut e) = (h0, h1, h2, h3, h4);
        for (i, &wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | ((!b) & d), 0x5a82_7999u32),
                20..=39 => (b ^ c ^ d, 0x6ed9_eba1u32),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8f1b_bcdc_u32),
                _ => (b ^ c ^ d, 0xca62_c1d6_u32),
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

        h0 = h0.wrapping_add(a);
        h1 = h1.wrapping_add(b);
        h2 = h2.wrapping_add(c);
        h3 = h3.wrapping_add(d);
        h4 = h4.wrapping_add(e);
    }

    let mut out = [0u8; 20];
    out[0..4].copy_from_slice(&h0.to_be_bytes());
    out[4..8].copy_from_slice(&h1.to_be_bytes());
    out[8..12].copy_from_slice(&h2.to_be_bytes());
    out[12..16].copy_from_slice(&h3.to_be_bytes());
    out[16..20].copy_from_slice(&h4.to_be_bytes());
    out
}

fn base64_encode(input: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(input.len().div_ceil(3) * 4);
    let mut chunks = input.chunks_exact(3);
    for c in &mut chunks {
        let n = ((c[0] as u32) << 16) | ((c[1] as u32) << 8) | (c[2] as u32);
        out.push(TABLE[((n >> 18) & 0x3f) as usize] as char);
        out.push(TABLE[((n >> 12) & 0x3f) as usize] as char);
        out.push(TABLE[((n >> 6) & 0x3f) as usize] as char);
        out.push(TABLE[(n & 0x3f) as usize] as char);
    }
    let rem = chunks.remainder();
    match rem.len() {
        1 => {
            let n = (rem[0] as u32) << 16;
            out.push(TABLE[((n >> 18) & 0x3f) as usize] as char);
            out.push(TABLE[((n >> 12) & 0x3f) as usize] as char);
            out.push('=');
            out.push('=');
        }
        2 => {
            let n = ((rem[0] as u32) << 16) | ((rem[1] as u32) << 8);
            out.push(TABLE[((n >> 18) & 0x3f) as usize] as char);
            out.push(TABLE[((n >> 12) & 0x3f) as usize] as char);
            out.push(TABLE[((n >> 6) & 0x3f) as usize] as char);
            out.push('=');
        }
        _ => {}
    }
    out
}

fn ws_accept_key(key: &str) -> String {
    let mut buf = Vec::with_capacity(key.len() + WS_GUID.len());
    buf.extend_from_slice(key.as_bytes());
    buf.extend_from_slice(WS_GUID.as_bytes());
    base64_encode(&sha1(&buf))
}

fn find_head_end(data: &[u8]) -> Option<usize> {
    data.windows(4)
        .position(|w| w == b"\r\n\r\n")
        .map(|i| i + 4)
}

fn parse_get_target(head: &str) -> Option<&str> {
    let rest = head.strip_prefix("GET ")?;
    let sp = rest.find(' ')?;
    Some(&rest[..sp])
}

fn parse_header_ci<'a>(head: &'a str, name_lower: &str) -> Option<&'a str> {
    for line in head.split("\r\n").skip(1) {
        if let Some((k, v)) = line.split_once(':') {
            if k.trim().eq_ignore_ascii_case(name_lower) {
                return Some(v.trim());
            }
        }
    }
    None
}

fn consume_prefix(buf: &mut Vec<u8>, n: usize) {
    if n >= buf.len() {
        *buf = Vec::new();
    } else if n > 0 {
        buf.drain(..n);
        buf.shrink_to_fit();
    }
}

fn free_if_empty(buf: &mut Vec<u8>) {
    if buf.is_empty() && buf.capacity() > 0 {
        *buf = Vec::new();
    }
}

// Wait for socket readability before allocating any receive buffer so idle
// connections hold zero heap buffer bytes.
async fn read_more(stream: &TcpStream, buf: &mut Vec<u8>, chunk: usize) -> io::Result<usize> {
    loop {
        stream.readable().await?;
        if buf.capacity() - buf.len() < chunk {
            buf.reserve(chunk);
        }
        match stream.try_read_buf(buf) {
            Ok(n) => {
                free_if_empty(buf);
                return Ok(n);
            }
            Err(ref e) if e.kind() == io::ErrorKind::WouldBlock => {
                free_if_empty(buf);
                continue;
            }
            Err(e) => {
                free_if_empty(buf);
                return Err(e);
            }
        }
    }
}

enum HeadRead {
    Eof,
    Found(usize),
    TooLarge,
}

async fn read_http_head(stream: &TcpStream, buf: &mut Vec<u8>) -> io::Result<HeadRead> {
    loop {
        if let Some(end) = find_head_end(buf) {
            return Ok(HeadRead::Found(end));
        }
        if buf.len() >= MAX_HEAD_BYTES {
            return Ok(HeadRead::TooLarge);
        }
        let n = read_more(stream, buf, 256).await?;
        if n == 0 {
            return Ok(HeadRead::Eof);
        }
    }
}

enum WsDecode {
    Incomplete,
    Frame {
        opcode: u8,
        payload: Vec<u8>,
        consumed: usize,
    },
    Invalid,
}

fn ws_decode_frame(buf: &[u8], expect_masked: bool) -> WsDecode {
    if buf.len() < 2 {
        return WsDecode::Incomplete;
    }
    let b0 = buf[0];
    let b1 = buf[1];
    if (b0 & 0x70) != 0 {
        return WsDecode::Invalid;
    }
    let opcode = b0 & 0x0f;
    let masked = (b1 & 0x80) != 0;
    if masked != expect_masked {
        return WsDecode::Invalid;
    }
    let len7 = (b1 & 0x7f) as u64;
    let (payload_len, mut pos) = match len7 {
        0..=125 => (len7, 2usize),
        126 => {
            if buf.len() < 4 {
                return WsDecode::Incomplete;
            }
            (u16::from_be_bytes([buf[2], buf[3]]) as u64, 4usize)
        }
        _ => {
            if buf.len() < 10 {
                return WsDecode::Incomplete;
            }
            let len = u64::from_be_bytes([
                buf[2], buf[3], buf[4], buf[5], buf[6], buf[7], buf[8], buf[9],
            ]);
            if (len & (1u64 << 63)) != 0 {
                return WsDecode::Invalid;
            }
            (len, 10usize)
        }
    };
    if payload_len > MAX_WS_PAYLOAD as u64 {
        return WsDecode::Invalid;
    }
    let mask = if masked {
        if buf.len() < pos + 4 {
            return WsDecode::Incomplete;
        }
        let m = [buf[pos], buf[pos + 1], buf[pos + 2], buf[pos + 3]];
        pos += 4;
        Some(m)
    } else {
        None
    };
    let plen = payload_len as usize;
    let total = pos + plen;
    if buf.len() < total {
        return WsDecode::Incomplete;
    }
    let mut payload = if plen == 0 {
        Vec::new()
    } else {
        buf[pos..total].to_vec()
    };
    if let Some(m) = mask {
        for (i, byte) in payload.iter_mut().enumerate() {
            *byte ^= m[i & 3];
        }
    }
    WsDecode::Frame {
        opcode,
        payload,
        consumed: total,
    }
}

fn ws_encode_frame(opcode: u8, payload: &[u8], mask: Option<[u8; 4]>) -> Vec<u8> {
    let plen = payload.len();
    let header_len = 2
        + if plen < 126 {
            0
        } else if plen <= u16::MAX as usize {
            2
        } else {
            8
        }
        + if mask.is_some() { 4 } else { 0 };
    let mut out = Vec::with_capacity(header_len + plen);
    out.push(0x80 | (opcode & 0x0f));
    let mask_bit = if mask.is_some() { 0x80 } else { 0x00 };
    if plen < 126 {
        out.push(mask_bit | (plen as u8));
    } else if plen <= u16::MAX as usize {
        out.push(mask_bit | 126);
        out.extend_from_slice(&(plen as u16).to_be_bytes());
    } else {
        out.push(mask_bit | 127);
        out.extend_from_slice(&(plen as u64).to_be_bytes());
    }
    if let Some(m) = mask {
        out.extend_from_slice(&m);
        for (i, &b) in payload.iter().enumerate() {
            out.push(b ^ m[i & 3]);
        }
    } else {
        out.extend_from_slice(payload);
    }
    out
}

fn write_ready_atomic(path: &str, line: &str) -> io::Result<()> {
    let target = Path::new(path);
    let pid = std::process::id();
    let file_name = target
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("ready");
    let tmp_name = format!(".{file_name}.tmp.{pid}");
    let tmp_path = match target.parent() {
        Some(p) if !p.as_os_str().is_empty() => p.join(tmp_name),
        _ => Path::new(&tmp_name).to_path_buf(),
    };
    {
        let mut f = File::create(&tmp_path)?;
        f.write_all(line.as_bytes())?;
        f.flush()?;
    }
    fs::rename(&tmp_path, target)
}

fn emit_ready(ready_file: &str, port: u16, shards: u64) -> io::Result<()> {
    let line = format!("READY port={port} shards={shards}\n");
    if !ready_file.is_empty() {
        write_ready_atomic(ready_file, &line)?;
    }
    let mut out = io::stdout().lock();
    let _ = out.write_all(line.as_bytes());
    let _ = out.flush();
    Ok(())
}

fn println_flush(line: &str) {
    let mut out = io::stdout().lock();
    let _ = out.write_all(line.as_bytes());
    let _ = out.write_all(b"\n");
    let _ = out.flush();
}

fn read_vm_hwm_kib() -> u64 {
    let Ok(raw) = fs::read_to_string("/proc/self/status") else {
        return 0;
    };
    for line in raw.lines() {
        if let Some(rest) = line.strip_prefix("VmHWM:") {
            if let Some(num) = rest.split_whitespace().next() {
                if let Ok(v) = num.parse::<u64>() {
                    return v;
                }
            }
        }
    }
    0
}

fn read_cpu_ms() -> u64 {
    let Ok(raw) = fs::read_to_string("/proc/self/stat") else {
        return 0;
    };
    let Some(rp) = raw.rfind(") ") else {
        return 0;
    };
    let mut fields = raw[rp + 2..].split(' ');
    let utime = fields
        .nth(11)
        .and_then(|s| s.parse::<u64>().ok())
        .unwrap_or(0);
    let stime = fields
        .next()
        .and_then(|s| s.parse::<u64>().ok())
        .unwrap_or(0);
    utime.saturating_add(stime).saturating_mul(10)
}

fn pct_sorted(sorted: &[u64], num: u64, den: u64) -> u64 {
    let n = sorted.len() as u128;
    if n == 0 {
        return 0;
    }
    let rank = (n * (num as u128) + (den as u128) - 1) / (den as u128);
    let idx = if rank == 0 {
        0
    } else if rank >= n {
        (n - 1) as usize
    } else {
        (rank - 1) as usize
    };
    sorted[idx]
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
            c if (c as u32) < 0x20 => out.push(' '),
            c => out.push(c),
        }
    }
    out
}

fn bind_shard_listeners(port: u16, shards: u64) -> io::Result<(u16, Vec<TcpListener>)> {
    let mut listeners = Vec::with_capacity(shards as usize);
    let first = bind_one(loopback_addr(0, port))?;
    let actual_port = first.local_addr()?.port();
    listeners.push(first);
    for s in 1..shards {
        listeners.push(bind_one(loopback_addr(s, actual_port))?);
    }
    Ok((actual_port, listeners))
}

fn bind_one(addr: SocketAddr) -> io::Result<TcpListener> {
    let sock = TcpSocket::new_v4()?;
    sock.set_reuseaddr(true)?;
    sock.bind(addr)?;
    sock.listen(LISTEN_BACKLOG)
}

fn is_transient_accept(e: &io::Error) -> bool {
    matches!(
        e.kind(),
        io::ErrorKind::ConnectionAborted
            | io::ErrorKind::ConnectionReset
            | io::ErrorKind::Interrupted
            | io::ErrorKind::WouldBlock
    )
}

fn build_runtime(shards: u64) -> io::Result<tokio::runtime::Runtime> {
    tokio::runtime::Builder::new_multi_thread()
        .worker_threads(shards as usize)
        .enable_all()
        .build()
}

fn spawn_deadline(timeout_ms: u64, stop: Arc<Gate>) -> Option<tokio::task::JoinHandle<()>> {
    if timeout_ms == 0 {
        return None;
    }
    Some(tokio::spawn(async move {
        tokio::select! {
            biased;
            _ = stop.wait() => {}
            _ = tokio::time::sleep(Duration::from_millis(timeout_ms)) => {
                stop.set();
            }
        }
    }))
}

// ---------------- HTTP server ----------------

struct HttpServerState {
    mode: HttpMode,
    target: u64,
    delay_ms: u64,
    retry_503: bool,
    in_flight: AtomicU64,
    peak: AtomicU64,
    completed: AtomicU64,
    failed: AtomicU64,
    barrier: Gate,
    stop: Arc<Gate>,
    seen_503: Mutex<HashSet<u64>>,
    tracker: Arc<TaskTracker>,
}

enum HttpReqKind {
    Stop,
    Normal,
    Workflow(u64),
}

async fn run_http_server(
    port: u16,
    shards: u64,
    mode: HttpMode,
    target: u64,
    delay_ms: u64,
    retry_503: bool,
    timeout_ms: u64,
    ready_file: String,
) -> bool {
    let initial_released =
        matches!(mode, HttpMode::Barrier | HttpMode::Active) && target == 0;
    let stop = Arc::new(Gate::new(false));
    let state = Arc::new(HttpServerState {
        mode,
        target,
        delay_ms,
        retry_503,
        in_flight: AtomicU64::new(0),
        peak: AtomicU64::new(0),
        completed: AtomicU64::new(0),
        failed: AtomicU64::new(0),
        barrier: Gate::new(initial_released),
        stop: Arc::clone(&stop),
        seen_503: Mutex::new(HashSet::new()),
        tracker: Arc::new(TaskTracker::new()),
    });

    match bind_shard_listeners(port, shards) {
        Ok((actual_port, listeners)) => {
            if let Err(e) = emit_ready(&ready_file, actual_port, shards) {
                eprintln!("error: failed to write ready file: {e}");
                state.failed.fetch_add(1, Ordering::Relaxed);
                stop.set();
            } else {
                let deadline_handle = spawn_deadline(timeout_ms, Arc::clone(&stop));
                let mut accept_handles = Vec::with_capacity(listeners.len());
                for listener in listeners {
                    let st = Arc::clone(&state);
                    accept_handles.push(tokio::spawn(async move {
                        http_accept_loop(listener, st).await;
                    }));
                }
                for h in accept_handles {
                    let _ = h.await;
                }
                let _ = tokio::time::timeout(
                    Duration::from_millis(500),
                    state.tracker.wait_zero(),
                )
                .await;
                if let Some(dh) = deadline_handle {
                    dh.abort();
                }
            }
        }
        Err(e) => {
            eprintln!("error: failed to bind listeners: {e}");
            state.failed.fetch_add(1, Ordering::Relaxed);
        }
    }

    let peak = state.peak.load(Ordering::Acquire);
    let barrier_met = state.barrier.is_set();
    let completed = state.completed.load(Ordering::Acquire);
    let failed = state.failed.load(Ordering::Acquire);
    let rss = read_vm_hwm_kib();
    let cpu = read_cpu_ms();
    println_flush(&format!(
        "{{\"suite\":\"http\",\"role\":\"server\",\"impl\":\"{IMPL}\",\"mode\":\"{}\",\"target\":{target},\"shards\":{shards},\"peak_open\":{peak},\"barrier_met\":{barrier_met},\"completed\":{completed},\"failed\":{failed},\"rss_kib\":{rss},\"cpu_ms\":{cpu}}}",
        mode.as_str()
    ));

    let need_barrier = matches!(mode, HttpMode::Barrier | HttpMode::Active) && target > 0;
    failed == 0 && (!need_barrier || barrier_met)
}

async fn http_accept_loop(listener: TcpListener, state: Arc<HttpServerState>) {
    loop {
        tokio::select! {
            biased;
            _ = state.stop.wait() => break,
            res = listener.accept() => {
                match res {
                    Ok((stream, _)) => {
                        let _ = stream.set_nodelay(true);
                        let st = Arc::clone(&state);
                        let guard = st.tracker.enter();
                        tokio::spawn(async move {
                            let _guard = guard;
                            handle_http_conn(stream, st).await;
                        });
                    }
                    Err(e) if is_transient_accept(&e) => continue,
                    Err(_) => {
                        if !state.stop.is_set() {
                            state.failed.fetch_add(1, Ordering::Relaxed);
                            state.stop.set();
                        }
                        break;
                    }
                }
            }
        }
    }
}

async fn read_http_req_kind(stream: &TcpStream, rx: &mut Vec<u8>) -> Option<HttpReqKind> {
    let end = match read_http_head(stream, rx).await {
        Ok(HeadRead::Found(end)) => end,
        Ok(HeadRead::Eof) | Ok(HeadRead::TooLarge) | Err(_) => return None,
    };
    let head = std::str::from_utf8(&rx[..end]).unwrap_or("");
    let path = parse_get_target(head).unwrap_or("/");
    let kind = if path == "/__stop" {
        HttpReqKind::Stop
    } else if let Some(rest) = path.strip_prefix("/wf/") {
        HttpReqKind::Workflow(rest.parse::<u64>().unwrap_or(1))
    } else {
        HttpReqKind::Normal
    };
    consume_prefix(rx, end);
    Some(kind)
}

async fn handle_http_conn(mut stream: TcpStream, state: Arc<HttpServerState>) {
    let mut rx: Vec<u8> = Vec::new();
    loop {
        let req_kind = tokio::select! {
            biased;
            _ = state.stop.wait() => return,
            k = read_http_req_kind(&stream, &mut rx) => match k {
                Some(k) => k,
                None => return,
            }
        };

        if matches!(req_kind, HttpReqKind::Stop) {
            state.stop.set();
            let _ = stream.write_all(RESP_200_CLOSE).await;
            let _ = stream.flush().await;
            return;
        }

        let (inflight_guard, cur) = InFlightGuard::enter(&state.in_flight, &state.peak);

        let (resp, keep_alive) = match state.mode {
            HttpMode::Barrier => {
                if cur >= state.target {
                    state.barrier.set();
                }
                if !state.barrier.is_set() {
                    // Drop any rx buffer before awaiting the barrier.
                    drop(rx);
                    rx = Vec::new();
                    tokio::select! {
                        biased;
                        _ = state.barrier.wait() => {}
                        _ = state.stop.wait() => return,
                    }
                }
                (RESP_200_CLOSE, false)
            }
            HttpMode::Active => {
                if state.target == 0 || cur >= state.target {
                    state.barrier.set();
                }
                if !state.barrier.is_set() {
                    free_if_empty(&mut rx);
                    tokio::select! {
                        biased;
                        _ = state.barrier.wait() => {}
                        _ = state.stop.wait() => return,
                    }
                }
                (RESP_200_KA, true)
            }
            HttpMode::Reconnect => (RESP_200_CLOSE, false),
            HttpMode::Delay => {
                let mut wire = RESP_200_CLOSE;
                if state.retry_503 {
                    if let HttpReqKind::Workflow(wf_id) = req_kind {
                        if wf_id % 10 == 0 {
                            let mut seen =
                                state.seen_503.lock().unwrap_or_else(|e| e.into_inner());
                            if seen.insert(wf_id) {
                                wire = RESP_503_CLOSE;
                            }
                        }
                    }
                }
                if state.delay_ms > 0 {
                    drop(rx);
                    rx = Vec::new();
                    tokio::select! {
                        biased;
                        _ = tokio::time::sleep(Duration::from_millis(state.delay_ms)) => {}
                        _ = state.stop.wait() => return,
                    }
                }
                (wire, false)
            }
        };

        if stream.write_all(resp).await.is_err() {
            state.failed.fetch_add(1, Ordering::Relaxed);
            return;
        }
        state.completed.fetch_add(1, Ordering::Relaxed);
        drop(inflight_guard);

        if !keep_alive {
            return;
        }
        free_if_empty(&mut rx);
    }
}

// ---------------- HTTP client ----------------

struct HttpClientState {
    mode: HttpMode,
    rounds: u64,
    in_flight: AtomicU64,
    peak: AtomicU64,
    completed: AtomicU64,
    failed: AtomicU64,
    checksum: AtomicU64,
}

async fn run_http_client(
    port: u16,
    shards: u64,
    mode: HttpMode,
    target: u64,
    total_in: u64,
    rounds_in: u64,
    driver: String,
    timeout_ms: u64,
) -> bool {
    let rounds = rounds_in.max(1);
    let total = if mode == HttpMode::Reconnect && total_in > target {
        total_in
    } else {
        target
    };
    let ka = mode == HttpMode::Active;
    let state = Arc::new(HttpClientState {
        mode,
        rounds,
        in_flight: AtomicU64::new(0),
        peak: AtomicU64::new(0),
        completed: AtomicU64::new(0),
        failed: AtomicU64::new(0),
        checksum: AtomicU64::new(0),
    });

    let all_lats: Arc<Mutex<Vec<u64>>> = Arc::new(Mutex::new(Vec::new()));
    let t0 = Instant::now();
    let deadline = (timeout_ms > 0).then(|| TokioInstant::now() + Duration::from_millis(timeout_ms));

    let work = async {
        let mut shard_handles = Vec::with_capacity(shards as usize);
        for s in 0..shards {
            let sc = shard_share(target, shards, s);
            let st_total = shard_share(total, shards, s);
            if sc == 0 || st_total == 0 {
                continue;
            }
            let addr = loopback_addr(s, port);
            let last = 1 + (s % 250);
            let conn_hdr = if ka { "keep-alive" } else { "close" };
            let req: Arc<[u8]> = format!(
                "GET /b HTTP/1.1\r\nHost: 127.0.0.{last}\r\nConnection: {conn_hdr}\r\n\r\n"
            )
            .into_bytes()
            .into();
            let lat_total = if ka {
                st_total.saturating_mul(rounds)
            } else {
                st_total
            };
            let lat_stride = (lat_total / 4096).max(1);
            let next_idx = Arc::new(AtomicU64::new(0));
            let req_seq = Arc::new(AtomicU64::new(0));
            let shard_lats = Arc::new(Mutex::new(Vec::new()));
            let conn_sem = Arc::new(Semaphore::new(CONNECT_CONCURRENCY_PER_SHARD));
            let state = Arc::clone(&state);
            let all_lats = Arc::clone(&all_lats);

            shard_handles.push(tokio::spawn(async move {
                let mut workers = Vec::with_capacity(sc as usize);
                for _ in 0..sc {
                    let st = Arc::clone(&state);
                    let req = Arc::clone(&req);
                    let next_idx = Arc::clone(&next_idx);
                    let req_seq = Arc::clone(&req_seq);
                    let shard_lats = Arc::clone(&shard_lats);
                    let conn_sem = Arc::clone(&conn_sem);
                    workers.push(tokio::spawn(async move {
                        loop {
                            if let Some(dl) = deadline {
                                if TokioInstant::now() >= dl {
                                    break;
                                }
                            }
                            let idx = next_idx.fetch_add(1, Ordering::Relaxed);
                            if idx >= st_total {
                                break;
                            }
                            let gid = s + idx * shards;
                            let ok = run_http_client_conn(
                                addr,
                                &req,
                                gid,
                                &st,
                                &req_seq,
                                lat_stride,
                                &shard_lats,
                                &conn_sem,
                                deadline,
                            )
                            .await;
                            if !ok {
                                st.failed.fetch_add(1, Ordering::Relaxed);
                            }
                        }
                    }));
                }
                for w in workers {
                    let _ = w.await;
                }
                let mut local = shard_lats.lock().unwrap_or_else(|e| e.into_inner());
                if !local.is_empty() {
                    let mut all = all_lats.lock().unwrap_or_else(|e| e.into_inner());
                    all.extend_from_slice(&local);
                    local.clear();
                }
            }));
        }
        for h in shard_handles {
            let _ = h.await;
        }
    };

    if let Some(dl) = deadline {
        if tokio::time::timeout_at(dl, work).await.is_err() {
            state.failed.fetch_add(1, Ordering::Relaxed);
        }
    } else {
        work.await;
    }

    let wall_ns = t0.elapsed().as_nanos().max(1) as u64;
    let wall_ms = wall_ns / 1_000_000;
    let peak = state.peak.load(Ordering::Acquire);
    let completed = state.completed.load(Ordering::Acquire);
    let failed = state.failed.load(Ordering::Acquire);
    let checksum = state.checksum.load(Ordering::Acquire);
    let rps = ((completed as f64) * 1e9 / (wall_ns as f64)) as u64;
    let (p50, p99) = {
        let mut lats = all_lats.lock().unwrap_or_else(|e| e.into_inner());
        lats.sort_unstable();
        (pct_sorted(&lats, 50, 100), pct_sorted(&lats, 99, 100))
    };
    let rss = read_vm_hwm_kib();
    let cpu = read_cpu_ms();
    let drv = json_escape(&driver);
    println_flush(&format!(
        "{{\"suite\":\"http\",\"role\":\"client\",\"impl\":\"{IMPL}\",\"mode\":\"{}\",\"driver\":\"{drv}\",\"target\":{target},\"total\":{total},\"rounds\":{rounds},\"shards\":{shards},\"peak_open\":{peak},\"completed\":{completed},\"failed\":{failed},\"wall_ms\":{wall_ms},\"rps\":{rps},\"p50_us\":{p50},\"p99_us\":{p99},\"checksum\":{checksum},\"rss_kib\":{rss},\"cpu_ms\":{cpu}}}",
        mode.as_str()
    ));

    let expected = if mode == HttpMode::Active {
        target.saturating_mul(rounds)
    } else {
        total
    };
    failed == 0 && completed == expected
}

async fn connect_with_limit(
    addr: SocketAddr,
    sem: &Semaphore,
    deadline: Option<TokioInstant>,
) -> io::Result<TcpStream> {
    let permit = match deadline {
        Some(dl) => tokio::time::timeout_at(dl, sem.acquire())
            .await
            .map_err(|_| io::Error::new(io::ErrorKind::TimedOut, "connect timeout"))?
            .map_err(|_| io::Error::other("semaphore closed"))?,
        None => sem
            .acquire()
            .await
            .map_err(|_| io::Error::other("semaphore closed"))?,
    };
    let res = match deadline {
        Some(dl) => tokio::time::timeout_at(dl, TcpStream::connect(addr))
            .await
            .map_err(|_| io::Error::new(io::ErrorKind::TimedOut, "connect timeout"))?,
        None => TcpStream::connect(addr).await,
    };
    drop(permit);
    res
}

async fn read_http_200_ok(stream: &TcpStream, rx: &mut Vec<u8>) -> bool {
    let end = match read_http_head(stream, rx).await {
        Ok(HeadRead::Found(e)) => e,
        _ => return false,
    };
    if end < 12 || &rx[9..12] != b"200" {
        return false;
    }
    let need = end + 2;
    while rx.len() < need {
        match read_more(stream, rx, 256).await {
            Ok(0) | Err(_) => return false,
            Ok(_) => {}
        }
    }
    let ok = &rx[end..need] == b"ok";
    consume_prefix(rx, need);
    ok
}

#[allow(clippy::too_many_arguments)]
async fn run_http_client_conn(
    addr: SocketAddr,
    req: &[u8],
    gid: u64,
    state: &HttpClientState,
    req_seq: &AtomicU64,
    lat_stride: u64,
    shard_lats: &Mutex<Vec<u64>>,
    conn_sem: &Semaphore,
    deadline: Option<TokioInstant>,
) -> bool {
    let mut stream = match connect_with_limit(addr, conn_sem, deadline).await {
        Ok(s) => s,
        Err(_) => return false,
    };
    let _ = stream.set_nodelay(true);
    let (_guard, _) = InFlightGuard::enter(&state.in_flight, &state.peak);

    let mut rx: Vec<u8> = Vec::new();
    let mut rounds_left = if state.mode == HttpMode::Active {
        state.rounds
    } else {
        1
    };

    while rounds_left > 0 {
        let req_start = Instant::now();
        let write_ok = match deadline {
            Some(dl) => matches!(
                tokio::time::timeout_at(dl, stream.write_all(req)).await,
                Ok(Ok(()))
            ),
            None => stream.write_all(req).await.is_ok(),
        };
        if !write_ok {
            return false;
        }
        let read_ok = match deadline {
            Some(dl) => matches!(
                tokio::time::timeout_at(dl, read_http_200_ok(&stream, &mut rx)).await,
                Ok(true)
            ),
            None => read_http_200_ok(&stream, &mut rx).await,
        };
        if !read_ok {
            return false;
        }

        state.completed.fetch_add(1, Ordering::Relaxed);
        state
            .checksum
            .fetch_add(checksum_tag(gid, rounds_left), Ordering::Relaxed);
        let seq = req_seq.fetch_add(1, Ordering::Relaxed);
        if seq % lat_stride == 0 {
            let dt_us = req_start.elapsed().as_micros() as u64;
            let mut v = shard_lats.lock().unwrap_or_else(|e| e.into_inner());
            if v.len() < 4096 {
                v.push(dt_us);
            }
        }
        rounds_left -= 1;
        free_if_empty(&mut rx);
    }

    true
}

// ---------------- WS server ----------------

struct WsServerState {
    target: u64,
    in_flight: AtomicU64,
    peak: AtomicU64,
    closed_conns: AtomicU64,
    frames_ok: AtomicU64,
    failed: AtomicU64,
    barrier: Gate,
    stop: Arc<Gate>,
    tracker: Arc<TaskTracker>,
}

async fn run_ws_server(
    port: u16,
    shards: u64,
    target: u64,
    timeout_ms: u64,
    ready_file: String,
) -> bool {
    let stop = Arc::new(Gate::new(false));
    let state = Arc::new(WsServerState {
        target,
        in_flight: AtomicU64::new(0),
        peak: AtomicU64::new(0),
        closed_conns: AtomicU64::new(0),
        frames_ok: AtomicU64::new(0),
        failed: AtomicU64::new(0),
        barrier: Gate::new(target == 0),
        stop: Arc::clone(&stop),
        tracker: Arc::new(TaskTracker::new()),
    });

    match bind_shard_listeners(port, shards) {
        Ok((actual_port, listeners)) => {
            if let Err(e) = emit_ready(&ready_file, actual_port, shards) {
                eprintln!("error: failed to write ready file: {e}");
                state.failed.fetch_add(1, Ordering::Relaxed);
                stop.set();
            } else {
                let deadline_handle = spawn_deadline(timeout_ms, Arc::clone(&stop));
                let mut accept_handles = Vec::with_capacity(listeners.len());
                for listener in listeners {
                    let st = Arc::clone(&state);
                    accept_handles.push(tokio::spawn(async move {
                        ws_accept_loop(listener, st).await;
                    }));
                }
                for h in accept_handles {
                    let _ = h.await;
                }
                let _ = tokio::time::timeout(
                    Duration::from_millis(500),
                    state.tracker.wait_zero(),
                )
                .await;
                if let Some(dh) = deadline_handle {
                    dh.abort();
                }
            }
        }
        Err(e) => {
            eprintln!("error: failed to bind listeners: {e}");
            state.failed.fetch_add(1, Ordering::Relaxed);
        }
    }

    let peak = state.peak.load(Ordering::Acquire);
    let barrier_met = state.barrier.is_set();
    let closed_conns = state.closed_conns.load(Ordering::Acquire);
    let frames_ok = state.frames_ok.load(Ordering::Acquire);
    let failed = state.failed.load(Ordering::Acquire);
    let rss = read_vm_hwm_kib();
    let cpu = read_cpu_ms();
    println_flush(&format!(
        "{{\"suite\":\"ws\",\"role\":\"server\",\"impl\":\"{IMPL}\",\"target\":{target},\"shards\":{shards},\"peak_open\":{peak},\"barrier_met\":{barrier_met},\"closed_conns\":{closed_conns},\"frames_ok\":{frames_ok},\"failed\":{failed},\"rss_kib\":{rss},\"cpu_ms\":{cpu}}}"
    ));

    failed == 0 && (target == 0 || barrier_met)
}

async fn ws_accept_loop(listener: TcpListener, state: Arc<WsServerState>) {
    loop {
        tokio::select! {
            biased;
            _ = state.stop.wait() => break,
            res = listener.accept() => {
                match res {
                    Ok((stream, _)) => {
                        let _ = stream.set_nodelay(true);
                        let st = Arc::clone(&state);
                        let guard = st.tracker.enter();
                        tokio::spawn(async move {
                            let _guard = guard;
                            handle_ws_conn(stream, st).await;
                        });
                    }
                    Err(e) if is_transient_accept(&e) => continue,
                    Err(_) => {
                        if !state.stop.is_set() {
                            state.failed.fetch_add(1, Ordering::Relaxed);
                            state.stop.set();
                        }
                        break;
                    }
                }
            }
        }
    }
}

enum WsHandshake {
    Stop,
    Upgrade(String),
    Closed,
    Invalid,
}

async fn read_ws_handshake(stream: &TcpStream, rx: &mut Vec<u8>) -> WsHandshake {
    let end = match read_http_head(stream, rx).await {
        Ok(HeadRead::Found(e)) => e,
        Ok(HeadRead::Eof) => return WsHandshake::Closed,
        _ => return WsHandshake::Invalid,
    };
    let head = match std::str::from_utf8(&rx[..end]) {
        Ok(s) => s,
        Err(_) => return WsHandshake::Invalid,
    };
    let path = parse_get_target(head).unwrap_or("/");
    if path == "/__stop" {
        consume_prefix(rx, end);
        return WsHandshake::Stop;
    }
    let Some(key) = parse_header_ci(head, "sec-websocket-key") else {
        return WsHandshake::Invalid;
    };
    let accept = ws_accept_key(key);
    consume_prefix(rx, end);
    WsHandshake::Upgrade(accept)
}

async fn handle_ws_conn(mut stream: TcpStream, state: Arc<WsServerState>) {
    let mut rx: Vec<u8> = Vec::new();
    let accept = tokio::select! {
        biased;
        _ = state.stop.wait() => return,
        h = read_ws_handshake(&stream, &mut rx) => match h {
            WsHandshake::Stop => {
                state.stop.set();
                let _ = stream.write_all(RESP_200_CLOSE).await;
                let _ = stream.flush().await;
                return;
            }
            WsHandshake::Upgrade(acc) => acc,
            WsHandshake::Closed => return,
            WsHandshake::Invalid => {
                state.failed.fetch_add(1, Ordering::Relaxed);
                return;
            }
        }
    };

    let reply = format!(
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {accept}\r\n\r\n"
    );
    drop(accept);

    let (_guard, cur) = InFlightGuard::enter(&state.in_flight, &state.peak);
    if state.target == 0 || cur >= state.target {
        state.barrier.set();
    }

    let write_res = stream.write_all(reply.as_bytes()).await;
    drop(reply);
    if write_res.is_err() {
        state.failed.fetch_add(1, Ordering::Relaxed);
        return;
    }

    loop {
        loop {
            match ws_decode_frame(&rx, true) {
                WsDecode::Incomplete => break,
                WsDecode::Invalid => {
                    state.failed.fetch_add(1, Ordering::Relaxed);
                    return;
                }
                WsDecode::Frame {
                    opcode,
                    payload,
                    consumed,
                } => {
                    consume_prefix(&mut rx, consumed);
                    match opcode {
                        8 => {
                            let _ = stream.write_all(WS_EMPTY_CLOSE).await;
                            let _ = stream.flush().await;
                            state.closed_conns.fetch_add(1, Ordering::Relaxed);
                            return;
                        }
                        9 => {
                            let frame = ws_encode_frame(10, &payload, None);
                            drop(payload);
                            if stream.write_all(&frame).await.is_err() {
                                state.failed.fetch_add(1, Ordering::Relaxed);
                                return;
                            }
                            state.frames_ok.fetch_add(1, Ordering::Relaxed);
                        }
                        1 | 2 => {
                            let frame = ws_encode_frame(opcode, &payload, None);
                            drop(payload);
                            if stream.write_all(&frame).await.is_err() {
                                state.failed.fetch_add(1, Ordering::Relaxed);
                                return;
                            }
                            state.frames_ok.fetch_add(1, Ordering::Relaxed);
                        }
                        _ => {}
                    }
                }
            }
        }
        free_if_empty(&mut rx);

        tokio::select! {
            biased;
            _ = state.stop.wait() => return,
            res = read_more(&stream, &mut rx, 256) => match res {
                Ok(0) => {
                    state.closed_conns.fetch_add(1, Ordering::Relaxed);
                    return;
                }
                Ok(_) => {}
                Err(_) => {
                    state.failed.fetch_add(1, Ordering::Relaxed);
                    return;
                }
            }
        }
    }
}

// ---------------- WS client ----------------

struct WsClientState {
    target: u64,
    rounds: u64,
    in_flight: AtomicU64,
    peak: AtomicU64,
    completed: AtomicU64,
    frames_ok: AtomicU64,
    failed: AtomicU64,
    checksum: AtomicU64,
    barrier: Gate,
}

async fn run_ws_client(
    port: u16,
    shards: u64,
    target: u64,
    rounds: u64,
    timeout_ms: u64,
) -> bool {
    let state = Arc::new(WsClientState {
        target,
        rounds,
        in_flight: AtomicU64::new(0),
        peak: AtomicU64::new(0),
        completed: AtomicU64::new(0),
        frames_ok: AtomicU64::new(0),
        failed: AtomicU64::new(0),
        checksum: AtomicU64::new(0),
        barrier: Gate::new(target == 0),
    });

    let all_lats: Arc<Mutex<Vec<u64>>> = Arc::new(Mutex::new(Vec::new()));
    let t0 = Instant::now();
    let deadline = (timeout_ms > 0).then(|| TokioInstant::now() + Duration::from_millis(timeout_ms));

    let work = async {
        let mut shard_handles = Vec::with_capacity(shards as usize);
        for s in 0..shards {
            let sc = shard_share(target, shards, s);
            if sc == 0 {
                continue;
            }
            let addr = loopback_addr(s, port);
            let last = 1 + (s % 250);
            let lat_stride = (sc.saturating_mul(rounds.max(1)) / 4096).max(1);
            let frame_seq = Arc::new(AtomicU64::new(0));
            let shard_lats = Arc::new(Mutex::new(Vec::new()));
            let conn_sem = Arc::new(Semaphore::new(CONNECT_CONCURRENCY_PER_SHARD));
            let state = Arc::clone(&state);
            let all_lats = Arc::clone(&all_lats);

            shard_handles.push(tokio::spawn(async move {
                let mut workers = Vec::with_capacity(sc as usize);
                for i in 0..sc {
                    let gid = s + i * shards;
                    let st = Arc::clone(&state);
                    let frame_seq = Arc::clone(&frame_seq);
                    let shard_lats = Arc::clone(&shard_lats);
                    let conn_sem = Arc::clone(&conn_sem);
                    workers.push(tokio::spawn(async move {
                        let ok = run_ws_client_conn(
                            addr,
                            last,
                            gid,
                            &st,
                            &frame_seq,
                            lat_stride,
                            &shard_lats,
                            &conn_sem,
                            deadline,
                        )
                        .await;
                        if !ok {
                            st.failed.fetch_add(1, Ordering::Relaxed);
                        }
                    }));
                }
                for w in workers {
                    let _ = w.await;
                }
                let mut local = shard_lats.lock().unwrap_or_else(|e| e.into_inner());
                if !local.is_empty() {
                    let mut all = all_lats.lock().unwrap_or_else(|e| e.into_inner());
                    all.extend_from_slice(&local);
                    local.clear();
                }
            }));
        }
        for h in shard_handles {
            let _ = h.await;
        }
    };

    if let Some(dl) = deadline {
        if tokio::time::timeout_at(dl, work).await.is_err() {
            state.failed.fetch_add(1, Ordering::Relaxed);
        }
    } else {
        work.await;
    }

    let wall_ns = t0.elapsed().as_nanos().max(1) as u64;
    let wall_ms = wall_ns / 1_000_000;
    let peak = state.peak.load(Ordering::Acquire);
    let completed = state.completed.load(Ordering::Acquire);
    let frames_ok = state.frames_ok.load(Ordering::Acquire);
    let failed = state.failed.load(Ordering::Acquire);
    let checksum = state.checksum.load(Ordering::Acquire);
    let (p50, p99) = {
        let mut lats = all_lats.lock().unwrap_or_else(|e| e.into_inner());
        lats.sort_unstable();
        (pct_sorted(&lats, 50, 100), pct_sorted(&lats, 99, 100))
    };
    let rss = read_vm_hwm_kib();
    let cpu = read_cpu_ms();
    println_flush(&format!(
        "{{\"suite\":\"ws\",\"role\":\"client\",\"impl\":\"{IMPL}\",\"target\":{target},\"rounds\":{rounds},\"shards\":{shards},\"peak_open\":{peak},\"completed\":{completed},\"frames_ok\":{frames_ok},\"failed\":{failed},\"wall_ms\":{wall_ms},\"p50_us\":{p50},\"p99_us\":{p99},\"checksum\":{checksum},\"rss_kib\":{rss},\"cpu_ms\":{cpu}}}"
    ));

    failed == 0 && completed == target && frames_ok == target.saturating_mul(rounds)
}

async fn ws_client_upgrade(
    stream: &mut TcpStream,
    host_last: u64,
    gid: u64,
    rx: &mut Vec<u8>,
) -> bool {
    let nonce = ws_nonce_for(gid);
    let key = base64_encode(&nonce);
    let expected_accept = ws_accept_key(&key);
    let req = format!(
        "GET /ws HTTP/1.1\r\nHost: 127.0.0.{host_last}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
    );
    drop(key);
    if stream.write_all(req.as_bytes()).await.is_err() {
        return false;
    }
    drop(req);

    let end = match read_http_head(stream, rx).await {
        Ok(HeadRead::Found(e)) => e,
        _ => return false,
    };
    let ok = match std::str::from_utf8(&rx[..end]) {
        Ok(head) => {
            let status_ok = head
                .split("\r\n")
                .next()
                .map(|line| line.starts_with("HTTP/1.1 101"))
                .unwrap_or(false);
            let accept_ok = parse_header_ci(head, "sec-websocket-accept")
                .map(|v| v == expected_accept)
                .unwrap_or(false);
            status_ok && accept_ok
        }
        Err(_) => false,
    };
    consume_prefix(rx, end);
    ok
}

async fn ws_client_recv_echo(stream: &mut TcpStream, rx: &mut Vec<u8>, expected: &[u8]) -> bool {
    loop {
        match ws_decode_frame(rx, false) {
            WsDecode::Incomplete => match read_more(stream, rx, 256).await {
                Ok(0) | Err(_) => return false,
                Ok(_) => {}
            },
            WsDecode::Invalid => return false,
            WsDecode::Frame {
                opcode,
                payload,
                consumed,
            } => {
                consume_prefix(rx, consumed);
                match opcode {
                    1 => return payload == expected,
                    9 => {
                        let pong = ws_encode_frame(10, &payload, Some([1, 2, 3, 4]));
                        drop(payload);
                        if stream.write_all(&pong).await.is_err() {
                            return false;
                        }
                    }
                    10 => {}
                    _ => return false,
                }
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
async fn run_ws_client_conn(
    addr: SocketAddr,
    host_last: u64,
    gid: u64,
    state: &WsClientState,
    frame_seq: &AtomicU64,
    lat_stride: u64,
    shard_lats: &Mutex<Vec<u64>>,
    conn_sem: &Semaphore,
    deadline: Option<TokioInstant>,
) -> bool {
    let mut stream = match connect_with_limit(addr, conn_sem, deadline).await {
        Ok(s) => s,
        Err(_) => return false,
    };
    let _ = stream.set_nodelay(true);

    let mut rx: Vec<u8> = Vec::new();
    let upgraded = match deadline {
        Some(dl) => matches!(
            tokio::time::timeout_at(dl, ws_client_upgrade(&mut stream, host_last, gid, &mut rx))
                .await,
            Ok(true)
        ),
        None => ws_client_upgrade(&mut stream, host_last, gid, &mut rx).await,
    };
    if !upgraded {
        return false;
    }

    let (_guard, cur) = InFlightGuard::enter(&state.in_flight, &state.peak);
    if cur >= state.target {
        state.barrier.set();
    }
    if !state.barrier.is_set() {
        free_if_empty(&mut rx);
        match deadline {
            Some(dl) => {
                if tokio::time::timeout_at(dl, state.barrier.wait())
                    .await
                    .is_err()
                {
                    return false;
                }
            }
            None => state.barrier.wait().await,
        }
    }

    if state.rounds == 0 {
        let close = ws_encode_frame(8, &[0x03, 0xe8], Some(ws_mask_for(gid, 0)));
        let sent = send_and_flush(&mut stream, &close, deadline).await;
        drop(close);
        if !sent {
            return false;
        }
        state.completed.fetch_add(1, Ordering::Relaxed);
        state
            .checksum
            .fetch_add(checksum_tag(gid, 0), Ordering::Relaxed);
        return true;
    }

    for r in 1..=state.rounds {
        let msg_start = Instant::now();
        let msg = format!("p-{gid}-{r}");
        let frame = ws_encode_frame(1, msg.as_bytes(), Some(ws_mask_for(gid, r)));
        let write_ok = match deadline {
            Some(dl) => matches!(
                tokio::time::timeout_at(dl, stream.write_all(&frame)).await,
                Ok(Ok(()))
            ),
            None => stream.write_all(&frame).await.is_ok(),
        };
        drop(frame);
        if !write_ok {
            return false;
        }

        let echo_ok = match deadline {
            Some(dl) => matches!(
                tokio::time::timeout_at(dl, ws_client_recv_echo(&mut stream, &mut rx, msg.as_bytes()))
                    .await,
                Ok(true)
            ),
            None => ws_client_recv_echo(&mut stream, &mut rx, msg.as_bytes()).await,
        };
        drop(msg);
        if !echo_ok {
            return false;
        }

        state.frames_ok.fetch_add(1, Ordering::Relaxed);
        state
            .checksum
            .fetch_add(checksum_tag(gid, r), Ordering::Relaxed);
        let seq = frame_seq.fetch_add(1, Ordering::Relaxed) + 1;
        if seq % lat_stride == 0 {
            let dt_us = msg_start.elapsed().as_micros() as u64;
            let mut v = shard_lats.lock().unwrap_or_else(|e| e.into_inner());
            if v.len() < 4096 {
                v.push(dt_us);
            }
        }
        free_if_empty(&mut rx);
    }

    let close = ws_encode_frame(8, &[0x03, 0xe8], Some(ws_mask_for(gid, state.rounds + 1)));
    let sent = send_and_flush(&mut stream, &close, deadline).await;
    drop(close);
    if !sent {
        return false;
    }
    state.completed.fetch_add(1, Ordering::Relaxed);
    true
}

async fn send_and_flush(stream: &mut TcpStream, data: &[u8], deadline: Option<TokioInstant>) -> bool {
    let fut = async {
        stream.write_all(data).await?;
        stream.flush().await
    };
    match deadline {
        Some(dl) => matches!(tokio::time::timeout_at(dl, fut).await, Ok(Ok(()))),
        None => fut.await.is_ok(),
    }
}

// ---------------- Stop & CLI ----------------

fn run_stop(port: u16) -> ExitCode {
    if let Ok(mut stream) = std::net::TcpStream::connect(loopback_addr(0, port)) {
        let _ = stream.set_nodelay(true);
        let _ = stream.write_all(
            b"GET /__stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
        );
        let _ = stream.flush();
    }
    ExitCode::SUCCESS
}

fn arg_str(args: &[String], name: &str) -> Option<String> {
    let prefix = format!("--{name}=");
    let flag = format!("--{name}");
    let mut i = 0;
    while i < args.len() {
        if let Some(v) = args[i].strip_prefix(&prefix) {
            return Some(v.to_string());
        }
        if args[i] == flag {
            if let Some(v) = args.get(i + 1) {
                return Some(v.clone());
            }
        }
        i += 1;
    }
    None
}

fn arg_u64(args: &[String], name: &str, default: u64) -> u64 {
    arg_str(args, name)
        .filter(|s| !s.is_empty())
        .and_then(|s| s.parse::<u64>().ok())
        .unwrap_or(default)
}

fn main() -> ExitCode {
    let all: Vec<String> = env::args().collect();
    let sub = all.get(1).map(String::as_str).unwrap_or("help");
    let rest = if all.len() > 2 { &all[2..] } else { &[] };

    match sub {
        "http-server" => {
            let port = arg_u64(rest, "port", 0) as u16;
            let shards = arg_u64(rest, "shards", 1).clamp(1, 63);
            let mode_s = arg_str(rest, "mode").unwrap_or_else(|| "barrier".to_string());
            let Some(mode) = HttpMode::parse(&mode_s) else {
                eprintln!("error: unknown --mode '{mode_s}' (expected barrier, active, reconnect, delay)");
                return ExitCode::from(2);
            };
            let target = arg_u64(rest, "target", 1000);
            let delay_ms = arg_u64(rest, "delay-ms", 0);
            let retry_503 = arg_u64(rest, "retry-503", 0) != 0;
            let timeout_ms = arg_u64(rest, "timeout-ms", 60_000);
            let ready_file = arg_str(rest, "ready-file").unwrap_or_default();

            let Ok(rt) = build_runtime(shards) else {
                eprintln!("error: failed to build tokio runtime");
                return ExitCode::from(1);
            };
            let ok = rt.block_on(run_http_server(
                port, shards, mode, target, delay_ms, retry_503, timeout_ms, ready_file,
            ));
            rt.shutdown_timeout(Duration::from_millis(200));
            if ok {
                ExitCode::SUCCESS
            } else {
                ExitCode::from(1)
            }
        }
        "http-client" => {
            let port = arg_u64(rest, "port", 18080) as u16;
            let shards = arg_u64(rest, "shards", 1).clamp(1, 63);
            let mode_s = arg_str(rest, "mode").unwrap_or_else(|| "barrier".to_string());
            let Some(mode) = HttpMode::parse(&mode_s) else {
                eprintln!("error: unknown --mode '{mode_s}' (expected barrier, active, reconnect, delay)");
                return ExitCode::from(2);
            };
            let target = arg_u64(rest, "target", 1000);
            let total = arg_u64(rest, "total", target);
            let rounds = arg_u64(rest, "rounds", 1).max(1);
            let driver = arg_str(rest, "driver").unwrap_or_else(|| "tokio".to_string());
            let timeout_ms = arg_u64(rest, "timeout-ms", 60_000);

            let Ok(rt) = build_runtime(shards) else {
                eprintln!("error: failed to build tokio runtime");
                return ExitCode::from(1);
            };
            let ok = rt.block_on(run_http_client(
                port, shards, mode, target, total, rounds, driver, timeout_ms,
            ));
            rt.shutdown_timeout(Duration::from_millis(200));
            if ok {
                ExitCode::SUCCESS
            } else {
                ExitCode::from(1)
            }
        }
        "stop" => {
            let port = arg_u64(rest, "port", 18080) as u16;
            run_stop(port)
        }
        "ws-server" => {
            let port = arg_u64(rest, "port", 0) as u16;
            let shards = arg_u64(rest, "shards", 1).clamp(1, 63);
            let target = arg_u64(rest, "target", 1000);
            let timeout_ms = arg_u64(rest, "timeout-ms", 60_000);
            let ready_file = arg_str(rest, "ready-file").unwrap_or_default();

            let Ok(rt) = build_runtime(shards) else {
                eprintln!("error: failed to build tokio runtime");
                return ExitCode::from(1);
            };
            let ok = rt.block_on(run_ws_server(port, shards, target, timeout_ms, ready_file));
            rt.shutdown_timeout(Duration::from_millis(200));
            if ok {
                ExitCode::SUCCESS
            } else {
                ExitCode::from(1)
            }
        }
        "ws-client" => {
            let port = arg_u64(rest, "port", 18080) as u16;
            let shards = arg_u64(rest, "shards", 1).clamp(1, 63);
            let target = arg_u64(rest, "target", 1000);
            let rounds = arg_u64(rest, "rounds", 1);
            let timeout_ms = arg_u64(rest, "timeout-ms", 60_000);

            let Ok(rt) = build_runtime(shards) else {
                eprintln!("error: failed to build tokio runtime");
                return ExitCode::from(1);
            };
            let ok = rt.block_on(run_ws_client(port, shards, target, rounds, timeout_ms));
            rt.shutdown_timeout(Duration::from_millis(200));
            if ok {
                ExitCode::SUCCESS
            } else {
                ExitCode::from(1)
            }
        }
        _ => {
            eprintln!("usage: rust-tokio-c10k <http-server|http-client|ws-server|ws-client|stop> [--flags]");
            ExitCode::from(2)
        }
    }
}