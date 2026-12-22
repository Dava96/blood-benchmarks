#![deny(unsafe_op_in_unsafe_fn)]

use std::collections::HashMap;
use std::future::Future;
use std::io::{Cursor, Write};
use std::net::SocketAddr;
use std::pin::pin;
use std::process::ExitCode;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::task::Poll;
use std::time::Duration;

use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpStream;
use tokio::sync::{Notify, Semaphore};
use tokio::task::JoinSet;
use tokio::time::Instant;

mod sqlite_store {
    use std::ffi::{c_char, c_int, c_void, CStr};
    use std::ptr;

    #[repr(C)]
    struct Sqlite3 {
        _private: [u8; 0],
    }

    #[repr(C)]
    struct Sqlite3Stmt {
        _private: [u8; 0],
    }

    const SQLITE_OK: c_int = 0;
    const SQLITE_DONE: c_int = 101;
    const SQLITE_OPEN_READWRITE: c_int = 0x0000_0002;
    const SQLITE_OPEN_CREATE: c_int = 0x0000_0004;
    const SQLITE_OPEN_NOMUTEX: c_int = 0x0000_8000;

    type ExecCallback =
        Option<extern "C" fn(*mut c_void, c_int, *mut *mut c_char, *mut *mut c_char) -> c_int>;

    extern "C" {
        fn sqlite3_open_v2(
            filename: *const c_char,
            pp_db: *mut *mut Sqlite3,
            flags: c_int,
            z_vfs: *const c_char,
        ) -> c_int;
        fn sqlite3_close_v2(db: *mut Sqlite3) -> c_int;
        fn sqlite3_exec(
            db: *mut Sqlite3,
            sql: *const c_char,
            callback: ExecCallback,
            arg: *mut c_void,
            errmsg: *mut *mut c_char,
        ) -> c_int;
        fn sqlite3_free(ptr: *mut c_void);
        fn sqlite3_prepare_v2(
            db: *mut Sqlite3,
            z_sql: *const c_char,
            n_byte: c_int,
            pp_stmt: *mut *mut Sqlite3Stmt,
            pz_tail: *mut *const c_char,
        ) -> c_int;
        fn sqlite3_bind_int64(stmt: *mut Sqlite3Stmt, idx: c_int, val: i64) -> c_int;
        fn sqlite3_step(stmt: *mut Sqlite3Stmt) -> c_int;
        fn sqlite3_reset(stmt: *mut Sqlite3Stmt) -> c_int;
        fn sqlite3_finalize(stmt: *mut Sqlite3Stmt) -> c_int;
        fn sqlite3_errmsg(db: *mut Sqlite3) -> *const c_char;
    }

    pub struct SqliteStore {
        db: *mut Sqlite3,
        stmt_started: *mut Sqlite3Stmt,
        stmt_audit: *mut Sqlite3Stmt,
        stmt_done: *mut Sqlite3Stmt,
        stmt_cancelled: *mut Sqlite3Stmt,
        stmt_failed: *mut Sqlite3Stmt,
    }

    // SAFETY: Opened with SQLITE_OPEN_NOMUTEX and accessed exclusively behind a Mutex.
    unsafe impl Send for SqliteStore {}

    fn last_errmsg(db: *mut Sqlite3) -> String {
        if db.is_null() {
            return "out of memory".to_string();
        }
        // SAFETY: `db` is a valid non-null sqlite3 handle; SQLite returns a NUL-terminated string.
        unsafe {
            let p = sqlite3_errmsg(db);
            if p.is_null() {
                "unknown sqlite error".to_string()
            } else {
                CStr::from_ptr(p).to_string_lossy().into_owned()
            }
        }
    }

    fn prepare(db: *mut Sqlite3, sql: &[u8]) -> Result<*mut Sqlite3Stmt, String> {
        let mut stmt: *mut Sqlite3Stmt = ptr::null_mut();
        // SAFETY: `db` is valid and `sql` is NUL-terminated.
        let rc = unsafe {
            sqlite3_prepare_v2(
                db,
                sql.as_ptr().cast::<c_char>(),
                -1,
                &mut stmt,
                ptr::null_mut(),
            )
        };
        if rc != SQLITE_OK {
            Err(format!("sqlite3_prepare_v2 failed ({rc}): {}", last_errmsg(db)))
        } else {
            Ok(stmt)
        }
    }

    impl SqliteStore {
        pub fn open_memory() -> Result<Self, String> {
            let mut db: *mut Sqlite3 = ptr::null_mut();
            let flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX;
            // SAFETY: `b":memory:\0"` is a valid NUL-terminated C string.
            let rc = unsafe {
                sqlite3_open_v2(
                    b":memory:\0".as_ptr().cast::<c_char>(),
                    &mut db,
                    flags,
                    ptr::null(),
                )
            };
            if rc != SQLITE_OK {
                let msg = last_errmsg(db);
                if !db.is_null() {
                    // SAFETY: `db` was allocated by sqlite3_open_v2.
                    unsafe {
                        sqlite3_close_v2(db);
                    }
                }
                return Err(format!("sqlite3_open_v2 failed ({rc}): {msg}"));
            }

            let mut store = Self {
                db,
                stmt_started: ptr::null_mut(),
                stmt_audit: ptr::null_mut(),
                stmt_done: ptr::null_mut(),
                stmt_cancelled: ptr::null_mut(),
                stmt_failed: ptr::null_mut(),
            };

            let schema = b"CREATE TABLE wf(id INTEGER PRIMARY KEY, state TEXT NOT NULL);\
                           CREATE TABLE audit(id INTEGER PRIMARY KEY, note TEXT NOT NULL);\0";
            let mut errmsg: *mut c_char = ptr::null_mut();
            // SAFETY: `store.db` is valid and `schema` is NUL-terminated.
            let rc = unsafe {
                sqlite3_exec(
                    store.db,
                    schema.as_ptr().cast::<c_char>(),
                    None,
                    ptr::null_mut(),
                    &mut errmsg,
                )
            };
            if rc != SQLITE_OK {
                let msg = if errmsg.is_null() {
                    last_errmsg(store.db)
                } else {
                    // SAFETY: `errmsg` was allocated by sqlite3_exec as NUL-terminated string.
                    unsafe {
                        let s = CStr::from_ptr(errmsg).to_string_lossy().into_owned();
                        sqlite3_free(errmsg.cast::<c_void>());
                        s
                    }
                };
                return Err(format!("sqlite3_exec schema failed ({rc}): {msg}"));
            }

            store.stmt_started = prepare(
                store.db,
                b"INSERT INTO wf(id, state) VALUES (?, 'started')\0",
            )?;
            store.stmt_audit = prepare(
                store.db,
                b"INSERT INTO audit(id, note) VALUES (?, 'even')\0",
            )?;
            store.stmt_done = prepare(store.db, b"UPDATE wf SET state='done' WHERE id=?\0")?;
            store.stmt_cancelled =
                prepare(store.db, b"UPDATE wf SET state='cancelled' WHERE id=?\0")?;
            store.stmt_failed =
                prepare(store.db, b"UPDATE wf SET state='failed' WHERE id=?\0")?;
            Ok(store)
        }

        #[inline]
        fn exec_id(stmt: *mut Sqlite3Stmt, id: u64) -> bool {
            // SAFETY: `stmt` is owned by `self` and accessed under exclusive `&mut self`.
            unsafe {
                if sqlite3_bind_int64(stmt, 1, id as i64) != SQLITE_OK {
                    let _ = sqlite3_reset(stmt);
                    return false;
                }
                let rc = sqlite3_step(stmt);
                let reset_rc = sqlite3_reset(stmt);
                rc == SQLITE_DONE && reset_rc == SQLITE_OK
            }
        }

        #[inline]
        pub fn insert_started(&mut self, id: u64) -> bool {
            Self::exec_id(self.stmt_started, id)
        }

        #[inline]
        pub fn insert_audit(&mut self, id: u64) -> bool {
            Self::exec_id(self.stmt_audit, id)
        }

        #[inline]
        pub fn update_done(&mut self, id: u64) -> bool {
            Self::exec_id(self.stmt_done, id)
        }

        #[inline]
        pub fn update_cancelled(&mut self, id: u64) -> bool {
            Self::exec_id(self.stmt_cancelled, id)
        }

        #[inline]
        pub fn update_failed(&mut self, id: u64) -> bool {
            Self::exec_id(self.stmt_failed, id)
        }
    }

    impl Drop for SqliteStore {
        fn drop(&mut self) {
            // SAFETY: Each statement belongs to `self.db` (null pointers are no-ops in SQLite).
            unsafe {
                for stmt in [
                    self.stmt_started,
                    self.stmt_audit,
                    self.stmt_done,
                    self.stmt_cancelled,
                    self.stmt_failed,
                ] {
                    if !stmt.is_null() {
                        sqlite3_finalize(stmt);
                    }
                }
                if !self.db.is_null() {
                    sqlite3_close_v2(self.db);
                }
            }
        }
    }
}

use sqlite_store::SqliteStore;

const STATE_STARTED: u8 = 1;
const STATE_DONE: u8 = 2;
const STATE_CANCELLED: u8 = 3;
const STATE_FAILED: u8 = 4;

struct MapStore {
    wf: HashMap<u64, u8>,
    audit: HashMap<u64, u8>,
}

impl MapStore {
    fn new() -> Self {
        Self {
            wf: HashMap::new(),
            audit: HashMap::new(),
        }
    }
}

enum StoreInner {
    Map(MapStore),
    Sqlite(SqliteStore),
}

struct Store {
    inner: Mutex<StoreInner>,
}

impl Store {
    fn open(kind: StoreKind) -> Result<Self, String> {
        let inner = match kind {
            StoreKind::Map => StoreInner::Map(MapStore::new()),
            StoreKind::Sqlite => StoreInner::Sqlite(SqliteStore::open_memory()?),
        };
        Ok(Self {
            inner: Mutex::new(inner),
        })
    }

    fn insert_started(&self, id: u64) -> bool {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        match &mut *g {
            StoreInner::Map(m) => {
                m.wf.insert(id, STATE_STARTED);
                true
            }
            StoreInner::Sqlite(s) => s.insert_started(id),
        }
    }

    fn insert_audit(&self, id: u64) -> bool {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        match &mut *g {
            StoreInner::Map(m) => {
                m.audit.insert(id, 1);
                true
            }
            StoreInner::Sqlite(s) => s.insert_audit(id),
        }
    }

    fn update_done(&self, id: u64) -> bool {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        match &mut *g {
            StoreInner::Map(m) => {
                m.wf.insert(id, STATE_DONE);
                true
            }
            StoreInner::Sqlite(s) => s.update_done(id),
        }
    }

    fn update_cancelled(&self, id: u64) -> bool {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        match &mut *g {
            StoreInner::Map(m) => {
                m.wf.insert(id, STATE_CANCELLED);
                true
            }
            StoreInner::Sqlite(s) => s.update_cancelled(id),
        }
    }

    fn update_failed(&self, id: u64) -> bool {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        match &mut *g {
            StoreInner::Map(m) => {
                m.wf.insert(id, STATE_FAILED);
                true
            }
            StoreInner::Sqlite(s) => s.update_failed(id),
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum StoreKind {
    Map,
    Sqlite,
}

impl StoreKind {
    fn as_str(self) -> &'static str {
        match self {
            StoreKind::Map => "map",
            StoreKind::Sqlite => "sqlite",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum RtKind {
    Current,
    Multi,
}

struct Config {
    port: u16,
    shards: u64,
    count: u64,
    store: StoreKind,
    sleep_ms: u64,
    retry_ms: u64,
    cancel_at_ms: u64,
    concurrency: usize,
    rt: RtKind,
    impl_name: String,
}

fn parse_args() -> Result<Config, String> {
    let mut port: u16 = 18080;
    let mut shards: u64 = 4;
    let mut count: u64 = 10000;
    let mut store = StoreKind::Map;
    let mut sleep_ms: u64 = 10;
    let mut retry_ms: u64 = 5;
    let mut cancel_at_ms: u64 = 0;
    let mut concurrency: usize = 0;
    let mut rt = RtKind::Current;
    let mut impl_override: Option<String> = None;

    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        let (key, val) = if let Some((k, v)) = arg.split_once('=') {
            (k.to_string(), v.to_string())
        } else {
            let v = args
                .next()
                .ok_or_else(|| format!("missing value for {arg}"))?;
            (arg, v)
        };
        match key.as_str() {
            "--port" => port = val.parse().map_err(|_| format!("invalid --port: {val}"))?,
            "--shards" => shards = val.parse().map_err(|_| format!("invalid --shards: {val}"))?,
            "--count" => count = val.parse().map_err(|_| format!("invalid --count: {val}"))?,
            "--store" => {
                store = match val.as_str() {
                    "map" => StoreKind::Map,
                    "sqlite" => StoreKind::Sqlite,
                    _ => return Err(format!("invalid --store: {val} (expected map|sqlite)")),
                };
            }
            "--sleep-ms" => {
                sleep_ms = val
                    .parse()
                    .map_err(|_| format!("invalid --sleep-ms: {val}"))?
            }
            "--retry-ms" => {
                retry_ms = val
                    .parse()
                    .map_err(|_| format!("invalid --retry-ms: {val}"))?
            }
            "--cancel-at-ms" => {
                cancel_at_ms = val
                    .parse()
                    .map_err(|_| format!("invalid --cancel-at-ms: {val}"))?
            }
            "--concurrency" => {
                concurrency = val
                    .parse()
                    .map_err(|_| format!("invalid --concurrency: {val}"))?
            }
            "--rt" => {
                rt = match val.as_str() {
                    "current" => RtKind::Current,
                    "multi" => RtKind::Multi,
                    _ => return Err(format!("invalid --rt: {val} (expected current|multi)")),
                };
            }
            "--impl" => impl_override = Some(val),
            other => return Err(format!("unknown flag: {other}")),
        }
    }

    if shards == 0 {
        return Err("--shards must be >= 1".to_string());
    }

    let impl_name = impl_override.unwrap_or_else(|| match rt {
        RtKind::Current => "rust-tokio-1t".to_string(),
        RtKind::Multi => "rust-tokio-mt".to_string(),
    });

    Ok(Config {
        port,
        shards,
        count,
        store,
        sleep_ms,
        retry_ms,
        cancel_at_ms,
        concurrency,
        rt,
        impl_name,
    })
}

struct CancelToken {
    flag: AtomicBool,
    fire_ns: AtomicU64,
    notify: Notify,
}

impl CancelToken {
    fn new() -> Self {
        Self {
            flag: AtomicBool::new(false),
            fire_ns: AtomicU64::new(0),
            notify: Notify::new(),
        }
    }

    #[inline]
    fn is_cancelled(&self) -> bool {
        self.flag.load(Ordering::Acquire)
    }

    fn cancel(&self, t0: Instant, peak_rss: &AtomicU64) {
        if self.fire_ns.load(Ordering::Relaxed) != 0 {
            return;
        }
        sample_rss_max(peak_rss);
        let now_ns = (t0.elapsed().as_nanos() as u64).max(1);
        if self
            .fire_ns
            .compare_exchange(0, now_ns, Ordering::SeqCst, Ordering::Relaxed)
            .is_ok()
        {
            self.flag.store(true, Ordering::SeqCst);
            self.notify.notify_waiters();
        }
    }

    fn fire_ns(&self) -> u64 {
        self.fire_ns.load(Ordering::Acquire)
    }

    async fn cancelled(&self) {
        if self.flag.load(Ordering::Acquire) {
            return;
        }
        let mut notified = pin!(self.notify.notified());
        notified.as_mut().enable();
        if self.flag.load(Ordering::SeqCst) {
            return;
        }
        notified.await;
    }
}

enum Either<A, B> {
    Left(A),
    Right(B),
}

async fn race_cancel<A, F>(fut: F, cancel: &CancelToken) -> Either<A, ()>
where
    F: Future<Output = A>,
{
    let mut fut = pin!(fut);
    let mut can = pin!(cancel.cancelled());
    std::future::poll_fn(|cx| {
        if let Poll::Ready(()) = can.as_mut().poll(cx) {
            return Poll::Ready(Either::Right(()));
        }
        if let Poll::Ready(v) = fut.as_mut().poll(cx) {
            return Poll::Ready(Either::Left(v));
        }
        Poll::Pending
    })
    .await
}

struct Ledger {
    committed: u64,
    checksum: u64,
}

struct Context {
    port: u16,
    shards: u64,
    count: u64,
    sleep_ms: u64,
    retry_ms: u64,
    store: Store,
    ledger: Mutex<Ledger>,
    sem: Option<Semaphore>,
    cancel: Option<CancelToken>,
    started: AtomicU64,
    completed: AtomicU64,
    cleaned_up: AtomicU64,
    failed: AtomicU64,
    retries: AtomicU64,
    branches: AtomicU64,
    waiting: AtomicU64,
    peak_waiting: AtomicU64,
    peak_rss_kib: AtomicU64,
}

#[inline]
fn atomic_max(target: &AtomicU64, val: u64) {
    let mut prev = target.load(Ordering::Relaxed);
    while val > prev {
        match target.compare_exchange_weak(prev, val, Ordering::AcqRel, Ordering::Relaxed) {
            Ok(_) => break,
            Err(cur) => prev = cur,
        }
    }
}

#[inline]
fn mix64(x: u64) -> u64 {
    let mut z = x.wrapping_add(0x9e37_79b9_7f4a_7c15);
    z = (z ^ (z >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
    z = (z ^ (z >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
    z ^ (z >> 31)
}

fn read_proc_status_kib(key: &str) -> u64 {
    let Ok(raw) = std::fs::read_to_string("/proc/self/status") else {
        return 0;
    };
    for line in raw.lines() {
        if let Some(rest) = line.strip_prefix(key) {
            if let Some(num) = rest.split_whitespace().next() {
                return num.parse::<u64>().unwrap_or(0);
            }
        }
    }
    0
}

fn read_vm_rss_kib() -> u64 {
    read_proc_status_kib("VmRSS:")
}

fn read_vm_hwm_kib() -> u64 {
    read_proc_status_kib("VmHWM:")
}

fn sample_rss_max(peak: &AtomicU64) {
    let cur = read_vm_rss_kib();
    if cur > 0 {
        atomic_max(peak, cur);
    }
}

fn find_head_end(data: &[u8]) -> Option<usize> {
    data.windows(4)
        .position(|w| w == b"\r\n\r\n")
        .map(|p| p + 4)
}

fn parse_status_code(head: &[u8]) -> Option<u16> {
    if head.len() < 12 || !head.starts_with(b"HTTP/1.") || head[8] != b' ' {
        return None;
    }
    let d0 = head[9].checked_sub(b'0')?;
    let d1 = head[10].checked_sub(b'0')?;
    let d2 = head[11].checked_sub(b'0')?;
    if d0 > 9 || d1 > 9 || d2 > 9 {
        return None;
    }
    Some((d0 as u16) * 100 + (d1 as u16) * 10 + (d2 as u16))
}

fn parse_content_length(head: &[u8]) -> Option<usize> {
    let mut i = head.windows(2).position(|w| w == b"\r\n")? + 2;
    while i < head.len() {
        let rest = &head[i..];
        let line_len = rest.windows(2).position(|w| w == b"\r\n")?;
        if line_len == 0 {
            break;
        }
        let line = &rest[..line_len];
        if let Some(colon) = line.iter().position(|&b| b == b':') {
            if line[..colon].eq_ignore_ascii_case(b"content-length") {
                let val = std::str::from_utf8(&line[colon + 1..]).ok()?.trim();
                return val.parse::<usize>().ok();
            }
        }
        i += line_len + 2;
    }
    None
}

enum HttpOutcome {
    Ok,
    Retry503,
    Failed,
}

async fn http_get_once(addr: SocketAddr, octet: u8, id: u64) -> HttpOutcome {
    let Ok(mut stream) = TcpStream::connect(addr).await else {
        return HttpOutcome::Failed;
    };

    let mut req_buf = [0u8; 128];
    let req_len = {
        let mut cursor = Cursor::new(&mut req_buf[..]);
        if write!(
            cursor,
            "GET /wf/{id} HTTP/1.1\r\nHost: 127.0.0.{octet}\r\nConnection: close\r\n\r\n"
        )
        .is_err()
        {
            return HttpOutcome::Failed;
        }
        cursor.position() as usize
    };

    if stream.write_all(&req_buf[..req_len]).await.is_err() {
        return HttpOutcome::Failed;
    }

    const MAX_RESP: usize = 64 * 1024;
    let mut stack_buf = [0u8; 512];
    let mut heap_buf: Option<Vec<u8>> = None;
    let mut len: usize = 0;
    let mut head_end: Option<usize> = None;
    let mut content_length: Option<usize> = None;

    loop {
        if let (Some(hend), Some(cl)) = (head_end, content_length) {
            if len >= hend.saturating_add(cl) {
                break;
            }
        }

        let n = if let Some(ref mut v) = heap_buf {
            if v.len() >= MAX_RESP {
                return HttpOutcome::Failed;
            }
            let old = v.len();
            v.resize((old + 512).min(MAX_RESP), 0);
            match stream.read(&mut v[old..]).await {
                Ok(n) => {
                    v.truncate(old + n);
                    len = v.len();
                    n
                }
                Err(_) => return HttpOutcome::Failed,
            }
        } else {
            if len == stack_buf.len() {
                let mut v = Vec::with_capacity(1024);
                v.extend_from_slice(&stack_buf[..len]);
                heap_buf = Some(v);
                continue;
            }
            match stream.read(&mut stack_buf[len..]).await {
                Ok(n) => {
                    len += n;
                    n
                }
                Err(_) => return HttpOutcome::Failed,
            }
        };

        if head_end.is_none() {
            let slice: &[u8] = match heap_buf {
                Some(ref v) => v.as_slice(),
                None => &stack_buf[..len],
            };
            if let Some(hend) = find_head_end(slice) {
                head_end = Some(hend);
                content_length = parse_content_length(&slice[..hend]);
            }
        }

        if n == 0 {
            break;
        }
    }

    let slice: &[u8] = match heap_buf {
        Some(ref v) => v.as_slice(),
        None => &stack_buf[..len],
    };

    let Some(hend) = head_end else {
        return HttpOutcome::Failed;
    };
    let Some(status) = parse_status_code(&slice[..hend]) else {
        return HttpOutcome::Failed;
    };
    let body = match content_length {
        Some(cl) => {
            if slice.len() < hend.saturating_add(cl) {
                return HttpOutcome::Failed;
            }
            &slice[hend..hend + cl]
        }
        None => &slice[hend..],
    };

    match status {
        200 if body == b"ok" => HttpOutcome::Ok,
        503 => HttpOutcome::Retry503,
        _ => HttpOutcome::Failed,
    }
}

async fn run_async_steps(id: u64, ctx: &Context) -> Option<u64> {
    if ctx.sleep_ms > 0 {
        tokio::time::sleep(Duration::from_millis(ctx.sleep_ms)).await;
    }

    let octet = 1u8 + ((id % ctx.shards) % 250) as u8;
    let addr = SocketAddr::from(([127, 0, 0, octet], ctx.port));

    let mut attempts = 0u64;
    loop {
        attempts += 1;
        let outcome = if let Some(ref sem) = ctx.sem {
            let Ok(_permit) = sem.acquire().await else {
                return None;
            };
            http_get_once(addr, octet, id).await
        } else {
            http_get_once(addr, octet, id).await
        };

        match outcome {
            HttpOutcome::Ok => return Some(attempts),
            HttpOutcome::Retry503 if attempts < 3 => {
                ctx.retries.fetch_add(1, Ordering::Relaxed);
                if ctx.retry_ms > 0 {
                    tokio::time::sleep(Duration::from_millis(ctx.retry_ms)).await;
                }
            }
            HttpOutcome::Retry503 | HttpOutcome::Failed => return None,
        }
    }
}

fn finish_cancelled(id: u64, ctx: &Context) {
    if ctx.store.update_cancelled(id) {
        ctx.cleaned_up.fetch_add(1, Ordering::Relaxed);
    } else {
        ctx.failed.fetch_add(1, Ordering::Relaxed);
    }
    ctx.waiting.fetch_sub(1, Ordering::AcqRel);
}

fn finish_failed(id: u64, ctx: &Context) {
    let _ = ctx.store.update_failed(id);
    ctx.failed.fetch_add(1, Ordering::Relaxed);
    ctx.waiting.fetch_sub(1, Ordering::AcqRel);
}

async fn run_workflow(id: u64, ctx: Arc<Context>) {
    if let Some(ref cancel) = ctx.cancel {
        if cancel.is_cancelled() {
            return;
        }
    }

    // Step 1: persist started, bump counters.
    if !ctx.store.insert_started(id) {
        ctx.failed.fetch_add(1, Ordering::Relaxed);
        return;
    }
    let s_idx = ctx.started.fetch_add(1, Ordering::Relaxed) + 1;
    let cur_w = ctx.waiting.fetch_add(1, Ordering::AcqRel) + 1;
    atomic_max(&ctx.peak_waiting, cur_w);
    if s_idx == ctx.count {
        sample_rss_max(&ctx.peak_rss_kib);
    }

    // Steps 2 & 3: sleep + HTTP GET (with 503 retry), cancellable.
    let attempts_opt = if let Some(ref cancel) = ctx.cancel {
        match race_cancel(run_async_steps(id, &ctx), cancel).await {
            Either::Left(res) => {
                if cancel.is_cancelled() {
                    finish_cancelled(id, &ctx);
                    return;
                }
                res
            }
            Either::Right(()) => {
                finish_cancelled(id, &ctx);
                return;
            }
        }
    } else {
        run_async_steps(id, &ctx).await
    };

    let Some(attempts) = attempts_opt else {
        finish_failed(id, &ctx);
        return;
    };

    // Step 4: branch audit insert for even ids.
    if id % 2 == 0 {
        if !ctx.store.insert_audit(id) {
            finish_failed(id, &ctx);
            return;
        }
        ctx.branches.fetch_add(1, Ordering::Relaxed);
    }

    // Step 5: mark done and commit to mutex-guarded ledger.
    if !ctx.store.update_done(id) {
        finish_failed(id, &ctx);
        return;
    }
    let tag = mix64(id ^ mix64(attempts));
    {
        let mut ledger = ctx.ledger.lock().unwrap_or_else(|e| e.into_inner());
        ledger.committed += 1;
        ledger.checksum = ledger.checksum.wrapping_add(tag);
    }
    ctx.completed.fetch_add(1, Ordering::Relaxed);
    ctx.waiting.fetch_sub(1, Ordering::AcqRel);
}

fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for c in s.chars() {
        match c {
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

async fn run(cfg: Config) -> Result<bool, String> {
    let rss0_kib = read_vm_rss_kib();
    let store = Store::open(cfg.store)?;

    let cancel_enabled = cfg.cancel_at_ms > 0;
    let ctx = Arc::new(Context {
        port: cfg.port,
        shards: cfg.shards,
        count: cfg.count,
        sleep_ms: cfg.sleep_ms,
        retry_ms: cfg.retry_ms,
        store,
        ledger: Mutex::new(Ledger {
            committed: 0,
            checksum: 0,
        }),
        sem: if cfg.concurrency > 0 {
            Some(Semaphore::new(cfg.concurrency))
        } else {
            None
        },
        cancel: if cancel_enabled {
            Some(CancelToken::new())
        } else {
            None
        },
        started: AtomicU64::new(0),
        completed: AtomicU64::new(0),
        cleaned_up: AtomicU64::new(0),
        failed: AtomicU64::new(0),
        retries: AtomicU64::new(0),
        branches: AtomicU64::new(0),
        waiting: AtomicU64::new(0),
        peak_waiting: AtomicU64::new(0),
        peak_rss_kib: AtomicU64::new(rss0_kib),
    });

    let t0 = Instant::now();
    let cancel_deadline = if cancel_enabled {
        Some(t0 + Duration::from_millis(cfg.cancel_at_ms))
    } else {
        None
    };

    let cancel_handle = if let Some(deadline) = cancel_deadline {
        let c = Arc::clone(&ctx);
        Some(tokio::spawn(async move {
            tokio::time::sleep_until(deadline).await;
            if let Some(ref cancel) = c.cancel {
                cancel.cancel(t0, &c.peak_rss_kib);
            }
        }))
    } else {
        None
    };

    let mut set = JoinSet::new();
    for id in 0..cfg.count {
        if let Some(ref cancel) = ctx.cancel {
            if cancel.is_cancelled() {
                break;
            }
            if let Some(deadline) = cancel_deadline {
                if Instant::now() >= deadline {
                    cancel.cancel(t0, &ctx.peak_rss_kib);
                    break;
                }
            }
        }
        set.spawn(run_workflow(id, Arc::clone(&ctx)));
    }
    sample_rss_max(&ctx.peak_rss_kib);

    while let Some(res) = set.join_next().await {
        if res.is_err() {
            ctx.failed.fetch_add(1, Ordering::Relaxed);
        }
    }
    let all_done_ns = t0.elapsed().as_nanos() as u64;

    if let Some(h) = cancel_handle {
        h.abort();
    }

    sample_rss_max(&ctx.peak_rss_kib);

    let wall_ms = all_done_ns / 1_000_000;
    let started = ctx.started.load(Ordering::Acquire);
    let completed = ctx.completed.load(Ordering::Acquire);
    let cleaned_up = ctx.cleaned_up.load(Ordering::Acquire);
    let failed = ctx.failed.load(Ordering::Acquire);
    let retries = ctx.retries.load(Ordering::Acquire);
    let branches = ctx.branches.load(Ordering::Acquire);
    let peak_waiting = ctx.peak_waiting.load(Ordering::Acquire);
    let peak_rss_kib = ctx.peak_rss_kib.load(Ordering::Acquire);
    let rss_delta_kib = peak_rss_kib.saturating_sub(rss0_kib);
    let rss_kib = read_vm_hwm_kib();
    let (committed, checksum) = {
        let ledger = ctx.ledger.lock().unwrap_or_else(|e| e.into_inner());
        (ledger.committed, ledger.checksum)
    };
    let (cancel_delay_us, cancel_from_deadline_us) = if let Some(ref cancel) = ctx.cancel {
        let fire_ns = cancel.fire_ns();
        if fire_ns > 0 {
            let sched_ns = cfg.cancel_at_ms.saturating_mul(1_000_000);
            (
                all_done_ns.saturating_sub(fire_ns) / 1000,
                all_done_ns.saturating_sub(sched_ns) / 1000,
            )
        } else {
            (0, 0)
        }
    } else {
        (0, 0)
    };

    println!(
        "{{\"suite\":\"workflows\",\"impl\":\"{}\",\"store\":\"{}\",\"count\":{},\"started\":{},\"completed\":{},\"cleaned_up\":{},\"failed\":{},\"retries\":{},\"branches\":{},\"peak_waiting\":{},\"wall_ms\":{},\"cancel_delay_us\":{},\"cancel_from_deadline_us\":{},\"rss_delta_kib\":{},\"rss_kib\":{},\"checksum\":{}}}",
        json_escape(&cfg.impl_name),
        cfg.store.as_str(),
        cfg.count,
        started,
        completed,
        cleaned_up,
        failed,
        retries,
        branches,
        peak_waiting,
        wall_ms,
        cancel_delay_us,
        cancel_from_deadline_us,
        rss_delta_kib,
        rss_kib,
        checksum
    );

    let ok = failed == 0
        && committed == completed
        && if cfg.cancel_at_ms == 0 {
            completed == cfg.count
        } else {
            completed.saturating_add(cleaned_up) == started
        };
    Ok(ok)
}

fn main() -> ExitCode {
    let cfg = match parse_args() {
        Ok(c) => c,
        Err(e) => {
            eprintln!("error: {e}");
            return ExitCode::from(2);
        }
    };

    let rt = match cfg.rt {
        RtKind::Current => tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build(),
        RtKind::Multi => tokio::runtime::Builder::new_multi_thread()
            .worker_threads(8)
            .enable_all()
            .build(),
    };

    let rt = match rt {
        Ok(r) => r,
        Err(e) => {
            eprintln!("error: failed to build tokio runtime: {e}");
            return ExitCode::from(1);
        }
    };

    match rt.block_on(run(cfg)) {
        Ok(true) => ExitCode::SUCCESS,
        Ok(false) => ExitCode::from(1),
        Err(e) => {
            eprintln!("error: {e}");
            ExitCode::from(1)
        }
    }
}