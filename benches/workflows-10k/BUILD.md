# `workflows-10k` — 10,000 Concurrent Multi-Step Workflows

Runs 10,000 concurrent multi-step workflows across **15 arms** (7 one-core, 8 four-core) and **2 stores** (`--store map` and `--store sqlite`), backed by a shared neutral `c-epoll` delay+503 HTTP server. Each workflow executes:

1. `INSERT INTO wf(id, state) VALUES (?, 'started')`
2. Sleep (`10 ms` for completion workloads; `500 ms` for cancellation workloads), scheduled relative to each workflow's own insertion timestamp in all four languages.
3. HTTP/1.1 `GET http://127.0.0.{1..4}:<port>/wf/<id>` against the neutral delay server (`5 ms` delay, or `50 ms` on cancel). The server returns deterministic `503 Service Unavailable` on the first attempt for every `id % 10 == 0` (1,000 retries); clients back off by `retry-ms` and retry up to 3 attempts.
4. Conditional branch: if `id % 2 == 0`, `INSERT INTO audit(id, note) VALUES (?, 'even')` (5,000 rows).
5. Commit a 64-bit order-independent ledger checksum (`wrapping_add(mix64(id ^ mix64(attempts)))`) under a mutex and run `UPDATE wf SET state='done' WHERE id=?`.

On cancellation workloads (`--cancel-at-ms 150`), cancellation fires at 150 ms and every started workflow must either finish normally or run cleanup (`UPDATE wf SET state='cancelled' WHERE id=?`), satisfying `completed + cleaned_up == started` and `failed == 0`. Both aligned latency metrics are emitted by all four languages:

- **`cancel_delay_us`:** actual monotonic cancel dispatch (`now_ns()` recorded via first-writer atomic CAS when first triggered in Blood/C, or right before `cancel()` in Blood `tasks`, Go, and Rust) until all cleanup completes **and** all worker shards, pthreads, goroutines, or spawned tasks have finished and joined.
- **`cancel_from_deadline_us`:** scheduled deadline (`t0 + cancel_at_ms`) to that same post-join completion timestamp (clamped `>= 0`, `0` when `cancel_at_ms == 0`), capturing end-to-end deadline-to-done latency including timer wake jitter.

## Source pin & dependencies

The Blood driver lives directly in `blood/` (`package.blood`, `src/main.blood`, entry `bench.wf.main`, zero `unsafe`). Per `AGENTS.md` rule 10, `std` and `pkg/*` are not duplicated here; they are exported directly from `anomalyco/blood` at exact pinned commit **`eb253428cc8e7a235a23489dd9d0a4cc4226c110`** (zero source drift):

- `std` (includes PR #9199: Linux `SOCK_NONBLOCK` connect, single-slice `send(2)`, 512-event epoll batch)
- `pkg/bsqlite` (pure-Blood, zero-`unsafe` SQLite 3 engine; includes PR #8868 fast `UPDATE` literals + stable `main_epoch` and PR #9262 lossless `open_memory` `keep_main` commit optimizations: `LeafCache` restamp, inline 12-byte page-1 header patch, lazy `memory_dirty` write-back, and `proven_changed`)
- `pkg/http` and its transitive dependencies `pkg/schedule`, `pkg/tls`, `pkg/tlsio`, `pkg/verify`

The Blood state-machine driver (`blood/src/main.blood`) matches `c-epoll` with four small paths (zero `unsafe`, no map presizing): `map_set_u8` (`Map.ensure` + `with_value_mut`) on overwrite states (`OP_DONE`/`OP_CANCEL`/failure), skipping `Poll.deregister_fd` before `close(2)` on Linux (un-duped sockets on `SystemPoll`, matching C `wf_release_io`), omitting redundant per-item `timers.set(idx, .None)` inside the cancel drain loop immediately before `break` (where `timers` is dropped), and a 512-event `PollEvent` initial capacity with a 1 s `wait_ns` ceiling (clamped by `timers.next()` and `cancel_at_ns`).

`blood/package.blood` sets `allow_ffi: true` on `bsqlite` solely because `pkg/bsqlite` declares `ffi: Ffi { symbols: ["bsqlite_*"] }` to export its C ABI; `blood/src/main.blood` has `0` `unsafe` tokens and imports no C symbols.

## Stores (2)

- **`--store map`:** Mutex-guarded in-memory `wf` and `audit` hash maps in all four languages. Blood (`Map.new`), Rust (`HashMap::new`), and Go (`make(map)`) all start empty without presizing; C's open-addressing `U64Map` starts at 64 slots (`INIT_MAP_CAP = 64`) and doubles above 70% load. Isolates concurrency, timer, and HTTP scheduling overhead from SQLite engine differences.
- **`--store sqlite`:** Compares **pure-Blood `pkg/bsqlite`** (`bsqlite.Database.open_memory([], .Exclusive)`) against **C `libsqlite3`** (`sqlite3_open_v2(":memory:", ..., SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, NULL)` behind a mutex) in C, Rust, and Go. Every implementation uses the exact same two-table schema and **5 reused prepared statements** (checking bind, step, and reset return codes):
  1. `INSERT INTO wf(id, state) VALUES (?, 'started')`
  2. `INSERT INTO audit(id, note) VALUES (?, 'even')`
  3. `UPDATE wf SET state='done' WHERE id=?`
  4. `UPDATE wf SET state='cancelled' WHERE id=?`
  5. `UPDATE wf SET state='failed' WHERE id=?`

Store-threading note: `blood-sm-1t` calls its linear `WfDb` handle directly (`STORE_SQLITE_DIRECT`). `blood-sm-4c` and `blood-tasks-4c` guard the linear `WfDb` handle (1 DB + 5 reused prepared statements) directly inside `std.sync.Shared<std.sync.Mutex<Vec<WfDb>>>` (`STORE_SQLITE_SHARED`), matching C, Rust, and Go's mutex-guarded prepared statements. C, Rust, and Go link dynamically against `-lsqlite3`; exact `libsqlite3` version and build ISA are recorded in the receipt.

## Shared neutral delay+503 server

All 15 arms talk to the same neutral `c-epoll` binary from `benches/http-c10k/c-epoll/main.c` (not duplicated here; pass `--server-bin` if `../http-c10k` is not checked out beside this suite), launched as:

```sh
c-epoll http-server --mode delay --delay-ms <D> --retry-503 1 --shards 4 --port 0 --ready-file <rf> --timeout-ms 120000
```

Because `c-epoll` records `seen_503` IDs in a process-lifetime hash set, `harness.py` starts a **fresh** server instance for every `(workload, arm, round)` so every run sees the same 1,000 first-attempt `503` responses, then stops it with `c-epoll stop --port <port>`.

## Arms (15) & fairness notes

Keep the 1-core and 4-core cohorts separate, keep `map` and `sqlite` separate, keep `unchecked` C separate from `idiomatic-safe`, and separate explicit state machines from per-task/per-goroutine runtimes.

### 1-core cohort (7 arms, pinned to 1 CPU core)

| Arm | Tier / subtier | Binary & flags | Notes |
|---|---|---|---|
| `blood-sm-1t` | `idiomatic-safe` / direct reactor | `blood-wf-rel --impl sm --rt current` | Single-thread `TimerHeap` + `std.sys.Poll`, direct `bsqlite`, 0 `unsafe`, 0 `%zmm` |
| `blood-sm-thin-1t` | `idiomatic-safe` / direct reactor | `blood-wf-thin --impl sm --rt current` | `--release --lto=thin`, 0 `unsafe`, 0 `%zmm` |
| `c-epoll-sm-1t` | `unchecked` / direct reactor | `c-wf --rt current --impl c-epoll-sm-1t` | 1-thread `epoll` + timer heap, `-lsqlite3`, 0 `%zmm` |
| `rust-tokio-1t` | `idiomatic-safe` / per-task async | `rust-tokio-wf --rt current --impl rust-tokio-1t` | Tokio `current_thread`, default overflow checks off, 0 `%zmm` |
| `rust-tokio-1t-ovf` | `idiomatic-safe` / per-task async | `rust-tokio-wf-ovf --rt current --impl rust-tokio-1t-ovf` | Same with `-C overflow-checks=yes`, 0 `%zmm` |
| `rust-tokio-1t-thin` | `idiomatic-safe` / per-task async | `rust-tokio-wf-thin --rt current --impl rust-tokio-1t-thin` | Same with `lto=thin`, `codegen-units=1`, overflow checks off, 0 `%zmm` |
| `go-1t` | `idiomatic-safe` / per-goroutine | `GOMAXPROCS=1 go-wf --rt current --impl go-1t` | Raw `net.Conn` HTTP (default), `GODEBUG` AVX-512 off |

### 4-core cohort (8 arms, pinned to 4 CPU cores)

| Arm | Tier / subtier | Binary & flags | Notes |
|---|---|---|---|
| `blood-sm-4c` | `idiomatic-safe` / direct reactor | `blood-wf-rel --impl sm --rt multi` | 4 shard workers (`SM_MULTI_SHARDS=4`) on `PoolTasks`, shared mutex `bsqlite` |
| `blood-sm-thin-4c` | `idiomatic-safe` / direct reactor | `blood-wf-thin --impl sm --rt multi` | `--release --lto=thin` |
| `blood-tasks-4c` | `idiomatic-safe` / bounded tasks (`*`) | `blood-wf-rel --impl tasks --rt multi --concurrency 64` | Bounded `std.tasks.for_n_unordered` + `http.ClientReactor` + shared mutex `bsqlite`. **63-slot pool ceiling** (`std.rt.POOL_SLOTS = 64` minus coordinator/timer) — cannot hold 10k workflows waiting simultaneously; scope-caveated (`*`). |
| `c-epoll-sm-4c` | `unchecked` / direct reactor | `c-wf --rt multi --impl c-epoll-sm-4c` | 4 pthreads (`MULTI_WORKERS=4`), `-lsqlite3`, 0 `%zmm` |
| `rust-tokio-4c` | `idiomatic-safe` / per-task async | `rust-tokio-wf --rt multi --impl rust-tokio-4c` | Tokio `multi_thread` (hardcoded `worker_threads(8)` in `rust-tokio/src/main.rs`, pinned to 4 cores via `taskset`) |
| `rust-tokio-4c-ovf` | `idiomatic-safe` / per-task async | `rust-tokio-wf-ovf --rt multi --impl rust-tokio-4c-ovf` | Same with `-C overflow-checks=yes`, 0 `%zmm` |
| `rust-tokio-4c-thin` | `idiomatic-safe` / per-task async | `rust-tokio-wf-thin --rt multi --impl rust-tokio-4c-thin` | Same with `lto=thin`, `codegen-units=1`, overflow checks off, 0 `%zmm` |
| `go-4c` | `idiomatic-safe` / per-goroutine | `GOMAXPROCS=4 go-wf --rt multi --impl go-4c` | Raw `net.Conn` HTTP (default), `GODEBUG` AVX-512 off |

Memory metric disclosure:

- `rss_kib` (process high-water mark `VmHWM`) is the primary memory metric.
- `rss_delta_kib` is not directly comparable across languages: Blood and Rust subtract initial `VmRSS` from periodically sampled current `VmRSS`, whereas C and Go subtract initial `VmRSS` from end-of-run `max(VmRSS, VmHWM)`.

Safety & FFI disclosures:

- `blood/src/main.blood`: `0` `unsafe` tokens.
- `rust-tokio/src/main.rs`: `#![deny(unsafe_op_in_unsafe_fn)]`; `unsafe` is confined to 9 blocks/items in `mod sqlite_store` (`unsafe impl Send` and `extern "C"` calls to `libsqlite3` linked by `build.rs`). Concurrency and HTTP logic are safe Rust.
- `go/main.go`: uses `cgo` (`#cgo LDFLAGS: -lsqlite3`) and one `unsafe.Pointer` call to `C.free` the SQLite error string.
- `go/main.go` validates `--rt` without modifying `GOMAXPROCS`, so `harness.py` explicitly exports `GOMAXPROCS=1` for `go-1t` and `GOMAXPROCS=4` for `go-4c`.

## Exact build flags & ISA

- **Blood:** `BLOOD_STD_STORE=0 BLOOD_CPU=x86-64-v3 LC_ALL=C blood --frozen build --release bench.wf.main` (and `--release --lto=thin`). `0 %zmm`.
- **C:** `clang -std=c11 -O3 -march=x86-64-v3 -flto=thin -pthread -Wall -Wextra -o c-wf main.c -flto=thin -pthread -lsqlite3`. `0 %zmm`.
- **Rust:** `RUSTFLAGS="-C target-cpu=x86-64-v3" cargo build --release --locked` (plus `-C overflow-checks=yes` for `-ovf`, and `CARGO_PROFILE_RELEASE_LTO=thin CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1` for `-thin`). `rust-tokio/Cargo.lock` pins `tokio 1.55.0`, `mio 1.2.6`, `socket2 0.6.7`, `bytes 1.12.2`, `libc 0.2.192`, `pin-project-lite 0.2.19`. `0 %zmm`.
- **Go:** `CGO_ENABLED=1 GOAMD64=v3 CC=clang CGO_CFLAGS="-O3 -march=x86-64-v3" go build -trimpath -ldflags="-s -w" -o go-wf .`. Executed with `GODEBUG=cpu.avx512f=off,cpu.avx512bw=off,cpu.avx512vl=off,cpu.avx512cd=off,cpu.avx512dq=off`.

## Workloads (4)

| Workload | Store | Count | Shards | Sleep | Server HTTP delay | Retry backoff | Cancel at |
|---|---|---:|---:|---:|---:|---:|---:|
| `wf-10k-map` | `map` | 10,000 | 4 | 10 ms | 5 ms | 5 ms | — |
| `wf-10k-sqlite` | `sqlite` | 10,000 | 4 | 10 ms | 5 ms | 5 ms | — |
| `wf-10k-cancel-map` | `map` | 10,000 | 4 | 500 ms | 50 ms | 10 ms | 150 ms |
| `wf-10k-cancel-sqlite` | `sqlite` | 10,000 | 4 | 500 ms | 50 ms | 10 ms | 150 ms |

## Build & run

Requires `ulimit -n 262144` (raised automatically by `run.sh`), `libsqlite3-dev`, `blood`, `clang`, `cargo`, `go`, `python3`, `taskset`, `objdump` (both fail closed if missing), a checkout of `anomalyco/blood` at `eb253428cc8e7a235a23489dd9d0a4cc4226c110` (mismatched `HEAD` is refused unless `--allow-unpinned` is passed), and the neutral `c-epoll` binary from `benches/http-c10k/c-epoll` (passed via `--server-bin` or built automatically if `../http-c10k/c-epoll/main.c` is present).

`run.sh` builds binaries, audits `0 %zmm`, raises `net.netfilter.nf_conntrack_max` to `4194304` for full runs (restoring the exact prior value in its `EXIT` trap without `exec`), and invokes `harness.py` (Python 3 stdlib only), which executes symmetric ABBA rounds under `fcntl.flock`, gates every workload start on `load_1m <= 0.42`, restarts the neutral delay server per sample, enforces full parity in both `.json` and `.jsonl` modes, and writes the `blood-benchmarks.workflows-10k.v1` receipt directly.

```sh
BLOOD_REPO=/path/to/blood BLOOD=blood ./run.sh \
    --bins-dir ./out/bin \
    --server-bin /path/to/c-epoll \
    --out ./out/workflows-10k.json

# Prebuilt binaries, subset run:
./run.sh --bins-dir /path/to/bins --skip-build \
    --server-bin /path/to/c-epoll \
    --workloads wf-10k-map,wf-10k-sqlite \
    --arms blood-sm-thin-4c,rust-tokio-4c-ovf,rust-tokio-4c-thin,c-epoll-sm-4c \
    --out ./out/wf-subset.json

# Quick smoke check (count=200):
./run.sh --bins-dir /path/to/bins --skip-build --server-bin /path/to/c-epoll --smoke
```

Default CPU pinning: 1-core client arms on core `0` (`--client-core-1t`), 4-core client arms on cores `0-3` (`--client-cores-4c`), neutral `c-epoll` server on cores `4-7` (`--server-cores`).

## Status

`directional-tcp-interleaved` — locked symmetric-ABBA `v0.0.15` receipt recorded in `results/v0.0.15/workflows-10k.json` (all binaries compiled natively on the same VM, zero cross-VM build caveats, all 4 workloads started at `load_1m <= 0.42`, zero failures, exact 64-bit completion parity and cancel cleanup invariants). Per `AGENTS.md` rule 1, no benchmark numbers are hand-typed here.