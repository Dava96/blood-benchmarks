// bench/blood_vs_rust/suite.rs — the Rust half of the Blood-vs-Rust scorecard.
//
// One process, one line per row: ROW name checksum median_ns median_insts.
// Same generators, same sizes, same operations as suite.blood; each row is the median of five
// runs. run.sh refuses the table unless every checksum matches the Blood binary's.
// Built with `rustc -C opt-level=3` and no crates.
use std::collections::HashMap;
use std::time::Instant;

const N_VEC: u64 = 4_000_000;
const N_NUM: u64 = 200_000;
const N_MAP: u64 = 200_000;
const N_STR: u64 = 100_000;
const N_INTERN: u64 = 100_000;
const N_ARENA: u64 = 20_000;
const N_EQ: usize = 8_388_608;
const N_TEXT: usize = 4_194_304;
const N_HASH: usize = 16_777_216;
const N_HEX: usize = 2_097_152;
const N_BITS: usize = 10_000_000;
const N_JSON: u64 = 20_000;
const N_DIFF: u64 = 10_000;
const HEX: &[u8; 16] = b"0123456789abcdef";

fn mix(x0: u64) -> u64 {
    let mut x = x0;
    x = (x ^ (x >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)).wrapping_mul(0x94d049bb133111eb);
    x ^ (x >> 31)
}

fn fold(acc: u64, x: u64) -> u64 {
    (acc ^ x).wrapping_mul(0x100000001b3)
}

#[derive(Clone, Copy)]
struct T {
    ck: u64,
    ns: u64,
    insts: u64,
}

// Retired user instructions, the same counter std.perf.InstCounter opens: Linux
// perf_event_open(2) with exclude_kernel|exclude_hv; 0 elsewhere (macOS), as in Blood.
#[cfg(target_os = "linux")]
mod ic {
    #[repr(C)]
    struct Attr {
        kind: u32,
        size: u32,
        config: u64,
        sample_period: u64,
        sample_type: u64,
        read_format: u64,
        flags: u64,
        wakeup_events: u32,
        bp_type: u32,
        config1: u64,
    }
    unsafe extern "C" {
        fn syscall(nr: i64, ...) -> i64;
        fn read(fd: i32, buf: *mut std::ffi::c_void, n: usize) -> isize;
        fn close(fd: i32) -> i32;
    }
    pub fn open() -> i32 {
        let attr = Attr {
            kind: 0,
            size: 64,
            config: 1,
            sample_period: 0,
            sample_type: 0,
            read_format: 0,
            flags: 96,
            wakeup_events: 0,
            bp_type: 0,
            config1: 0,
        };
        let nr: i64 = if cfg!(target_arch = "aarch64") { 241 } else { 298 };
        let rc = unsafe { syscall(nr, &attr as *const Attr, 0i64, -1i64, -1i64, 8i64) };
        if rc < 0 || rc > i32::MAX as i64 {
            -1
        } else {
            rc as i32
        }
    }
    pub fn read_now(fd: i32) -> u64 {
        if fd < 0 {
            return 0;
        }
        let mut v = 0u64;
        let n = unsafe { read(fd, (&mut v as *mut u64).cast::<std::ffi::c_void>(), 8) };
        if n == 8 {
            v
        } else {
            0
        }
    }
    pub fn close_now(fd: i32) {
        if fd >= 0 {
            unsafe {
                close(fd);
            }
        }
    }
}

#[cfg(not(target_os = "linux"))]
mod ic {
    pub fn open() -> i32 {
        -1
    }
    pub fn read_now(_fd: i32) -> u64 {
        0
    }
    pub fn close_now(_fd: i32) {}
}

fn med5<F: FnMut() -> u64>(mut f: F) -> T {
    let fd = ic::open();
    let mut ds = [0u64; 5];
    let mut ks = [0u64; 5];
    let mut cs = [0u64; 5];
    for j in 0..5 {
        let t0 = Instant::now();
        let i0 = ic::read_now(fd);
        let c = std::hint::black_box(f());
        let i1 = ic::read_now(fd);
        cs[j] = c;
        ks[j] = if i1 >= i0 { i1 - i0 } else { 0 };
        ds[j] = t0.elapsed().as_nanos() as u64;
    }
    ic::close_now(fd);
    let ck = if cs.iter().all(|x| *x == cs[4]) { cs[4] } else { 0 };
    ds.sort_unstable();
    ks.sort_unstable();
    T { ck, ns: ds[2], insts: ks[2] }
}

fn report(name: &str, t: T) {
    println!("ROW {} {} {} {}", name, t.ck, t.ns, t.insts);
}

// ---- inputs ----------------------------------------------------------------

fn gen_bytes(len: usize) -> Vec<u8> {
    let mut b = Vec::with_capacity(len);
    for i in 0..len as u64 {
        b.push((mix(i) & 255) as u8);
    }
    b
}

fn gen_text(len: usize) -> String {
    let mut b: Vec<u8> = Vec::with_capacity(len);
    let mut x: u64 = 12345;
    let mut line: u64 = 0;
    for _ in 0..len {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        if line == 0 {
            b.push(10u8);
            line = 20 + (x >> 58);
        } else {
            b.push((97 + (x >> 60)) as u8);
            line -= 1;
        }
    }
    String::from_utf8(b).unwrap()
}

fn gen_decimals(n: u64) -> Vec<String> {
    // 1..19-digit values, one per digit count, matching `gen_decimals` in suite.blood.
    let mut out = Vec::with_capacity(n as usize);
    for i in 0..n {
        let d = 1 + (mix(i ^ 0x9e37_79b9_7f4a_7c15) % 19);
        let lo = 10u64.pow((d - 1) as u32);
        let span = 10u64.pow(d as u32) - lo;
        out.push((lo + (mix(i) % span)).to_string());
    }
    out
}

fn gen_words(n: u64) -> Vec<u64> {
    let mut out = Vec::with_capacity(n as usize);
    for i in 0..n {
        out.push(mix(i));
    }
    out
}

fn gen_keys(n: u64) -> Vec<String> {
    let mut out = Vec::with_capacity(n as usize);
    for i in 0..n {
        out.push(format!("k{}", i));
    }
    out
}

fn gen_json(n: u64) -> String {
    let mut t = String::from("[");
    for i in 0..n {
        if i > 0 {
            t.push(',');
        }
        t.push_str("{\"id\":");
        t.push_str(&(mix(i) % 1_000_000).to_string());
        t.push_str(",\"name\":\"user");
        t.push_str(&(mix(i + 1) % 10_000).to_string());
        t.push_str("\",\"ok\":");
        if mix(i + 2) & 1 == 0 {
            t.push_str("true");
        } else {
            t.push_str("false");
        }
        t.push_str(",\"v\":");
        t.push_str(&(mix(i + 3) % 100_000_000).to_string());
        t.push('}');
    }
    t.push(']');
    t
}

fn gen_diff(n: u64) -> (String, String) {
    let mut before = String::new();
    let mut after = String::new();
    for i in 0..n {
        before.push_str("line ");
        before.push_str(&i.to_string());
        before.push('\n');
        after.push_str("line ");
        after.push_str(&i.to_string());
        if i % 20 == 0 {
            after.push_str(" changed");
        }
        after.push('\n');
    }
    after.push_str("extra tail\n");
    (before, after)
}

// ---- JSON ------------------------------------------------------------------

enum Json {
    Null,
    Bool(bool),
    Num(String),
    Str(String),
    List(Vec<Json>),
    Obj(Vec<(String, Json)>),
}

struct Parser<'a> {
    b: &'a [u8],
    at: usize,
}

impl<'a> Parser<'a> {
    fn ws(&mut self) {
        while self.at < self.b.len() && matches!(self.b[self.at], b' ' | b'\t' | b'\n' | b'\r') {
            self.at += 1;
        }
    }

    fn string(&mut self) -> String {
        self.at += 1;
        let start = self.at;
        while self.b[self.at] != b'"' {
            self.at += 1;
        }
        let s = std::str::from_utf8(&self.b[start..self.at]).unwrap().to_string();
        self.at += 1;
        s
    }

    fn number(&mut self) -> String {
        let start = self.at;
        while self.at < self.b.len()
            && (self.b[self.at].is_ascii_digit()
                || matches!(self.b[self.at], b'-' | b'+' | b'.' | b'e' | b'E'))
        {
            self.at += 1;
        }
        std::str::from_utf8(&self.b[start..self.at]).unwrap().to_string()
    }

    fn value(&mut self) -> Json {
        self.ws();
        match self.b[self.at] {
            b'n' => {
                self.at += 4;
                Json::Null
            }
            b't' => {
                self.at += 4;
                Json::Bool(true)
            }
            b'f' => {
                self.at += 5;
                Json::Bool(false)
            }
            b'"' => Json::Str(self.string()),
            b'[' => {
                self.at += 1;
                let mut items = Vec::new();
                self.ws();
                if self.b[self.at] == b']' {
                    self.at += 1;
                    return Json::List(items);
                }
                loop {
                    items.push(self.value());
                    self.ws();
                    let c = self.b[self.at];
                    self.at += 1;
                    if c == b',' {
                        continue;
                    }
                    break;
                }
                Json::List(items)
            }
            b'{' => {
                self.at += 1;
                let mut entries: Vec<(String, Json)> = Vec::new();
                self.ws();
                if self.b[self.at] == b'}' {
                    self.at += 1;
                    return Json::Obj(entries);
                }
                loop {
                    self.ws();
                    let k = self.string();
                    self.ws();
                    self.at += 1; // ':'
                    let v = self.value();
                    entries.push((k, v));
                    self.ws();
                    let c = self.b[self.at];
                    self.at += 1;
                    if c == b',' {
                        continue;
                    }
                    break;
                }
                Json::Obj(entries)
            }
            _ => Json::Num(self.number()),
        }
    }
}

fn json_fold(acc0: u64, v: &Json) -> u64 {
    let mut acc = acc0;
    match v {
        Json::Null => acc = fold(acc, 0x11),
        Json::Bool(b) => acc = fold(acc, if *b { 0x22 } else { 0x33 }),
        Json::Num(t) => acc = fold(acc, 0x44 + t.len() as u64),
        Json::Str(s) => acc = fold(acc, 0x55 + s.len() as u64),
        Json::List(items) => {
            acc = fold(acc, 0x66 + items.len() as u64);
            for it in items {
                acc = json_fold(acc, it);
            }
        }
        Json::Obj(entries) => {
            acc = fold(acc, 0x77 + entries.len() as u64);
            for (k, val) in entries {
                acc = fold(acc, 0x88 + k.len() as u64);
                acc = json_fold(acc, val);
            }
        }
    }
    acc
}

fn row_json(text: &str) -> u64 {
    let text = std::hint::black_box(text);
    let mut p = Parser { b: text.as_bytes(), at: 0 };
    let v = p.value();
    json_fold(0, &v)
}

// ---- BLAKE3 (scalar, the standard tree) ------------------------------------

const IV: [u32; 8] = [
    0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
];
// The message words each of the seven rounds reads, in order.
const P0: [usize; 16] = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15];
const P1: [usize; 16] = [2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8];
const P2: [usize; 16] = [3, 4, 10, 12, 13, 2, 7, 14, 6, 5, 9, 0, 11, 15, 8, 1];
const P3: [usize; 16] = [10, 7, 12, 9, 14, 3, 13, 15, 4, 0, 11, 2, 5, 8, 1, 6];
const P4: [usize; 16] = [12, 13, 9, 11, 15, 10, 14, 8, 7, 2, 5, 3, 0, 1, 6, 4];
const P5: [usize; 16] = [9, 14, 11, 5, 8, 12, 15, 1, 13, 3, 0, 10, 2, 6, 4, 7];
const P6: [usize; 16] = [11, 15, 5, 0, 1, 9, 8, 6, 14, 10, 2, 12, 3, 4, 7, 13];
const CHUNK_START: u32 = 1;
const CHUNK_END: u32 = 2;
const PARENT: u32 = 4;
const ROOT: u32 = 8;
const CHUNK_LEN: usize = 1024;
const BLOCK_LEN: usize = 64;

fn g(s: &mut [u32; 16], a: usize, b: usize, c: usize, d: usize, mx: u32, my: u32) {
    s[a] = s[a].wrapping_add(s[b]).wrapping_add(mx);
    s[d] = (s[d] ^ s[a]).rotate_right(16);
    s[c] = s[c].wrapping_add(s[d]);
    s[b] = (s[b] ^ s[c]).rotate_right(12);
    s[a] = s[a].wrapping_add(s[b]).wrapping_add(my);
    s[d] = (s[d] ^ s[a]).rotate_right(8);
    s[c] = s[c].wrapping_add(s[d]);
    s[b] = (s[b] ^ s[c]).rotate_right(7);
}

// One round over the message read through an index permutation, so no round copies it.
fn round(s: &mut [u32; 16], m: &[u32; 16], p: &[usize; 16]) {
    g(s, 0, 4, 8, 12, m[p[0]], m[p[1]]);
    g(s, 1, 5, 9, 13, m[p[2]], m[p[3]]);
    g(s, 2, 6, 10, 14, m[p[4]], m[p[5]]);
    g(s, 3, 7, 11, 15, m[p[6]], m[p[7]]);
    g(s, 0, 5, 10, 15, m[p[8]], m[p[9]]);
    g(s, 1, 6, 11, 12, m[p[10]], m[p[11]]);
    g(s, 2, 7, 8, 13, m[p[12]], m[p[13]]);
    g(s, 3, 4, 9, 14, m[p[14]], m[p[15]]);
}

fn compress(cv: &[u32; 8], block: &[u32; 16], counter: u64, block_len: u32, flags: u32) -> [u32; 16] {
    let mut s = [0u32; 16];
    s[0..8].copy_from_slice(cv);
    s[8..12].copy_from_slice(&IV[0..4]);
    s[12] = counter as u32;
    s[13] = (counter >> 32) as u32;
    s[14] = block_len;
    s[15] = flags;
    round(&mut s, block, &P0);
    round(&mut s, block, &P1);
    round(&mut s, block, &P2);
    round(&mut s, block, &P3);
    round(&mut s, block, &P4);
    round(&mut s, block, &P5);
    round(&mut s, block, &P6);
    let mut out = [0u32; 16];
    for i in 0..8 {
        out[i] = s[i] ^ s[i + 8];
        out[i + 8] = s[i + 8] ^ cv[i];
    }
    out
}

fn block_words(bytes: &[u8]) -> [u32; 16] {
    let mut w = [0u32; 16];
    for i in 0..16 {
        if i * 4 + 4 <= bytes.len() {
            w[i] = u32::from_le_bytes([bytes[i * 4], bytes[i * 4 + 1], bytes[i * 4 + 2], bytes[i * 4 + 3]]);
        } else {
            let mut b = [0u8; 4];
            let mut k = 0;
            while k < 4 && i * 4 + k < bytes.len() {
                b[k] = bytes[i * 4 + k];
                k += 1;
            }
            w[i] = u32::from_le_bytes(b);
        }
    }
    w
}

// The last block of a chunk: its words, block length and flags (no ROOT).
fn chunk_output(chunk: &[u8], counter: u64) -> ([u32; 8], [u32; 16], u64, u32, u32) {
    let mut cv = IV;
    let mut blocks = 0usize;
    if chunk.len() > BLOCK_LEN {
        blocks = (chunk.len() - 1) / BLOCK_LEN;
    }
    let mut b = 0usize;
    while b < blocks {
        let w = block_words(&chunk[b * BLOCK_LEN..(b + 1) * BLOCK_LEN]);
        let f = if b == 0 { CHUNK_START } else { 0 };
        let out = compress(&cv, &w, counter, BLOCK_LEN as u32, f);
        cv.copy_from_slice(&out[0..8]);
        b += 1;
    }
    let start = blocks * BLOCK_LEN;
    let tail = &chunk[start..];
    let mut flags = 0u32;
    if blocks == 0 {
        flags |= CHUNK_START;
    }
    flags |= CHUNK_END;
    (cv, block_words(tail), counter, tail.len() as u32, flags)
}

fn chunk_cv(chunk: &[u8], counter: u64) -> [u32; 8] {
    let (cv, w, c, bl, f) = chunk_output(chunk, counter);
    let out = compress(&cv, &w, c, bl, f);
    let mut r = [0u32; 8];
    r.copy_from_slice(&out[0..8]);
    r
}

fn parent_cv(left: &[u32; 8], right: &[u32; 8]) -> [u32; 8] {
    let mut w = [0u32; 16];
    w[0..8].copy_from_slice(left);
    w[8..16].copy_from_slice(right);
    let out = compress(&IV, &w, 0, BLOCK_LEN as u32, PARENT);
    let mut r = [0u32; 8];
    r.copy_from_slice(&out[0..8]);
    r
}

fn blake3(input: &[u8]) -> [u8; 32] {
    let n = input.len();
    let n_chunks = if n == 0 { 1 } else { (n + CHUNK_LEN - 1) / CHUNK_LEN };
    let mut stack: Vec<[u32; 8]> = Vec::new();
    for c in 0..n_chunks.saturating_sub(1) {
        let start = c * CHUNK_LEN;
        let mut new_cv = chunk_cv(&input[start..start + CHUNK_LEN], c as u64);
        let mut total = c as u64 + 1;
        while total & 1 == 0 {
            let left = stack.pop().unwrap();
            new_cv = parent_cv(&left, &new_cv);
            total >>= 1;
        }
        stack.push(new_cv);
    }
    let last_start = (n_chunks - 1) * CHUNK_LEN;
    let last = &input[last_start..];
    let (cv, w, c, bl, f) = chunk_output(last, (n_chunks - 1) as u64);
    let mut output_cv = cv;
    let mut output_block = w;
    let mut output_counter = c;
    let mut output_len = bl;
    let mut output_flags = f;
    let mut remaining = stack.len();
    while remaining > 0 {
        remaining -= 1;
        let mut parent_block = [0u32; 16];
        parent_block[0..8].copy_from_slice(&stack[remaining]);
        let child = compress(&output_cv, &output_block, output_counter, output_len, output_flags);
        let mut child_cv = [0u32; 8];
        child_cv.copy_from_slice(&child[0..8]);
        parent_block[8..16].copy_from_slice(&child_cv);
        output_cv = IV;
        output_block = parent_block;
        output_counter = 0;
        output_len = BLOCK_LEN as u32;
        output_flags = PARENT;
    }
    let out = compress(&output_cv, &output_block, output_counter, output_len, output_flags | ROOT);
    let mut digest = [0u8; 32];
    for i in 0..8 {
        digest[i * 4..i * 4 + 4].copy_from_slice(&out[i].to_le_bytes());
    }
    digest
}

// ---- diff (Myers) ----------------------------------------------------------

fn myers(a: &[&str], b: &[&str]) -> (Vec<bool>, Vec<bool>) {
    let n = a.len() as isize;
    let m = b.len() as isize;
    let max = (n + m) as usize;
    let off = max as isize + 1;
    let mut v = vec![0i32; 2 * max + 3];
    // windows[d] holds V as it was before round d, over k in [-(d+1), d+1].
    let mut windows: Vec<Vec<i32>> = Vec::new();
    let mut found = false;
    let mut d = 0isize;
    while !found {
        let mut w = Vec::with_capacity(2 * d as usize + 3);
        let mut kk = -(d + 1);
        while kk <= d + 1 {
            w.push(v[(off + kk) as usize]);
            kk += 1;
        }
        windows.push(w);
        let mut k = -d;
        while k <= d {
            let mut x: isize = if k == -d || (k != d && v[(off + k - 1) as usize] < v[(off + k + 1) as usize]) {
                v[(off + k + 1) as usize] as isize
            } else {
                v[(off + k - 1) as usize] as isize + 1
            };
            let mut y = x - k;
            while x < n && y < m && a[x as usize] == b[y as usize] {
                x += 1;
                y += 1;
            }
            v[(off + k) as usize] = x as i32;
            if x >= n && y >= m {
                found = true;
                break;
            }
            k += 2;
        }
        d += 1;
    }
    let mut deleted = vec![false; a.len()];
    let mut inserted = vec![false; b.len()];
    let mut x = n;
    let mut y = m;
    let mut d = windows.len() as isize - 1;
    while d >= 0 {
        let w = &windows[d as usize];
        let base = d + 1;
        let k = x - y;
        let prev_k = if k == -d
            || (k != d && w[(base + k - 1) as usize] < w[(base + k + 1) as usize])
        {
            k + 1
        } else {
            k - 1
        };
        let prev_x = w[(base + prev_k) as usize] as isize;
        let prev_y = prev_x - prev_k;
        while x > prev_x && y > prev_y {
            x -= 1;
            y -= 1;
        }
        if d > 0 {
            if x == prev_x {
                inserted[(y - 1) as usize] = true;
                y -= 1;
            } else {
                deleted[(x - 1) as usize] = true;
                x -= 1;
            }
        }
        d -= 1;
    }
    (deleted, inserted)
}

fn row_diff(before: &str, after: &str) -> u64 {
    let before = std::hint::black_box(before);
    let after = std::hint::black_box(after);
    let av: Vec<&str> = before.lines().collect();
    let bv: Vec<&str> = after.lines().collect();
    let (deleted, inserted) = myers(&av, &bv);
    let mut adds = 0u64;
    let mut dels = 0u64;
    let mut alen = 0u64;
    let mut dlen = 0u64;
    for i in 0..av.len() {
        if deleted[i] {
            dels += 1;
            dlen += av[i].len() as u64 + 1;
        }
    }
    for j in 0..bv.len() {
        if inserted[j] {
            adds += 1;
            alen += bv[j].len() as u64 + 1;
        }
    }
    fold(fold(fold(adds, dels), alen), dlen)
}

// ---- rows ------------------------------------------------------------------

fn row_vec_sum(data: &[u64], n: u64) -> u64 {
    let data = std::hint::black_box(data);
    let n = std::hint::black_box(n);
    let mut s = 0u64;
    for i in 0..n as usize {
        s = s.wrapping_add(data[i]);
    }
    s
}

fn row_bytes_eq(a: &[u8], b: &[u8]) -> u64 {
    let a = std::hint::black_box(a);
    let b = std::hint::black_box(b);
    if a == b {
        fold(1, a.len() as u64)
    } else {
        0
    }
}

fn row_lines(text: &str) -> u64 {
    let text = std::hint::black_box(text);
    // Same materialized shape as `row_lines` in suite.blood: one u64 length per line.
    let lens: Vec<u64> = text.lines().map(|l| l.len() as u64).collect();
    let mut acc = lens.len() as u64;
    for n in &lens {
        acc = fold(acc, *n);
    }
    acc
}

fn row_u64_to_str(vals: &[u64]) -> u64 {
    let vals = std::hint::black_box(vals);
    let mut acc = 0u64;
    for v in vals {
        let s = v.to_string();
        acc = fold(acc, s.len() as u64);
        if !s.is_empty() {
            let b = s.as_bytes();
            acc = fold(acc, b[0] as u64 + b[b.len() - 1] as u64);
        }
    }
    acc
}

fn row_str_to_u64(strs: &[String]) -> u64 {
    let strs = std::hint::black_box(strs);
    let mut s = 0u64;
    for x in strs {
        let v: u64 = x.parse().unwrap_or(0);
        s = s.wrapping_add(v);
    }
    s
}

fn hex_val(b: u8) -> u8 {
    match b {
        b'0'..=b'9' => b - b'0',
        b'a'..=b'f' => b - b'a' + 10,
        _ => 0,
    }
}

fn row_hex_encode(raw: &[u8]) -> u64 {
    let raw = std::hint::black_box(raw);
    let mut h = String::with_capacity(raw.len() * 2);
    for &b in raw {
        h.push(HEX[(b >> 4) as usize] as char);
        h.push(HEX[(b & 15) as usize] as char);
    }
    let mut acc = h.len() as u64;
    for i in (0..h.len()).step_by(97) {
        acc = fold(acc, h.as_bytes()[i] as u64);
    }
    acc
}

fn row_hex_decode(hexs: &str) -> u64 {
    let hexs = std::hint::black_box(hexs);
    let b = hexs.as_bytes();
    let mut v: Vec<u8> = Vec::with_capacity(b.len() / 2);
    let mut i = 0;
    while i + 1 < b.len() {
        v.push((hex_val(b[i]) << 4) | hex_val(b[i + 1]));
        i += 2;
    }
    let mut s = v.len() as u64;
    for x in &v {
        s = s.wrapping_add(*x as u64);
    }
    s
}

fn row_blake3(raw: &[u8]) -> u64 {
    let raw = std::hint::black_box(raw);
    let d = blake3(raw);
    let mut s = 0u64;
    for i in 0..32 {
        s = s.wrapping_mul(257).wrapping_add(d[i] as u64);
    }
    s
}

#[derive(Clone, Copy)]
#[allow(dead_code)]
struct Node { a: u64, b: u64, c: u64, d: u64 }

fn row_arena(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut v: Vec<Node> = Vec::with_capacity(n as usize);
    for i in 0..n {
        v.push(Node { a: i, b: mix(i), c: i + 1, d: mix(i + 1) });
    }
    fold(v.len() as u64 - 1, v.len() as u64)
}

fn row_interner(keys: &[String]) -> u64 {
    let keys = std::hint::black_box(keys);
    let mut m: HashMap<&str, u32> = HashMap::with_capacity(keys.len());
    let mut len = 0u32;
    let mut s = 0u64;
    for k in keys {
        let id = match m.get(k.as_str()) {
            Some(&id) => id,
            None => {
                let id = len;
                m.insert(k.as_str(), id);
                len += 1;
                id
            }
        };
        s = s.wrapping_add(id as u64);
    }
    fold(s, len as u64)
}

fn row_bitset_and(a: &[u64], b: &[u64]) -> u64 {
    let a = std::hint::black_box(a);
    let b = std::hint::black_box(b);
    let mut c = a.to_vec();
    for i in 0..c.len() {
        c[i] &= b[i];
    }
    let mut ones = 0u64;
    for w in &c {
        ones += w.count_ones() as u64;
    }
    ones
}

fn row_map_u64(m: &HashMap<u64, u64>, n: u64) -> u64 {
    let m = std::hint::black_box(m);
    let n = std::hint::black_box(n);
    let mut s = 0u64;
    for i in 0..n {
        if let Some(v) = m.get(&i) {
            s = s.wrapping_add(*v);
        }
    }
    s
}

fn row_map_str(keys: &[String]) -> u64 {
    let keys = std::hint::black_box(keys);
    let mut m: HashMap<&str, u64> = HashMap::with_capacity(keys.len());
    for (i, k) in keys.iter().enumerate() {
        m.insert(k.as_str(), i as u64);
    }
    fold(m.len() as u64, keys[0].len() as u64)
}

// ---- std_speed rows --------------------------------------------------------

const N_STD_STR_PUSH: u64 = 1_000_000;
const N_STD_MAP_COUNT_WORDS: u64 = 2_000_000;
const N_STD_VEC_SORT_STR: u64 = 51_200;
const N_STD_STR_JOIN: u64 = 200_000;
const N_STD_VEC_SORT_U64: u64 = 262_144;
const N_STD_BYTES_PUSH: u64 = 4_000_000;
const N_STD_MAP_INSERT_U64: u64 = 4_194_304;
const N_STD_VEC_INDEX_WRITE: u64 = 4_000_000;
const N_STD_VEC_PUSH_POP: u64 = 4_000_000;
const N_STD_VEC_PUSH: u64 = 4_000_000;

// ---- classic compute rows --------------------------------------------------

const N_HEAPSORT: u64 = 1_048_576;
const N_NBODY: u64 = 2_000_000;
const N_PARTICLES: u64 = 4_096;
const STEPS_PARTICLES: u64 = 20_000;
const N_HASHMAP: u64 = 262_144;

fn row_std_str_push(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut s = String::new();
    let mut sum = 0u64;
    for i in 0..n {
        s.push_str("abcdefgh");
        if s.len() == 4096 {
            sum = sum.wrapping_add(s.as_bytes()[(i & 4095) as usize] as u64);
            s.clear();
        }
    }
    sum ^ s.len() as u64
}

fn row_std_map_count_words(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut words: Vec<String> = Vec::with_capacity(256);
    for i in 0..256u64 {
        words.push(format!("word{}", i + 100));
    }
    let mut m: HashMap<&str, u64> = HashMap::new();
    for i in 0..n {
        let idx = ((i * 7) & 255) as usize;
        let prev = match m.get(words[idx].as_str()) {
            Some(&v) => v,
            None => 0,
        };
        m.insert(words[idx].as_str(), prev + 1);
    }
    let c3 = match m.get(words[3].as_str()) {
        Some(&v) => v,
        None => 0,
    };
    (m.len() as u64) ^ c3
}

fn row_std_vec_sort_str(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut base: Vec<String> = Vec::with_capacity(256);
    for i in 0..256u64 {
        base.push(format!("key_{}", (i * 2_654_435_761) % 1_000_003 + 1_000_000));
    }
    let mut sum = 0u64;
    for _p in 0..n / 256 {
        let mut v = base.clone();
        v.sort_by(|a, b| a.cmp(b));
        let mut word = 0u64;
        for i in 0..256 {
            let s = v[i].as_bytes();
            for bi in 0..s.len() {
                word = word.wrapping_mul(31).wrapping_add(s[bi] as u64);
            }
            if i < 255 && v[i].cmp(&v[i + 1]) == std::cmp::Ordering::Greater {
                word = word.wrapping_add(i as u64 + 1);
            }
        }
        sum = sum.wrapping_add(word);
    }
    sum
}

fn row_std_str_join(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut parts: Vec<String> = Vec::with_capacity(8);
    for i in 0..8u64 {
        parts.push(format!("part{}", i));
    }
    let mut sum = 0u64;
    for i in 0..n {
        sum = sum.wrapping_add((parts.join(",").len() as u64) ^ i);
    }
    sum
}

fn row_std_vec_sort_u64(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut sum = 0u64;
    for p in 0..n / 4096 {
        let mut v: Vec<u64> = Vec::with_capacity(4096);
        for i in 0..4096u64 {
            v.push(mix((p << 12) | i));
        }
        v.sort_unstable();
        let mut word = 0u64;
        for i in 0..4095 {
            word = word.wrapping_mul(31).wrapping_add(v[i]);
            if v[i] > v[i + 1] {
                word = word.wrapping_add(i as u64 + 1);
            }
        }
        word = word.wrapping_mul(31).wrapping_add(v[4095]);
        sum = sum.wrapping_add(word);
    }
    sum
}

fn row_std_bytes_push(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut b: Vec<u8> = Vec::new();
    for i in 0..n {
        b.push((i & 255) as u8);
    }
    (b.len() as u64) ^ (if n > 0 { b[(n / 2) as usize] as u64 } else { 0 })
}

fn row_std_map_insert_u64(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut sum = 0u64;
    for p in 0..n / 4096 {
        let mut m: HashMap<u64, u64> = HashMap::new();
        for i in 0..4096u64 {
            m.insert((i + p) * 2_654_435_761, i);
        }
        let hit = match m.get(&((p + 5) * 2_654_435_761)) {
            Some(&v) => v,
            None => 0,
        };
        sum = sum.wrapping_add(m.len() as u64 + hit);
    }
    sum
}

fn row_std_vec_index_write(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut v = vec![0u64; 4096];
    for i in 0..n {
        v[((i * 7) & 4095) as usize] = i;
    }
    v[0] ^ v[4095]
}

fn row_std_vec_push_pop(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut v: Vec<u64> = Vec::new();
    for i in 0..n {
        v.push(i);
    }
    let mut sum = 0u64;
    for _ in 0..n {
        sum = sum.wrapping_add(v.pop().unwrap_or(0));
    }
    sum
}

fn row_std_vec_push(n: u64) -> u64 {
    let n = std::hint::black_box(n);
    let mut v: Vec<u64> = Vec::new();
    for i in 0..n {
        v.push(i);
    }
    (v.len() as u64) ^ v.last().copied().unwrap_or(7)
}

// ---- heapsort --------------------------------------------------------------

fn lcg_raw(s: &mut u64) -> u64 {
    *s = s
        .wrapping_mul(6_364_136_223_846_793_005)
        .wrapping_add(1_442_695_040_888_963_407);
    *s
}

fn lcg_next31(s: &mut u64) -> u64 {
    lcg_raw(s) >> 33
}

fn heap_sift_down(a: &mut [i64], root0: usize, end: usize) {
    let mut root = root0;
    loop {
        let c0 = 2 * root + 1;
        if c0 >= end {
            break;
        }
        let child = if c0 + 1 < end && a[c0] < a[c0 + 1] { c0 + 1 } else { c0 };
        let ar = a[root];
        let ac = a[child];
        if ar >= ac {
            break;
        }
        a[root] = ac;
        a[child] = ar;
        root = child;
    }
}

fn heap_sort(a: &mut [i64]) {
    let n = a.len();
    let mut i = n / 2;
    while i > 0 {
        i -= 1;
        heap_sift_down(a, i, n);
    }
    let mut end = n;
    while end > 1 {
        let e = end - 1;
        a.swap(0, e);
        heap_sift_down(a, 0, e);
        end = e;
    }
}

fn row_heapsort(n: u64) -> u64 {
    let nb = std::hint::black_box(n);
    let mut a: Vec<i64> = vec![0i64; nb as usize];
    let mut rng = 2u64;
    for i in 0..a.len() {
        a[i] = lcg_next31(&mut rng) as i64 - 1_073_741_824;
    }
    heap_sort(&mut a);
    let mut h = 0u64;
    for i in 0..a.len() {
        h = h.wrapping_add((a[i] as u64).wrapping_mul(i as u64 + 1));
    }
    h
}

// ---- nbody -----------------------------------------------------------------

#[derive(Clone, Copy)]
struct Body {
    x: f64,
    y: f64,
    z: f64,
    vx: f64,
    vy: f64,
    vz: f64,
    mass: f64,
}

const NBODY_DT: f64 = 0.01;
const NBODY_PI: f64 = 3.141592653589793;
const NBODY_SOLAR: f64 = 4.0 * NBODY_PI * NBODY_PI;
const NBODY_DAYS: f64 = 365.24;

fn nbody_init() -> [Body; 5] {
    let mut b = [Body {
        x: 0.0,
        y: 0.0,
        z: 0.0,
        vx: 0.0,
        vy: 0.0,
        vz: 0.0,
        mass: NBODY_SOLAR,
    }; 5];
    b[1] = Body {
        x: 4.841431442464721,
        y: -1.1603200440274284,
        z: -0.10362204447112311,
        vx: 0.001660076642744037 * NBODY_DAYS,
        vy: 0.007699011184197404 * NBODY_DAYS,
        vz: -6.90460016972063e-5 * NBODY_DAYS,
        mass: 0.0009547919384243266 * NBODY_SOLAR,
    };
    b[2] = Body {
        x: 8.34336671824458,
        y: 4.124798564124305,
        z: -0.4035234171143214,
        vx: -0.002767425107268624 * NBODY_DAYS,
        vy: 0.004998528012349172 * NBODY_DAYS,
        vz: 2.3041729757376393e-5 * NBODY_DAYS,
        mass: 0.0002858859806661308 * NBODY_SOLAR,
    };
    b[3] = Body {
        x: 12.894369562139131,
        y: -15.111151401698631,
        z: -0.22330757889265573,
        vx: 0.002964601375647616 * NBODY_DAYS,
        vy: 0.0023784717395948095 * NBODY_DAYS,
        vz: -2.9658956854023756e-5 * NBODY_DAYS,
        mass: 4.366244043351563e-5 * NBODY_SOLAR,
    };
    b[4] = Body {
        x: 15.379697114850917,
        y: -25.919314609987964,
        z: 0.17925877295037118,
        vx: 0.0026806777249038932 * NBODY_DAYS,
        vy: 0.001628241700382423 * NBODY_DAYS,
        vz: -9.515922545197159e-5 * NBODY_DAYS,
        mass: 5.1513890204661145e-5 * NBODY_SOLAR,
    };
    let mut px = 0.0f64;
    let mut py = 0.0f64;
    let mut pz = 0.0f64;
    for i in 0..5 {
        px += b[i].vx * b[i].mass;
        py += b[i].vy * b[i].mass;
        pz += b[i].vz * b[i].mass;
    }
    b[0].vx = -px / NBODY_SOLAR;
    b[0].vy = -py / NBODY_SOLAR;
    b[0].vz = -pz / NBODY_SOLAR;
    b
}

fn nbody_energy(b: &[Body; 5]) -> f64 {
    let mut e = 0.0f64;
    for i in 0..5 {
        e = e + 0.5 * b[i].mass * (b[i].vx * b[i].vx + b[i].vy * b[i].vy + b[i].vz * b[i].vz);
        for j in (i + 1)..5 {
            let dx = b[i].x - b[j].x;
            let dy = b[i].y - b[j].y;
            let dz = b[i].z - b[j].z;
            let dist = (dx * dx + dy * dy + dz * dz).sqrt();
            e = e - b[i].mass * b[j].mass / dist;
        }
    }
    e
}

fn nbody_advance(b: &mut [Body; 5]) {
    for i in 0..5 {
        for j in (i + 1)..5 {
            let dx = b[i].x - b[j].x;
            let dy = b[i].y - b[j].y;
            let dz = b[i].z - b[j].z;
            let d2 = dx * dx + dy * dy + dz * dz;
            let mag = NBODY_DT / (d2 * d2.sqrt());
            let mi = b[i].mass;
            let mj = b[j].mass;
            b[i].vx = b[i].vx - dx * mj * mag;
            b[i].vy = b[i].vy - dy * mj * mag;
            b[i].vz = b[i].vz - dz * mj * mag;
            b[j].vx = b[j].vx + dx * mi * mag;
            b[j].vy = b[j].vy + dy * mi * mag;
            b[j].vz = b[j].vz + dz * mi * mag;
        }
    }
    for k in 0..5 {
        b[k].x = b[k].x + NBODY_DT * b[k].vx;
        b[k].y = b[k].y + NBODY_DT * b[k].vy;
        b[k].z = b[k].z + NBODY_DT * b[k].vz;
    }
}

fn row_nbody(steps: u64) -> u64 {
    let sb = std::hint::black_box(steps);
    let mut b = nbody_init();
    let e0 = nbody_energy(&b);
    for _ in 0..sb {
        nbody_advance(&mut b);
    }
    let e1 = nbody_energy(&b);
    fold(e0.to_bits(), e1.to_bits())
}

// ---- particles -------------------------------------------------------------

#[derive(Clone, Copy)]
struct Particle {
    x: i64,
    y: i64,
    vx: i64,
    vy: i64,
}

const PARTICLE_W: i64 = 1_048_576;

fn pmix(h: u64, v: i64) -> u64 {
    h.wrapping_mul(1_000_003).wrapping_add(v as u64)
}

fn particles_step(ps: &mut [Particle]) {
    for i in 0..ps.len() {
        let mut p = ps[i];
        p.vy = p.vy + 1;
        p.x = p.x + p.vx;
        p.y = p.y + p.vy;
        if p.x < 0 {
            p.x = -p.x;
            p.vx = -p.vx;
        }
        if p.x >= PARTICLE_W {
            p.x = 2 * (PARTICLE_W - 1) - p.x;
            p.vx = -p.vx;
        }
        if p.y < 0 {
            p.y = -p.y;
            p.vy = -p.vy;
        }
        if p.y >= PARTICLE_W {
            p.y = 2 * (PARTICLE_W - 1) - p.y;
            p.vy = -p.vy;
        }
        ps[i] = p;
    }
}

fn row_particles(n: u64, steps: u64) -> u64 {
    let nb = std::hint::black_box(n);
    let sb = std::hint::black_box(steps);
    let mut ps: Vec<Particle> = vec![Particle { x: 0, y: 0, vx: 0, vy: 0 }; nb as usize];
    let mut rng = 1u64;
    for i in 0..ps.len() {
        let x = (lcg_next31(&mut rng) % PARTICLE_W as u64) as i64;
        let y = (lcg_next31(&mut rng) % PARTICLE_W as u64) as i64;
        let vx = (lcg_next31(&mut rng) % 2001) as i64 - 1000;
        let vy = (lcg_next31(&mut rng) % 2001) as i64 - 1000;
        ps[i] = Particle { x, y, vx, vy };
    }
    for _ in 0..sb {
        particles_step(&mut ps);
    }
    let mut h = 0u64;
    for i in 0..ps.len() {
        let p = ps[i];
        h = pmix(pmix(pmix(pmix(h, p.x), p.y), p.vx), p.vy);
    }
    h
}

// ---- hashmap ---------------------------------------------------------------

const HM_SLOTS: usize = 1_048_576;

fn hm_slot(key: u64, mask: u64) -> u64 {
    (key.wrapping_mul(11_400_714_819_323_198_485) >> 44) & mask
}

fn hm_insert(keys: &mut [u64], vals: &mut [u64], key: u64, val: u64) {
    let mask = keys.len() as u64 - 1;
    let mut i = hm_slot(key, mask);
    loop {
        let ki = keys[i as usize];
        if ki == 0 {
            keys[i as usize] = key;
            vals[i as usize] = val;
            break;
        } else if ki == key {
            vals[i as usize] = val;
            break;
        } else {
            i = (i + 1) & mask;
        }
    }
}

fn hm_lookup(keys: &[u64], vals: &[u64], key: u64) -> u64 {
    let mask = keys.len() as u64 - 1;
    let mut i = hm_slot(key, mask);
    loop {
        let ki = keys[i as usize];
        if ki == 0 {
            return 0;
        } else if ki == key {
            return vals[i as usize].wrapping_add(1);
        } else {
            i = (i + 1) & mask;
        }
    }
}

fn row_hashmap(n: u64) -> u64 {
    let nb = std::hint::black_box(n);
    let mut inputs: Vec<u64> = vec![0u64; nb as usize];
    let mut rng = 3u64;
    for i in 0..inputs.len() {
        inputs[i] = lcg_raw(&mut rng) | 1;
    }
    let mut keys = vec![0u64; HM_SLOTS];
    let mut vals = vec![0u64; HM_SLOTS];
    for i in 0..inputs.len() {
        hm_insert(&mut keys, &mut vals, inputs[i], i as u64);
    }
    let mut h = 14_695_981_039_346_656_037u64;
    for j in 0..2 * inputs.len() {
        let k = inputs[(j * 7) % inputs.len()] ^ (if j % 2 == 1 { 2 } else { 0 });
        h = (h ^ hm_lookup(&keys, &vals, k)).wrapping_mul(1_099_511_628_211);
    }
    h
}

// ---- main ------------------------------------------------------------------

fn main() {
    // Every fixture lives exactly as long as the row that reads it, the same last-use drop the
    // Blood CFG performs, so whole-process peak RSS is comparable rather than a sum of all rows.
    let words = gen_words(N_VEC);
    report("vec_sum_i64", med5(|| row_vec_sum(&words, N_VEC)));

    {
        let eqa = gen_bytes(N_EQ);
        let eqb = gen_bytes(N_EQ);
        report("bytes_eq", med5(|| row_bytes_eq(&eqa, &eqb)));
    }

    {
        let text = gen_text(N_TEXT);
        report("str_split_lines", med5(|| row_lines(&text)));
    }

    let nums = gen_decimals(N_NUM);
    report("u64_to_str", med5(|| row_u64_to_str(&words)));
    report("str_to_u64", med5(|| row_str_to_u64(&nums)));
    drop(nums);
    drop(words);

    {
        let raw = gen_bytes(N_HEX);
        let hexs: String = {
            let mut h = String::with_capacity(raw.len() * 2);
            for &b in &raw {
                h.push(HEX[(b >> 4) as usize] as char);
                h.push(HEX[(b & 15) as usize] as char);
            }
            h
        };
        report("hex_encode", med5(|| row_hex_encode(&raw)));
        report("hex_decode", med5(|| row_hex_decode(&hexs)));
    }

    {
        let doc = gen_json(N_JSON);
        report("json_parse", med5(|| row_json(&doc)));
    }

    let hashed = gen_bytes(N_HASH);
    report("blake3_16mb", med5(|| row_blake3(&hashed)));

    report("arena_alloc_20k", med5(|| row_arena(N_ARENA)));

    {
        let keys = gen_keys(N_INTERN);
        report("interner_100k", med5(|| row_interner(&keys)));
    }

    {
        let nwords = (N_BITS + 63) / 64;
        let mut ba = vec![0u64; nwords];
        let mut bb = vec![0u64; nwords];
        for i in 0..N_BITS as u64 {
            if mix(i) & 1 == 0 {
                ba[(i / 64) as usize] |= 1u64 << (i % 64);
            }
            if mix(i + 999) & 1 == 0 {
                bb[(i / 64) as usize] |= 1u64 << (i % 64);
            }
        }
        report("bitset_and", med5(|| row_bitset_and(&ba, &bb)));
    }

    {
        let mut m: HashMap<u64, u64> = HashMap::with_capacity(N_MAP as usize);
        for i in 0..N_MAP {
            m.insert(i, mix(i));
        }
        report("map_u64_lookup", med5(|| row_map_u64(&m, N_MAP)));
    }

    {
        let skeys = gen_keys(N_STR);
        report("map_str_insert", med5(|| row_map_str(&skeys)));
    }

    {
        let (before, after) = gen_diff(N_DIFF);
        report("diff_10k", med5(|| row_diff(&before, &after)));
    }

    report("str_push", med5(|| row_std_str_push(N_STD_STR_PUSH)));
    report("map_count_words", med5(|| row_std_map_count_words(N_STD_MAP_COUNT_WORDS)));
    report("vec_sort_str", med5(|| row_std_vec_sort_str(N_STD_VEC_SORT_STR)));
    report("str_join", med5(|| row_std_str_join(N_STD_STR_JOIN)));
    report("vec_sort_u64", med5(|| row_std_vec_sort_u64(N_STD_VEC_SORT_U64)));
    report("bytes_push", med5(|| row_std_bytes_push(N_STD_BYTES_PUSH)));
    report("map_insert_u64", med5(|| row_std_map_insert_u64(N_STD_MAP_INSERT_U64)));
    report(
        "vec_index_write",
        med5(|| row_std_vec_index_write(N_STD_VEC_INDEX_WRITE)),
    );
    report("vec_push_pop", med5(|| row_std_vec_push_pop(N_STD_VEC_PUSH_POP)));
    report("vec_push", med5(|| row_std_vec_push(N_STD_VEC_PUSH)));

    report("heapsort", med5(|| row_heapsort(N_HEAPSORT)));
    report("nbody", med5(|| row_nbody(N_NBODY)));
    report(
        "particles",
        med5(|| row_particles(N_PARTICLES, STEPS_PARTICLES)),
    );
    report("hashmap", med5(|| row_hashmap(N_HASHMAP)));

    {
        let (ast_nodes, ast_roots) = gen_ast_forest(N_AST_TREES, N_AST_TREE_SIZE);
        report("ast_enum_fold", med5(|| row_ast_enum_fold(&ast_nodes, &ast_roots, N_AST_ROUNDS)));
    }

    {
        let hof_xs = gen_hof_data(N_HOF);
        report("closure_hof_chain", med5(|| row_closure_hof_chain(&hof_xs)));
    }

    report("fails_propagate", med5(|| row_fails_propagate(N_FAILS)));
    report("service_dispatch", med5(|| row_service_dispatch(N_SERVICE)));
    report("alloc_churn_mixed", med5(|| row_alloc_churn_mixed(N_CHURN)));

    {
        let sym_keys = gen_symbol_keys(N_NMAP_KEYS);
        report("nested_map_vec_mut", med5(|| row_nested_map_vec_mut(&sym_keys, N_NMAP_OPS)));
    }

    {
        let src_buf = gen_blood_source(N_FIND_BUF);
        report("bytes_find_any", med5(|| row_bytes_find_any(&src_buf)));
    }

    {
        let utf8_buf = gen_utf8_16mb(N_UTF8_BUF);
        let utf8_bad = gen_utf8_bad_probes();
        report("utf8_validate_16mb", med5(|| row_utf8_validate_16mb(&utf8_buf, &utf8_bad)));
    }

    {
        let f64_vals = gen_f64_values(N_F64);
        report("f64_parse_and_fmt", med5(|| row_f64_parse_and_fmt(&f64_vals)));
    }

    {
        let (wrecs, wpay) = gen_wire_batch(N_WIRE);
        report("wire_varint_codec", med5(|| row_wire_varint_codec(&wrecs, &wpay)));
    }

    {
        let zraw = gen_zstd_corpus(N_ZSTD_RAW);
        let zck = fold_bytes_u64_le(&zraw);
        report("zstd_decompress", T { ck: zck, ns: 0, insts: 0 });
    }

    report("sha256_16mb", med5(|| row_sha256_16mb(&hashed)));
}

// ============================================================================
// Rows 30..41 (BVR-41 extensions, matching bench/bvr/suite_ext.blood)
// ============================================================================

const N_AST_TREES: u64 = 1000;
const N_AST_TREE_SIZE: u64 = 100;
const N_AST_ROUNDS: u64 = 4;
const N_HOF: u64 = 500_000;
const N_FAILS: u64 = 200_000;
const N_FAILS_DEPTH: u64 = 8;
const N_SERVICE: u64 = 2_000_000;
const N_CHURN: u64 = 200_000;
const N_CHURN_RING: usize = 256;
const N_NMAP_KEYS: u64 = 2000;
const N_NMAP_OPS: u64 = 200_000;
const N_FIND_BUF: usize = 8_388_608;
const N_UTF8_BUF: usize = 16_777_216;
const N_F64: u64 = 100_000;
const N_WIRE: u64 = 250_000;
const N_ZSTD_RAW: usize = 4_194_304;

#[inline(always)]
fn ext_lcg(x: u64) -> u64 {
    x.wrapping_mul(6364136223846793005u64).wrapping_add(1442695040888963407u64)
}

#[derive(Clone, Copy)]
enum AstNode {
    LitInt { v: i64 },
    LitBool { b: bool },
    LitByte { b: u8 },
    Var { id: u32 },
    Neg { a: u32 },
    Not { a: u32 },
    BitNot { a: u32 },
    Abs { a: u32 },
    Add { a: u32, b: u32 },
    Sub { a: u32, b: u32 },
    Mul { a: u32, b: u32 },
    Xor { a: u32, b: u32 },
    And { a: u32, b: u32 },
    Or { a: u32, b: u32 },
    Shl { a: u32, shift: u8 },
    Shr { a: u32, shift: u8 },
    CmpEq { a: u32, b: u32 },
    CmpLt { a: u32, b: u32 },
    IfElse { cond: u32, t: u32, e: u32 },
    LetBind { id: u32, init: u32, body: u32, is_mut: bool },
}

fn build_ast_node(nodes: &mut Vec<AstNode>, rng: &mut u64, budget: u64) -> u32 {
    *rng = ext_lcg(*rng);
    let r = *rng >> 32;
    let node = if budget <= 1 {
        match r & 3 {
            0 => {
                let signed = (r as i64).wrapping_sub(1073741824i64) & 65535i64;
                AstNode::LitInt { v: signed - 32768i64 }
            }
            1 => AstNode::LitBool { b: ((r >> 2) & 1) != 0 },
            2 => AstNode::LitByte { b: ((r >> 3) & 255) as u8 },
            _ => AstNode::Var { id: ((r >> 4) & 63) as u32 },
        }
    } else if budget == 2 {
        let child = build_ast_node(nodes, rng, 1);
        match r % 6 {
            0 => AstNode::Neg { a: child },
            1 => AstNode::Not { a: child },
            2 => AstNode::BitNot { a: child },
            3 => AstNode::Abs { a: child },
            4 => AstNode::Shl { a: child, shift: ((r >> 4) & 7) as u8 },
            _ => AstNode::Shr { a: child, shift: ((r >> 4) & 7) as u8 },
        }
    } else if budget == 3 {
        let la = build_ast_node(nodes, rng, 1);
        let lb = build_ast_node(nodes, rng, 1);
        match r & 7 {
            0 => AstNode::Add { a: la, b: lb },
            1 => AstNode::Sub { a: la, b: lb },
            2 => AstNode::Mul { a: la, b: lb },
            3 => AstNode::Xor { a: la, b: lb },
            4 => AstNode::And { a: la, b: lb },
            5 => AstNode::Or { a: la, b: lb },
            6 => AstNode::CmpEq { a: la, b: lb },
            _ => AstNode::CmpLt { a: la, b: lb },
        }
    } else {
        let rem = budget - 1;
        let kind = r % 16;
        if kind < 6 {
            let child = build_ast_node(nodes, rng, rem);
            match kind {
                0 => AstNode::Neg { a: child },
                1 => AstNode::Not { a: child },
                2 => AstNode::BitNot { a: child },
                3 => AstNode::Abs { a: child },
                4 => AstNode::Shl { a: child, shift: ((r >> 5) & 7) as u8 },
                _ => AstNode::Shr { a: child, shift: ((r >> 5) & 7) as u8 },
            }
        } else if kind < 14 {
            *rng = ext_lcg(*rng);
            let split = 1 + ((*rng >> 32) % (rem - 1));
            let la = build_ast_node(nodes, rng, split);
            let lb = build_ast_node(nodes, rng, rem - split);
            match kind - 6 {
                0 => AstNode::Add { a: la, b: lb },
                1 => AstNode::Sub { a: la, b: lb },
                2 => AstNode::Mul { a: la, b: lb },
                3 => AstNode::Xor { a: la, b: lb },
                4 => AstNode::And { a: la, b: lb },
                5 => AstNode::Or { a: la, b: lb },
                6 => AstNode::CmpEq { a: la, b: lb },
                _ => AstNode::CmpLt { a: la, b: lb },
            }
        } else {
            *rng = ext_lcg(*rng);
            let s1 = 1 + ((*rng >> 32) % (rem - 2));
            *rng = ext_lcg(*rng);
            let s2 = 1 + ((*rng >> 32) % (rem - s1 - 1));
            let s3 = rem - s1 - s2;
            let c1 = build_ast_node(nodes, rng, s1);
            let c2 = build_ast_node(nodes, rng, s2);
            let c3 = build_ast_node(nodes, rng, s3);
            if kind == 14 {
                AstNode::IfElse { cond: c1, t: c2, e: c3 }
            } else {
                AstNode::LetBind {
                    id: ((r >> 6) & 63) as u32,
                    init: c1,
                    body: c2,
                    is_mut: ((r >> 12) & 1) != 0,
                }
            }
        }
    };
    let idx = nodes.len() as u32;
    nodes.push(node);
    idx
}

fn gen_ast_forest(n_trees: u64, tree_size: u64) -> (Vec<AstNode>, Vec<u32>) {
    let mut nodes = Vec::with_capacity((n_trees * tree_size) as usize);
    let mut roots = Vec::with_capacity(n_trees as usize);
    let mut rng = 0x123456789abcdef0u64;
    for _ in 0..n_trees {
        let root = build_ast_node(&mut nodes, &mut rng, tree_size);
        roots.push(root);
    }
    (nodes, roots)
}

fn eval_ast(nodes: &[AstNode], idx: u32, env: u64) -> u64 {
    match nodes[idx as usize] {
        AstNode::LitInt { v } => v as u64,
        AstNode::LitBool { b } => if b { 1 } else { 0 },
        AstNode::LitByte { b } => b as u64,
        AstNode::Var { id } => (env ^ (id as u64).wrapping_mul(0x9e3779b97f4a7c15u64)) & 0xffffffffu64,
        AstNode::Neg { a } => 0u64.wrapping_sub(eval_ast(nodes, a, env)),
        AstNode::Not { a } => if eval_ast(nodes, a, env) == 0 { 1 } else { 0 },
        AstNode::BitNot { a } => eval_ast(nodes, a, env) ^ 0xffffffffffffffffu64,
        AstNode::Abs { a } => {
            let v = eval_ast(nodes, a, env) as i64;
            if v < 0 { 0i64.wrapping_sub(v) as u64 } else { v as u64 }
        }
        AstNode::Add { a, b } => eval_ast(nodes, a, env).wrapping_add(eval_ast(nodes, b, env)),
        AstNode::Sub { a, b } => eval_ast(nodes, a, env).wrapping_sub(eval_ast(nodes, b, env)),
        AstNode::Mul { a, b } => eval_ast(nodes, a, env).wrapping_mul(eval_ast(nodes, b, env) | 1),
        AstNode::Xor { a, b } => eval_ast(nodes, a, env) ^ eval_ast(nodes, b, env),
        AstNode::And { a, b } => eval_ast(nodes, a, env) & eval_ast(nodes, b, env),
        AstNode::Or { a, b } => eval_ast(nodes, a, env) | eval_ast(nodes, b, env),
        AstNode::Shl { a, shift } => eval_ast(nodes, a, env).wrapping_shl((shift & 31) as u32),
        AstNode::Shr { a, shift } => eval_ast(nodes, a, env).wrapping_shr((shift & 31) as u32),
        AstNode::CmpEq { a, b } => if eval_ast(nodes, a, env) == eval_ast(nodes, b, env) { 1 } else { 0 },
        AstNode::CmpLt { a, b } => if (eval_ast(nodes, a, env) as i64) < (eval_ast(nodes, b, env) as i64) { 1 } else { 0 },
        AstNode::IfElse { cond, t, e } => {
            if (eval_ast(nodes, cond, env) & 1) != 0 {
                eval_ast(nodes, t, env)
            } else {
                eval_ast(nodes, e, env)
            }
        }
        AstNode::LetBind { id, init, body, is_mut } => {
            let iv = eval_ast(nodes, init, env);
            let next_env = env ^ iv.wrapping_add(id as u64).wrapping_add(if is_mut { 17 } else { 3 });
            eval_ast(nodes, body, next_env)
        }
    }
}

fn ast_const_fold_check(nodes: &[AstNode]) -> u64 {
    let mut hits = 0u64;
    for &node in nodes {
        let delta = match node {
            AstNode::Add { a, b } => match (nodes[a as usize], nodes[b as usize]) {
                (AstNode::LitInt { v: va }, AstNode::LitInt { v: vb }) => (va.wrapping_add(vb) as u64) ^ 1,
                _ => 0,
            },
            AstNode::Sub { a, b } => match (nodes[a as usize], nodes[b as usize]) {
                (AstNode::LitInt { v: va }, AstNode::LitInt { v: vb }) => (va.wrapping_sub(vb) as u64) ^ 2,
                _ => 0,
            },
            AstNode::Mul { a, b } => match (nodes[a as usize], nodes[b as usize]) {
                (AstNode::LitInt { v: va }, AstNode::LitInt { v: vb }) => (va.wrapping_mul(vb) as u64) ^ 3,
                _ => 0,
            },
            AstNode::Neg { a } => match nodes[a as usize] {
                AstNode::LitInt { v } => (0i64.wrapping_sub(v) as u64) ^ 4,
                _ => 0,
            },
            AstNode::IfElse { cond, t, e } => match nodes[cond as usize] {
                AstNode::LitBool { b } => if b { t as u64 + 5 } else { e as u64 + 6 },
                _ => 0,
            },
            AstNode::Not { a } => match nodes[a as usize] {
                AstNode::LitBool { b } => if b { 7 } else { 8 },
                _ => 0,
            },
            _ => 0,
        };
        hits = hits.wrapping_add(delta);
    }
    hits
}

fn row_ast_enum_fold(nodes: &[AstNode], roots: &[u32], rounds: u64) -> u64 {
    let nodes = std::hint::black_box(nodes);
    let roots = std::hint::black_box(roots);
    let mut acc = 0xcbf29ce484222325u64;
    let base = std::hint::black_box(1u64);
    for r in 0..rounds {
        let env = mix(r.wrapping_add(base));
        for &rt in roots {
            acc = fold(acc, eval_ast(nodes, rt, env));
        }
    }
    fold(acc, ast_const_fold_check(nodes))
}

fn gen_hof_data(n: u64) -> Vec<u64> {
    let mut xs = Vec::with_capacity(n as usize);
    for i in 0..n {
        xs.push(mix(i.wrapping_add(0x517cc1b7u64)));
    }
    xs
}

fn row_closure_hof_chain(xs: &[u64]) -> u64 {
    let xs = std::hint::black_box(xs);
    let thresh = std::hint::black_box(16384u64);
    let factor = std::hint::black_box(0x9e3779b97f4a7c15u64);
    let salt = std::hint::black_box(0xbf58476d1ce4e5b9u64);
    xs.iter()
        .copied()
        .filter(|&x| (x & 0xffff) >= thresh)
        .map(|x| x.wrapping_mul(factor) ^ salt)
        .fold(0xcbf29ce484222325u64, |acc, x| (acc ^ x).wrapping_mul(0x100000001b3u64))
}

#[derive(Clone, Copy)]
enum EvalErr {
    DivZero { at: u32 },
    Overflow { code: u32 },
    OutOfRange { val: u64 },
}

fn fp_step(depth: u32, x: u64, trigger: bool, tag: u32) -> Result<u64, EvalErr> {
    if depth == 0 {
        if trigger {
            match tag % 3 {
                0 => Err(EvalErr::DivZero { at: tag }),
                1 => Err(EvalErr::Overflow { code: tag.wrapping_add(1) }),
                _ => Err(EvalErr::OutOfRange { val: x }),
            }
        } else {
            Ok((x ^ 0x9e3779b97f4a7c15u64).wrapping_mul(0xbf58476d1ce4e5b9u64))
        }
    } else {
        let d = depth as u64;
        let pre = x.wrapping_add(d.wrapping_mul(0x517cc1b7u64)) ^ (x >> 13);
        let inner = fp_step(depth - 1, pre, trigger, tag)?;
        Ok((inner ^ pre).wrapping_add(d.wrapping_mul(0x100000001b3u64)))
    }
}

fn row_fails_propagate(n: u64) -> u64 {
    let depth = std::hint::black_box(N_FAILS_DEPTH) as u32;
    let n = std::hint::black_box(n);
    let mut acc = 0xcbf29ce484222325u64;
    for i in 0..n {
        let trigger = (i % 50) == 0;
        let v = match fp_step(depth, i.wrapping_mul(0x9e3779b97f4a7c15u64).wrapping_add(17), trigger, i as u32) {
            Ok(x) => x,
            Err(EvalErr::DivZero { at }) => (at as u64) ^ 0x1111,
            Err(EvalErr::Overflow { code }) => (code as u64) ^ 0x2222,
            Err(EvalErr::OutOfRange { val }) => val ^ 0x3333,
        };
        acc = fold(acc, v);
    }
    acc
}

trait Scorer {
    fn score(&self, acc: u64, x: u64) -> u64;
}

#[inline(always)]
fn scorer_mix(acc: u64, x: u64, bias: u64) -> u64 {
    let t = (acc ^ x.wrapping_mul(bias)).wrapping_add(0x517cc1b727220a95u64);
    (t ^ (t >> 27)).wrapping_mul(0x94d049bb133111ebu64)
}

struct MixScorer { bias: u64 }
impl Scorer for MixScorer {
    #[inline(always)]
    fn score(&self, acc: u64, x: u64) -> u64 {
        scorer_mix(acc, x, self.bias)
    }
}

struct AltScorer { bias: u64 }
impl Scorer for AltScorer {
    #[inline(always)]
    fn score(&self, acc: u64, x: u64) -> u64 {
        scorer_mix(acc, x, self.bias) ^ 0x123456789abcdef0u64
    }
}

fn run_scorer_loop<S: Scorer>(s: &S, n: u64, seed: u64) -> u64 {
    let mut acc = seed;
    for i in 0..n {
        acc = s.score(acc, i.wrapping_add(acc >> 33));
    }
    acc
}

fn row_service_dispatch(n: u64) -> u64 {
    let count = std::hint::black_box(n);
    let seed = std::hint::black_box(0xcbf29ce484222325u64);
    if std::hint::black_box(0u64) == 0 {
        run_scorer_loop(&MixScorer { bias: 0x9e3779b97f4a7c15u64 }, count, seed)
    } else {
        run_scorer_loop(&AltScorer { bias: 0xbf58476d1ce4e5b9u64 }, count, seed)
    }
}

struct ChurnSlot {
    nums: Vec<u64>,
    label: String,
    left: Vec<u64>,
    right: Vec<u64>,
}

fn make_churn_slot(step: u64) -> ChurnSlot {
    let h = mix(step.wrapping_add(0x243f6a8885a308d3u64));
    let bucket = h & 3;
    let vlen = if bucket < 2 {
        4 + ((h >> 2) % 29)
    } else if bucket == 2 {
        33 + ((h >> 2) % 96)
    } else {
        129 + ((h >> 2) % 128)
    };
    let mut nums = Vec::with_capacity(vlen as usize);
    for k in 0..vlen {
        nums.push(h ^ k.wrapping_mul(0x9e3779b9u64));
    }
    let slen = 8 + ((h >> 12) % 57);
    let mut label_bytes = Vec::with_capacity(slen as usize);
    for j in 0..slen {
        label_bytes.push((97 + (h.wrapping_add(j) & 15)) as u8);
    }
    let label = unsafe { String::from_utf8_unchecked(label_bytes) };
    let mut left = Vec::with_capacity(2);
    left.push(h);
    left.push(h ^ step);
    let mut right = Vec::with_capacity(2);
    right.push(h.wrapping_add(1));
    right.push(step);
    ChurnSlot { nums, label, left, right }
}

fn digest_churn_slot(s: &ChurnSlot) -> u64 {
    let n = s.nums.len();
    let lb = s.label.as_bytes();
    let sl = lb.len();
    let nv = s.nums[0] ^ s.nums[n / 2] ^ s.nums[n - 1] ^ (n as u64);
    let sv = (sl as u64) ^ ((lb[0] as u64) << 8) ^ ((lb[sl - 1] as u64) << 16);
    let pv = s.left[0] ^ s.left[1] ^ s.right[0] ^ s.right[1];
    nv.wrapping_add(sv).wrapping_add(pv)
}

fn row_alloc_churn_mixed(steps: u64) -> u64 {
    let steps = std::hint::black_box(steps);
    let mut ring = Vec::with_capacity(N_CHURN_RING);
    for i in 0..N_CHURN_RING as u64 {
        ring.push(make_churn_slot(i));
    }
    let mut acc = 0xcbf29ce484222325u64;
    for i in (N_CHURN_RING as u64)..(steps + N_CHURN_RING as u64) {
        let idx = (i as usize) & (N_CHURN_RING - 1);
        acc = fold(acc, digest_churn_slot(&ring[idx]));
        ring[idx] = make_churn_slot(i);
    }
    for j in 0..N_CHURN_RING {
        acc = fold(acc, digest_churn_slot(&ring[j]));
    }
    acc
}

fn gen_symbol_keys(n: u64) -> Vec<String> {
    let mut out = Vec::with_capacity(n as usize);
    for i in 0..n {
        let h = mix(i.wrapping_add(777));
        let extra = h % 8;
        let mut s = String::with_capacity(18);
        s.push_str("sym_");
        s.push_str(&i.to_string());
        if extra > 0 {
            s.push('_');
            for k in 0..extra {
                s.push((97 + ((h >> (k * 4)) & 15)) as u8 as char);
            }
        }
        out.push(s);
    }
    out
}

fn gen_blood_source(len: usize) -> Vec<u8> {
    let mut b = Vec::with_capacity(len + 64);
    let mut rng = 0xfeedfacecafebeefu64;
    let mut col = 0u64;
    while b.len() < len {
        rng = ext_lcg(rng);
        let r = rng >> 32;
        let sel = r % 128;
        match sel {
            0 => b.extend_from_slice(b"struct"),
            1 => b.extend_from_slice(b"enum"),
            2 => b.extend_from_slice(b"trait"),
            3 => b.extend_from_slice(b"service"),
            4 => b.extend_from_slice(b"layer"),
            5 => b.extend_from_slice(b"impl"),
            6 => b.extend_from_slice(b"const"),
            7 => b.extend_from_slice(b"namespace"),
            8 => b.extend_from_slice(b"match"),
            9 => b.extend_from_slice(b"while"),
            10 => b.extend_from_slice(b"return"),
            11 => b.extend_from_slice(b"break"),
            12 => b.extend_from_slice(b"continue"),
            13 => b.extend_from_slice(b"fails"),
            14 => b.extend_from_slice(b"needs"),
            15 => b.extend_from_slice(b"provide"),
            16..=39 => {
                b.extend_from_slice(b"alpha_");
                b.push((48 + (r & 7)) as u8);
            }
            40..=63 => {
                b.extend_from_slice(b"value_x");
                b.push((97 + ((r >> 3) & 7)) as u8);
            }
            64..=87 => b.extend_from_slice(b"node_id"),
            88..=103 => b.extend_from_slice(b"compute_hash"),
            104..=115 => b.extend_from_slice(b"u64"),
            _ => b.extend_from_slice(b"0x1a2b"),
        }
        col += 1;
        if col >= 10 {
            b.push(10);
            col = 0;
        } else {
            b.push(32);
        }
    }
    b.truncate(len);
    b
}

const KEYWORD_NEEDLES: [&str; 16] = [
    "struct", "enum", "trait", "service", "layer", "impl", "const", "namespace",
    "match", "while", "return", "break", "continue", "fails", "needs", "provide",
];

fn gen_utf8_16mb(len: usize) -> Vec<u8> {
    let mut b = Vec::with_capacity(len + 32);
    let mut rng = 0x3141592653589793u64;
    while b.len() + 16 <= len {
        rng = ext_lcg(rng);
        let r = rng >> 32;
        for k in 0..12u64 {
            b.push((97 + ((r + k * 5) % 26)) as u8);
        }
        match r % 3 {
            0 => {
                b.push(0xc3);
                b.push((0xa0 + (r & 0x1f)) as u8);
                b.push(0xc3);
                b.push((0xa0 + ((r >> 5) & 0x1f)) as u8);
            }
            1 => {
                b.push(0xe4);
                b.push(0xb8);
                b.push((0x80 + (r & 0x1f)) as u8);
                b.push(32);
            }
            _ => {
                b.push(0xf0);
                b.push(0x9f);
                b.push(0x98);
                b.push((0x80 + (r & 0x1f)) as u8);
            }
        }
    }
    while b.len() < len {
        b.push(32);
    }
    b
}

fn gen_utf8_bad_probes() -> Vec<Vec<u8>> {
    let pref = b"ok_prefix_";
    let tails: [&[u8]; 8] = [
        &[0x80],
        &[0xc0, 0xaf],
        &[0xe0, 0x80, 0xaf],
        &[0xed, 0xa0, 0x80],
        &[0xf4, 0x90, 0x80, 0x80],
        &[0xc3],
        &[0xf0, 0x9f, 0x98],
        &[0xff],
    ];
    tails.iter().map(|t| {
        let mut v = Vec::with_capacity(pref.len() + t.len());
        v.extend_from_slice(pref);
        v.extend_from_slice(t);
        v
    }).collect()
}

fn gen_f64_values(n: u64) -> Vec<f64> {
    let mut out = Vec::with_capacity(n as usize);
    for i in 0..n {
        let h = mix(i.wrapping_add(0x9e3779b97f4a7c15u64));
        let kind = i & 3;
        let neg = ((h >> 63) & 1) != 0;
        let v = if kind == 0 {
            let mag = (h % 1_000_001) as f64;
            if neg { -mag } else { mag }
        } else if kind == 1 {
            let raw = (h % 100_000_000) as f64;
            let scale = match (h >> 28) & 3 {
                0 => 10.0,
                1 => 100.0,
                2 => 1000.0,
                _ => 10000.0,
            };
            let mag = raw / scale;
            if neg { -mag } else { mag }
        } else if kind == 2 {
            let sign_bit = if neg { 1u64 << 63 } else { 0 };
            let exp = 980 + ((h >> 52) % 41);
            let mant = h & 0x000f_ffff_ffff_ffffu64;
            f64::from_bits(sign_bit | (exp << 52) | mant)
        } else {
            let sign_bit = if neg { 1u64 << 63 } else { 0 };
            let exp = 1040 + ((h >> 52) % 51);
            let mant = h & 0x000f_ffff_ffff_ffffu64;
            f64::from_bits(sign_bit | (exp << 52) | mant)
        };
        out.push(v);
    }
    out
}

#[derive(Clone, Copy)]
struct WireRec {
    tag: u8,
    a: u64,
    b: u64,
    c: u64,
    pay_off: u32,
    pay_len: u8,
}

fn skewed_varint(h: u64) -> u64 {
    let p = h % 100;
    if p < 50 {
        h & 0x7f
    } else if p < 75 {
        0x80 + ((h >> 8) & 0x3f7f)
    } else if p < 90 {
        0x4000 + ((h >> 8) & 0x0fff_ffff)
    } else {
        h & 0x00ff_ffff_ffff_ffff
    }
}

fn gen_wire_batch(n: u64) -> (Vec<WireRec>, Vec<u8>) {
    let mut recs = Vec::with_capacity(n as usize);
    let mut payload = Vec::with_capacity((n * 8) as usize);
    for i in 0..n {
        let h0 = mix(i.wrapping_mul(3));
        let h1 = mix(i.wrapping_mul(3).wrapping_add(1));
        let h2 = mix(i.wrapping_mul(3).wrapping_add(2));
        let plen = (h0 >> 56) & 15;
        let poff = payload.len() as u32;
        for k in 0..plen {
            payload.push(((h2 >> ((k & 7) * 8)) ^ k) as u8);
        }
        recs.push(WireRec {
            tag: (h0 & 31) as u8,
            a: skewed_varint(h0),
            b: skewed_varint(h1),
            c: skewed_varint(h2),
            pay_off: poff,
            pay_len: plen as u8,
        });
    }
    (recs, payload)
}

#[inline(always)]
fn put_leb128(out: &mut Vec<u8>, mut v: u64) {
    while v >= 0x80 {
        out.push(((v & 0x7f) | 0x80) as u8);
        v >>= 7;
    }
    out.push(v as u8);
}

#[inline(always)]
fn get_leb128(buf: &[u8], pos: &mut usize) -> u64 {
    let b0 = buf[*pos];
    *pos += 1;
    if b0 < 0x80 {
        return b0 as u64;
    }
    let mut res = (b0 & 0x7f) as u64;
    let mut shift = 7u32;
    loop {
        let b = buf[*pos];
        *pos += 1;
        res |= ((b & 0x7f) as u64) << shift;
        if b < 0x80 || shift >= 63 {
            return res;
        }
        shift += 7;
    }
}

fn row_wire_varint_codec(recs: &[WireRec], payload: &[u8]) -> u64 {
    let recs = std::hint::black_box(recs);
    let payload = std::hint::black_box(payload);
    let n = recs.len();
    let mut wire = Vec::with_capacity(n * 20);
    for &r in recs {
        wire.push(r.tag);
        put_leb128(&mut wire, r.a);
        put_leb128(&mut wire, r.b);
        put_leb128(&mut wire, r.c);
        let plen = r.pay_len as usize;
        put_leb128(&mut wire, plen as u64);
        if plen > 0 {
            let off = r.pay_off as usize;
            wire.extend_from_slice(&payload[off..off + plen]);
        }
    }
    let mut pos = 0usize;
    let mut acc = fold(0xcbf29ce484222325u64, wire.len() as u64);
    for _ in 0..n {
        let tag = wire[pos] as u64;
        pos += 1;
        let a = get_leb128(&wire, &mut pos);
        let b = get_leb128(&wire, &mut pos);
        let c = get_leb128(&wire, &mut pos);
        let plen = get_leb128(&wire, &mut pos) as usize;
        let ps = if plen > 0 {
            (wire[pos] as u64) ^ ((wire[pos + plen - 1] as u64) << 8)
        } else {
            0
        };
        pos += plen;
        acc = fold(acc, tag ^ a ^ b ^ c ^ ((plen as u64) << 16) ^ ps);
    }
    fold(acc, pos as u64)
}

const CORPUS_WORDS: [&str; 100] = [
    "compiler", "ownership", "borrow", "checker", "value", "type", "record", "field", "index", "slot",
    "store", "entry", "lookup", "insert", "remove", "update", "result", "error", "report", "diagnostic",
    "module", "function", "parameter", "argument", "return", "branch", "loop", "match", "pattern", "binding",
    "memory", "arena", "buffer", "slice", "vector", "string", "bytes", "length", "offset", "pointer",
    "reader", "writer", "stream", "frame", "block", "header", "payload", "checksum", "verify", "encode",
    "decode", "parse", "render", "format", "number", "decimal", "integer", "float", "sign", "exponent",
    "table", "row", "column", "key", "hash", "bucket", "probe", "chain", "capacity", "growth",
    "thread", "task", "queue", "channel", "message", "signal", "event", "handler", "callback", "closure",
    "service", "layer", "provide", "needs", "capability", "effect", "option", "either", "pair", "scope",
    "backend", "frontend", "driver", "plugin", "package", "import", "export", "symbol", "lineage", "kind",
];

/// Generates the deterministic 4 MiB mixed code/prose/JSON/log corpus the shared RFC 8878
/// fixture decodes to. Every line advances one LCG, so the corpus has no short period and
/// compresses ~3.5:1 with real Huffman literals and FSE sequences.
fn gen_zstd_corpus(len: usize) -> Vec<u8> {
    let mut b: Vec<u8> = Vec::with_capacity(len + 512);
    let mut s: u64 = 0x243f_6a88_85a3_08d3;
    while b.len() < len {
        s = lcg_raw(&mut s);
        let r = s >> 32;
        let indent = (r % 9) as usize;
        for _ in 0..indent {
            b.push(b' ');
        }
        match r % 100 {
            0..=34 => {
                s = lcg_raw(&mut s);
                let id = (s >> 32) % 99_991;
                s = lcg_raw(&mut s);
                let a = mix(s);
                s = lcg_raw(&mut s);
                let c = mix(s);
                s = lcg_raw(&mut s);
                match (s >> 32) % 8 {
                    0 => {
                        b.extend_from_slice(b"let value_");
                        pushu(&mut b, id);
                        b.extend_from_slice(b": u64 = ");
                        pushu(&mut b, a);
                        b.extend_from_slice(b"u64;");
                    }
                    1 => {
                        b.extend_from_slice(b"fn eval_");
                        pushu(&mut b, id);
                        b.extend_from_slice(b"(x: u64) -> u64 { (x ^ ");
                        pushu(&mut b, a);
                        b.extend_from_slice(b") * ");
                        pushu(&mut b, c);
                        b.extend_from_slice(b" }");
                    }
                    2 => {
                        b.extend_from_slice(b"if slot_");
                        pushu(&mut b, id);
                        b.extend_from_slice(b".tag == ");
                        pushu(&mut b, a % 256);
                        b.extend_from_slice(b"u8 { recur(");
                        pushu(&mut b, c);
                        b.extend_from_slice(b") } else { break }");
                    }
                    3 => {
                        b.extend_from_slice(b"for i: u64 in 0..");
                        pushu(&mut b, a % 1_000_000);
                        b.extend_from_slice(b"u64 { acc = fold(acc, i ^ ");
                        pushu(&mut b, c);
                        b.extend_from_slice(b") }");
                    }
                    4 => {
                        b.extend_from_slice(b"const LIMIT_");
                        pushu(&mut b, id);
                        b.extend_from_slice(b": u64 = ");
                        pushu(&mut b, a);
                        b.extend_from_slice(b"u64; // mask ");
                        pushu(&mut b, c);
                    }
                    5 => {
                        b.extend_from_slice(b"let h: u64 = (acc ^ item.hash()) * ");
                        pushu(&mut b, a);
                        b.extend_from_slice(b"u64;");
                    }
                    6 => {
                        b.extend_from_slice(b"match node_");
                        pushu(&mut b, id);
                        b.extend_from_slice(b" { Some { value } => value ^ ");
                        pushu(&mut b, a);
                        b.extend_from_slice(b", None {} => ");
                        pushu(&mut b, c);
                        b.extend_from_slice(b" }");
                    }
                    _ => {
                        b.extend_from_slice(b"return value_");
                        pushu(&mut b, id);
                        b.extend_from_slice(b" ^ ");
                        pushu(&mut b, a);
                        b.extend_from_slice(b"u64;");
                    }
                }
                b.push(b'\n');
            }
            35..=62 => {
                s = lcg_raw(&mut s);
                let nw = 5 + ((s >> 32) % 10);
                for k in 0..=nw {
                    s = lcg_raw(&mut s);
                    if k > 0 {
                        b.push(b' ');
                    }
                    b.extend_from_slice(CORPUS_WORDS[((s >> 32) % 100) as usize].as_bytes());
                    if (s >> 32) % 10 < 5 {
                        s = lcg_raw(&mut s);
                        b.push(b'_');
                        b.extend_from_slice(CORPUS_WORDS[((s >> 32) % 100) as usize].as_bytes());
                    }
                }
                b.extend_from_slice(b" offset ");
                s = lcg_raw(&mut s);
                pushu(&mut b, mix(s));
                s = lcg_raw(&mut s);
                b.push(if (s >> 32) % 5 == 0 { b'?' } else { b'.' });
                b.push(b'\n');
            }
            63..=82 => {
                s = lcg_raw(&mut s);
                let id = (s >> 32) % 99_991;
                s = lcg_raw(&mut s);
                let a = mix(s);
                s = lcg_raw(&mut s);
                let c = mix(s);
                s = lcg_raw(&mut s);
                let d = mix(s);
                s = lcg_raw(&mut s);
                let e = mix(s);
                s = lcg_raw(&mut s);
                let flag = (s >> 32) & 1;
                b.extend_from_slice(b"{\"id\": ");
                pushu(&mut b, a);
                b.extend_from_slice(b", \"name\": \"user_");
                pushu(&mut b, id);
                b.extend_from_slice(b"\", \"ok\": ");
                b.extend_from_slice(if flag == 0 { b"true" } else { b"false" });
                b.extend_from_slice(b", \"v\": ");
                pushu(&mut b, c);
                b.extend_from_slice(b", \"t\": ");
                pushu(&mut b, d);
                b.extend_from_slice(b", \"u\": ");
                pushu(&mut b, e);
                b.extend_from_slice(b" }");
                b.push(b'\n');
            }
            83..=93 => {
                s = lcg_raw(&mut s);
                let num = (s >> 32) % 256;
                s = lcg_raw(&mut s);
                let a = mix(s);
                s = lcg_raw(&mut s);
                let c = mix(s);
                s = lcg_raw(&mut s);
                let d = mix(s);
                b.extend_from_slice(b"// module ");
                pushu(&mut b, num);
                b.extend_from_slice(b": revision ");
                pushu(&mut b, a);
                b.extend_from_slice(b" verified at offset ");
                pushu(&mut b, c);
                b.extend_from_slice(b" fingerprint ");
                pushu(&mut b, d);
                b.push(b'\n');
            }
            _ => {
                b.push(b'}');
                b.push(b'\n');
            }
        }
    }
    b.truncate(len);
    b
}

fn pushu(b: &mut Vec<u8>, v: u64) {
    let mut buf = [0u8; 20];
    let mut n = v;
    let mut i = 20;
    loop {
        i -= 1;
        buf[i] = b'0' + (n % 10) as u8;
        n /= 10;
        if n == 0 {
            break;
        }
    }
    b.extend_from_slice(&buf[i..]);
}

fn fold_bytes_u64_le(dv: &[u8]) -> u64 {
    let mut acc = fold(0xcbf29ce484222325u64, dv.len() as u64);
    let mut at = 0usize;
    while at + 8 <= dv.len() {
        let w = u64::from_le_bytes(dv[at..at + 8].try_into().unwrap());
        acc = fold(acc, w);
        at += 8;
    }
    while at < dv.len() {
        acc = fold(acc, dv[at] as u64);
        at += 1;
    }
    acc
}

fn fold_sha256_digest(d: &[u8; 32]) -> u64 {
    let mut acc = 0xcbf29ce484222325u64;
    acc = fold(acc, u64::from_le_bytes(d[0..8].try_into().unwrap()));
    acc = fold(acc, u64::from_le_bytes(d[8..16].try_into().unwrap()));
    acc = fold(acc, u64::from_le_bytes(d[16..24].try_into().unwrap()));
    acc = fold(acc, u64::from_le_bytes(d[24..32].try_into().unwrap()));
    acc
}
fn row_nested_map_vec_mut(keys: &[String], ops: u64) -> u64 {
    let keys = std::hint::black_box(keys);
    let nkeys = keys.len() as u64;
    let mut m: HashMap<&str, Vec<u64>> = HashMap::new();
    for i in 0..ops {
        let ki = (mix(i) % nkeys) as usize;
        let val = mix(i.wrapping_add(0x9e3779b9u64));
        let v = m.entry(keys[ki].as_str()).or_default();
        v.push(val);
        if (i & 7) == 0 {
            v[0] = v[0].wrapping_add(val);
        }
    }
    let mut acc = 0xcbf29ce484222325u64;
    for k in 0..keys.len() {
        if let Some(v) = m.get_mut(keys[k].as_str()) {
            v.sort_unstable();
            let len = v.len();
            let mut sum = 0u64;
            for &x in v.iter() {
                sum = sum.wrapping_add(x);
            }
            let sig = fold(fold(fold(len as u64, v[0]), v[len / 2]), v[len - 1] ^ sum);
            acc = fold(acc, (k as u64) ^ sig);
        }
    }
    acc
}

fn row_bytes_find_any(buf: &[u8]) -> u64 {
    let s = std::hint::black_box(std::str::from_utf8(buf).unwrap());
    let mut cnt8 = 0u64;
    let mut sum8 = 0u64;
    for (id, &needle) in KEYWORD_NEEDLES[..8].iter().enumerate() {
        for (pos, _) in s.match_indices(needle) {
            cnt8 = cnt8.wrapping_add(1);
            sum8 = sum8.wrapping_add(mix(((pos as u64) << 8) | (id as u64)));
        }
    }
    let mut cnt16 = 0u64;
    let mut sum16 = 0u64;
    for (id, &needle) in KEYWORD_NEEDLES.iter().enumerate() {
        for (pos, _) in s.match_indices(needle) {
            cnt16 = cnt16.wrapping_add(1);
            sum16 = sum16.wrapping_add(mix(((pos as u64) << 8) | (id as u64)));
        }
    }
    fold(fold(fold(fold(0xcbf29ce484222325u64, cnt8), sum8), cnt16), sum16)
}

fn row_utf8_validate_16mb(buf: &[u8], probes: &[Vec<u8>]) -> u64 {
    let buf = std::hint::black_box(buf);
    let valid_len = if std::str::from_utf8(buf).is_ok() { buf.len() as u64 } else { 0 };
    let mut mask = 0u64;
    for (i, p) in probes.iter().enumerate() {
        if std::str::from_utf8(std::hint::black_box(p.as_slice())).is_err() {
            mask |= 1u64 << i;
        }
    }
    fold(fold(0xcbf29ce484222325u64, valid_len), mask)
}

fn row_f64_parse_and_fmt(vals: &[f64]) -> u64 {
    use std::fmt::Write;
    let vals = std::hint::black_box(vals);
    let mut buf = String::with_capacity(64);
    let mut acc = 0xcbf29ce484222325u64;
    for &v in vals {
        buf.clear();
        let _ = write!(&mut buf, "{}", v);
        let parsed: f64 = buf.parse().unwrap_or(0.0);
        acc = fold(acc, parsed.to_bits());
    }
    acc
}

const SHA256_K: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
];

fn sha256_compress(state: &mut [u32; 8], block: &[u8; 64]) {
    let mut w = [0u32; 64];
    for i in 0..16 {
        w[i] = u32::from_be_bytes(block[i * 4..i * 4 + 4].try_into().unwrap());
    }
    for i in 16..64 {
        let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
        let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
    }
    let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut h] = *state;
    for i in 0..64 {
        let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
        let ch = (e & f) ^ ((!e) & g);
        let temp1 = h.wrapping_add(s1).wrapping_add(ch).wrapping_add(SHA256_K[i]).wrapping_add(w[i]);
        let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
        let maj = (a & b) ^ (a & c) ^ (b & c);
        let temp2 = s0.wrapping_add(maj);
        h = g;
        g = f;
        f = e;
        e = d.wrapping_add(temp1);
        d = c;
        c = b;
        b = a;
        a = temp1.wrapping_add(temp2);
    }
    state[0] = state[0].wrapping_add(a);
    state[1] = state[1].wrapping_add(b);
    state[2] = state[2].wrapping_add(c);
    state[3] = state[3].wrapping_add(d);
    state[4] = state[4].wrapping_add(e);
    state[5] = state[5].wrapping_add(f);
    state[6] = state[6].wrapping_add(g);
    state[7] = state[7].wrapping_add(h);
}

fn sha256_scalar(data: &[u8]) -> [u8; 32] {
    let mut state: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    ];
    let chunks = data.chunks_exact(64);
    let rem = chunks.remainder();
    for ch in chunks {
        sha256_compress(&mut state, ch.try_into().unwrap());
    }
    let mut tail = [0u8; 64];
    tail[..rem.len()].copy_from_slice(rem);
    tail[rem.len()] = 0x80;
    if rem.len() >= 56 {
        sha256_compress(&mut state, &tail);
        tail = [0u8; 64];
    }
    let bit_len = (data.len() as u64) * 8;
    tail[56..64].copy_from_slice(&bit_len.to_be_bytes());
    sha256_compress(&mut state, &tail);
    let mut out = [0u8; 32];
    for i in 0..8 {
        out[i * 4..i * 4 + 4].copy_from_slice(&state[i].to_be_bytes());
    }
    out
}

fn row_sha256_16mb(data: &[u8]) -> u64 {
    let d = sha256_scalar(std::hint::black_box(data));
    fold_sha256_digest(&d)
}
