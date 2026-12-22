# `temporal-mini` (`bflow`) — Wave 0 + Core Durable Workflow Engine

A self-contained, **zero-`unsafe`** (`deps: []`) deterministic durable workflow engine in **Blood 0.0.12**, compared on the same machine against a **reduced, hand-written Go 1.27.4 reference engine** (`go/main.go`, **not** Temporal) sharing the exact same binary WAL format and CRC-32 checksum.

> **Status: `DIRECTIONAL / NEEDS_RERUN` (queued for `v0.0.13`)**
>
> - **Host load above cap & unlocked:** The archived `v0.0.12` runs executed **unlocked** (`locked = false`, `--max-load 2.0`) at **`load_1m = 1.71–1.82`** (`1.75–1.82` across the in-memory, `b1000`, and `sim-30d` runs; `1.71` on `b250`) — well above the repository's `0.5` cap. All numbers below are **directional only**.
> - **Test-count discrepancy (8 recorded vs 11 in source):** Current `blood/main.blood` defines **11** conformance cases and **11** `blood test` wrappers, while `results/v0.0.12/temporal-mini.json` records **8/8** passed for both and omits SHA-256 hashes of the timed binaries (see reconciliation below).
> - **`fsync` rows are strictly `Inconclusive` (NOT ties):** High disk-bound variance (CV up to `53.4%` on `b250` and `64.3%` on `b1000`) with wide paired intervals; `Inconclusive` ≠ tie and cannot rule out a substantial difference either way.
> - **Reduced Go rival scope:** Despite the suite name, `go/main.go` is **not** Temporal — it is a minimal single-author sequential-step reference (no mutex locking, retries, timers, random, signals, fault injection, lenient tail recovery, or conformance suite).
> - **Single-node only:** In-process replay + append-only WAL, no network RPC or distributed consensus.
> - **Build selection:** Both fixed Blood builds (`--release` and `--release --lto=thin`) are shown for every row (no best-of-two picking).

## Core Blood Showcase: Compile-Time Determinism

Workflows declare strictly `needs { WorkflowCtx }` — never `std.sys.Fs`, `std.sys.Net`, `std.sys.Clock`, or `std.sys.Random`:

- `WorkflowCtx.step(key, body)` — runs a named side effect once, caching its payload in history for replay.
- `WorkflowCtx.step_attempt(key, attempt, body)` — runs a numbered attempt of a fallible side effect, caching both `.Ok` and `.Err`.
- `WorkflowCtx.sleep(ms)` — durable virtual-clock timer (`TimerStarted` / `TimerFired`).
- `WorkflowCtx.now()` — deterministic virtual-clock timestamp (advances only via `TimerFired`).
- `WorkflowCtx.random()` — deterministic SplitMix64 `u64` recorded as `RandomGenerated`.
- `WorkflowCtx.signal(name)` / `WorkflowCtx.wait_signal(name)` — durable external signal delivery (`SignalReceived`; a non-blocking `signal(name)` miss records `SignalMissed` so later deliveries cannot be consumed out of order on replay).
- `step_retry(key, max_attempts, base_backoff_ms, body)` — free helper over `needs { WorkflowCtx }` implementing exponential virtual-clock backoff.

Attempting to call host OS services (`std.sys.Fs`, `std.sys.Net`, `std.sys.Clock`, `std.sys.Random`) from a workflow is rejected at compile time with `service_wiring` (verified by `tests/neg_nondeterministic.blood`, which refuses all 3 definitions touching `std.sys.Fs`, `std.sys.Clock`, and `std.sys.Net`).

**Scope of the compile-time guarantee:** Blood's service check rejects undeclared OS services (`Fs`, `Net`, `Clock`, `Random`), but it does **not** forbid interior-mutable state captured or passed via `Shared<Atomic<T>>` or `Shared<Mutex<T>>` (indeed, `wf_saga_30d`, `wf_retry_only`, and `wf_signal_miss_then_wait` accept `Shared<Atomic<u64>>` step-call counters to verify replay counts). Workflows must avoid branching on shared interior-mutable state outside `WorkflowCtx` for strict replay determinism.

## Layout

```text
benches/temporal-mini/
├── blood/
│   ├── package.blood   # self-contained package (`deps: []`, entry `bflow.main`)
│   ├── replay.blood    # EventKind, Event, History, idempotency, NonDeterminismError
│   ├── wal.blood       # BFWAL001 binary framing, IEEE CRC-32, WalSink (in-mem / fsync / buffered)
│   ├── engine.blood    # service WorkflowCtx, WorkflowLayer, ReplayState, step_retry
│   └── main.blood      # CLI (test, sim, verify-wal, bench) + 11 `blood test` wrappers
├── go/
│   ├── go.mod          # zero external dependencies
│   └── main.go         # idiomatic Go reference (identical wire format & replay loop)
├── tests/
│   └── neg_nondeterministic.blood  # compile-time determinism negative control
├── bench.toml          # workload manifest
└── BUILD.md            # this file
```

## Binary WAL Format (`BFWAL001`)

- **File header (8 bytes):** ASCII `BFWAL001`
- **Frame layout (`48 + key_len + payload_len` bytes, little-endian):**
  - `0..4` `magic: u32` = `0x314C5742` (`BWL1`)
  - `4` `flags: u8` = `0`
  - `5` `kind: u8` (`EventKind` tag `1..=11`)
  - `6..8` `key_len: u16`
  - `8..16` `workflow_id: u64`
  - `16..24` `seq: u64` (1-based strictly monotonic per workflow)
  - `24..32` `timestamp_ms: u64`
  - `32..40` `aux_u64: u64` (seed / attempt / `fire_at_ms` / `timer_seq` / `signal_seq` / random value)
  - `40..44` `payload_len: u32`
  - `44..` `key` bytes, then `payload` bytes
  - trailing 4 bytes: IEEE CRC-32 (`0xEDB88320`) over header + key + payload

Cross-verification: 1,000 3-step workflows (8,000 frames, 459,643 bytes) written by Blood and Go are **byte-identical** (`cmp` exit 0, `rolling_hash=12581566969186589328`), and `bflow verify-wal` / `bflow-go verify-wal` each decode the other's WAL cleanly.

## Parity & Conformance Status

> **Reconciliation (8 recorded in receipt vs 11 in current source):**
> - **Current source (`blood/main.blood`):** `report_case` runs **11** conformance cases (`total = 11`, lines 349–359) and defines **11** `test "..."` wrappers (lines 1384–1428).
> - **Archived receipt (`results/v0.0.12/temporal-mini.json`):** records `conformance_tests = { passed: 8, failed: 0 }` and `blood_test = { passed: 8, failed: 0, refused: 0 }` — matching the first 8 cases prior to tests #9 (`SignalMissed`), #10 (uncommitted `wal_buf` batch drop), and #11 (torn last frame / zero-filled tail recovery).
> - **What this means:** The 8-vs-11 discrepancy alone does not prove the timed binary changed, but because `results/v0.0.12/temporal-mini.json` does not store SHA-256 hashes of the timed binaries, we cannot prove from the receipt alone that the timed binary matches the current 11-test source. A fresh rebuild and quiet `v0.0.13` rerun recording binary SHA-256 hashes and the 11/11 result is required.

### Defined in current source (1–8 recorded in `v0.0.12` receipt; 9–11 added in `blood/main.blood`)

1. **Sequential 3-step + WAL round-trip + zero-reexec replay** (8 events/wf; `executed_steps == 0`, `replayed_steps == 3` on replay).
2. **Sequential 10-step + WAL round-trip** (22 events/wf).
3. **Retry with exponential backoff** (2 transient failures, virtual sleeps of 100 ms + 200 ms, attempt 3 succeeds, `calls == 3`, `now() == 800`).
4. **30-day virtual-clock timer** (2,592,000,000 ms + retries + `random()` + `wait_signal("approve")`; finishes in **0.731 ms** median wall time including process spawn and 13 cold WAL restarts).
5. **Crash-and-replay at every boundary `0..=20`** plus chaos mode (crash after every single live event write: 13 crashes, 17 restarts). All 21 single-crash points and chaos mode produce byte-identical output, `final_ms`, and event count; completed steps never re-execute (only an in-flight step interrupted between `StepScheduled` and `StepCompleted` re-runs under at-least-once semantics).
   - *Bug caught by test #5:* `signal_locked` initially removed a pending signal before `append_live` succeeded, losing the signal if a crash occurred at write boundary 13 (just before `SignalReceived`). Fixed by persisting `SignalReceived` before popping `pending_signals`.
6. **Runtime non-determinism negative controls:** changed step key, changed event kind (`step` -> `sleep`), and changed sleep duration (`100` -> `250`) each fail with `WorkflowError.NonDeterminismError`.
7. **Duplicate-completion idempotency:** duplicate `StepCompleted`, conflicting late `StepFailed`, stale `seq`, and duplicate `TimerFired` are ignored (first-writer wins).
8. **WAL integrity & crash recovery:** 1-bit payload flip -> `ChecksumMismatch`; corrupted magic -> `BadFrameMagic`; non-monotonic or zero `seq` -> `NonMonotonicSeq` (in both strict and lenient modes); mid-frame/mid-header truncation -> `TruncatedFrame` in strict mode, exact valid prefix recovery in lenient (`strict_tail = false`) mode; real disk `fsync` write/read round-trip; `WalSink.close_in_mem_retained` round-trips retained in-memory bytes and cleanly closes + rejects disk-backed sinks.
9. **Non-blocking `signal()` miss replay determinism:** `signal()` returning `.None` persists `SignalMissed` so a subsequent `wait_signal()` delivery is not consumed by the earlier `signal()` on resume or cold WAL replay (with negative controls rejecting renamed `signal()` and `wait_signal()` against `SignalMissed`).
10. **Uncommitted batch drop:** dropping an unflushed `wal_buf` group-commit batch preserves previously committed workflows (replayed with 0 re-executions) while allowing uncommitted workflows to re-execute cleanly.
11. **Torn final frame & zero-filled tail recovery:** under `strict_tail = false`, `BadFrameMagic` or `ChecksumMismatch` on the final frame with no valid frame after it (including 128-byte and 16-byte crash-extended zero tails and garbage tails) is truncated to the last valid frame, while mid-log corruption followed by a valid frame still fails loudly.
12. **Compile-time determinism negative control:** `tests/neg_nondeterministic.blood` refused by `blood check` (3/3 `service_wiring` rejections for `Fs`, `Clock`, `Net`).
13. **Memory & runtime sanitizer checks (receipt vs source):** `results/v0.0.12/temporal-mini.json` records `blood test` **8/8** passed (0 failed, 0 refused), `conformance_tests` **8/8** passed, `scrub_release = PASS (BLOOD_RT_SCRUB=1)`, and `scrub_thin_nocache = PASS (BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1)`. The 11/11 run covering tests #9–#11 must be re-recorded in the `v0.0.13` receipt with pinned binary hashes.
14. **Zero `unsafe`:** no `unsafe`, no `@intrinsic`, no `extern service` in `blood/*.blood`.
15. **Allocation profile (`seq3-in-mem-50k`):** `blood profile --release --alloc` reports **7 total heap allocations** (146.6 KiB) and **0 buffer copies** across 50,000 workflows / 400,000 frames (0 allocations inside the workflow loop).

### Remaining Holes (out of scope for Wave 0 + core)

- **Single-node only:** no multi-node Raft/replication, network RPC server, or worker polling queues.
- **No concurrent child workflows / fan-out (`Promise.all`) / continue-as-new:** workflows execute linearly against a single `ReplayState` history; histories are not compacted via snapshots.
- **No durable multi-workflow scheduler / min-heap timer wheel:** the simulator advances timers and delivers signals for one workflow at a time.
- **No cold signal inbox WAL:** pending signals are queued in memory before `SignalReceived` is appended (a crash *before* `SignalReceived` preserves the queue entry inside `ReplayState`, whereas a true process kill would require an external caller to redeliver).
- **No parent-directory `fsync`:** `WalSink.open_file` does not sync the parent directory on WAL file creation (see Durability semantics below).
- **Single-threaded benchmark loop:** does not yet benchmark concurrent multi-workflow workers sharing one WAL group-commit queue.

## Archived Benchmark Results (Single-Node, Directional Only)

- **Host:** Linux `7.0.0-linux-vm` `x86_64` (kernel suffix scrubbed; note raw `results/v0.0.12/temporal-mini.json` is queued for separate scrubbing/replacement on `v0.0.13`), AMD EPYC 9554P (8 vCPU), `ext4` WAL filesystem.
- **Blood:** `blood 0.0.12 (#c289a641, store vintage #6d46aeab)`, `BLOOD_CPU=x86-64-v3`, default overflow checks **on** in `--release`.
- **Go rival:** `go1.27.4 linux/amd64`, `GOAMD64=v3`, overflow checks **off** — **reduced hand-written Go reference engine, NOT Temporal**.
- **Harness:** `bbench 0.1.0 --hw --max-load 2.0 --runs 10 --json` (**unlocked**, `locked = false`; ABBA interleaved, stdout BLAKE3 + exit parity verified on all 5 Go comparisons).
- **PMU caveat:** `perf_event_open` is disabled (`kernel.perf_event_paranoid = 4`), so `instructions:u` and `cycles:u` are unavailable (`null` in `results/v0.0.12/temporal-mini.json`).
- **Host load caveat (exceeds `0.5` cap):** 1-minute load average was **`1.71–1.82`** during measurement (`1.75–1.82` on `seq3-in-mem-50k` `1.75`, `seq3-replay-50k` `1.77`, `seq10-in-mem-50k` `1.77`, `seq3-fsync-10k-b1000` `1.82`, `sim-30d` `1.82`; `1.71` on `seq3-fsync-10k-b250`) with an unrelated single-core compiler process active on the 8-vCPU host. Because every run exceeded the `0.5` cap and ran unlocked, these results are **directional only**.
- **No best-of-two picking:** Both fixed Blood builds (`--release` and `--release --lto=thin`) are reported for every row alongside their CVs and the receipt's `bbench` paired verdict (`go` vs `blood-release` baseline).

| Workload (single-node) | Load 1m | Blood `--release` (CV) | Blood `--lto=thin` (CV) | Go 1.27.4 (`v3`) (CV) | `rel / Go` | `thin / Go` | `bbench` verdict (`go` vs `blood-release`) | Peak RSS (`rel` / Go) | Parity (BLAKE3) |
|---|---:|---:|---:|---:|---:|---:|---|---:|---|
| `seq3-in-mem-50k` (400k events) | 1.75 | 57.35 ms (30.8%) | 47.43 ms (10.5%) | 39.51 ms (14.2%) | 1.45× slower | 1.20× slower | Inconclusive (Bimodal): 1.39× [1.26..1.70] | 1.98 / 6.32 MiB | PASS |
| `seq3-replay-50k` (400k+400k) | 1.77 | 62.91 ms (14.3%) | 68.23 ms (8.7%) | 40.46 ms (23.5%) | 1.55× slower | 1.69× slower | Faster (Go): 1.52× [1.30..1.70] | 1.98 / 6.63 MiB | PASS |
| `seq10-in-mem-50k` (1.1M events) | 1.77 | 140.35 ms (14.8%) | 156.78 ms (10.6%) | 102.27 ms (31.7%) | 1.37× slower | 1.53× slower | Inconclusive (Bimodal): 1.48× [1.24..1.72] | 2.18 / 7.50 MiB | PASS |
| `seq3-fsync-10k-b250` (40 fsyncs) | 1.71 | 67.06 ms (53.4%) | 64.87 ms (30.3%) | 64.16 ms (9.3%) | 1.05× | 1.01× | **`Inconclusive`** (Bimodal): 1.11× [0.93..1.48] *(disk-bound, ≠ tie)* | 1.98 / 3.71 MiB | PASS |
| `seq3-fsync-10k-b1000` (10 fsyncs) | 1.82 | 30.75 ms (64.3%) | 31.15 ms (23.9%) | 31.24 ms (25.4%) | 0.98× | 1.00× | **`Inconclusive`** (Bimodal): 1.05× [0.83..1.39] *(disk-bound, ≠ tie)* | 2.31 / 3.95 MiB | PASS |

*(Fixed-build summary: Blood loses all three in-memory rows by median ratio — `1.37–1.55×` slower with `--release`, `1.20–1.69×` slower with `--lto=thin`. Both `fsync` rows are strictly **`Inconclusive`** — NOT ties — with wide intervals and high CVs, so the data cannot rule out a substantial difference either way.)*

### Demo / smoke run (not a comparative benchmark)

- **`sim-30d` (30 days, 13 crashes):** `0.731 ms` median (±`0.127 ms`, CV `24.8%`, `load_1m = 1.82`, peak RSS `1.82 MiB`). **No Go rival**, parity `SKIPPED`, and at process-startup scale (< 5 ms). Listed here as a simulator smoke check rather than a comparative benchmark row.

- **Stripped binary size:** Blood `--release` **308.1 KiB** (`dyn: libc.so.6`), Blood `--release --lto=thin` **324.4 KiB**, Go **1.64 MiB** (static, 2.52 MiB unstripped) — Blood is **5.3–5.4x smaller**.
- **Peak RSS:** Blood uses **1.98–2.33 MiB** across the 5 Go-comparison workloads vs Go's **3.71–7.50 MiB** (up to **3.4x smaller**). *(Caveat: compares a small native binary against a garbage-collected Go runtime at default `GOGC`/`GOMEMLIMIT` settings; no GC tuning was tested.)*
- **CPU time on durable `fsync`:** Blood `--release --lto=thin` used **15.54 ms** total CPU (`9.20 usr / 6.34 sys`) vs Go's **17.67 ms** (`8.28 usr / 9.39 sys`) on `b250`, and **13.67 ms** vs **16.84 ms** on `b1000`.

### Fair-Comparison Notes & Compiler/Stdlib Finding

1. **Blood `0.0.12` `std.hash.crc32` short-buffer cliff (`len < 64`):**
   - `__blood_crc32_ieee_x86` uses `vpclmulqdq` for `len >= 64` (400k × 64 B in **3 ms**), but jumps to an unrolled bit-by-bit fallback at `cmpq $0x3f, %rsi; jbe +0x21e` for `len <= 63` (400k × 60 B in **115 ms** — a **38x cliff**).
   - Per `verification.baseline_stdlib_crc32_note` in the receipt, unmodified `std.hash.crc32` took **140.14 ms** median (thin-LTO, 3-run preview) on `seq3-in-mem-50k` because 3-step WAL frames are 48–62 bytes. *(Note: an earlier side-by-side Go `32.68 ms` figure cited for that 3-run preview is not stored in `results/v0.0.12/temporal-mini.json`, which records `39.51 ms` for Go in the 10-run table above.)*
   - `wal.blood` adds a pure-Blood, zero-`unsafe` slicing-by-8 IEEE CRC-32 (`const CRC32_SB8: [u32; 2048]`, 8 KiB `.rodata`) for `len < 64` and delegates `len >= 64` to `std.hash.crc32` — matching Go's `hash/crc32.ChecksumIEEE` `< 64 B` slicing-by-8 / `>= 64 B` PCLMULQDQ dispatch (compared across sessions: `140.14 ms` 3-run preview vs `47.43 ms` in the 10-run table).
2. **Remaining in-memory gap vs reduced Go engine (`1.37–1.55×` `--release`, `1.20–1.69×` `--lto=thin`):**
   - Blood's stateful `layer WorkflowLayer` requires explicit interior mutability (`Shared<Mutex<ReplayState>>`), executing 7 uncontended atomic lock/unlock + 216-byte slot load/store + TLS unwind-node operations per 3-step workflow (and keeps integer overflow checks on in `--release`). Go's `ReplayState` uses an unsynchronized `*ReplayState` pointer receiver with wrapping integer arithmetic and no compile-time determinism check.
   - On durable `fsync` workloads, both runs are disk-bound and noisy, and `bbench` rates both **`Inconclusive`** (`go` vs `blood-release` baseline: `1.11× [0.93..1.48]` at batch 250, `1.05× [0.83..1.39]` at batch 1000). **`Inconclusive` does not establish a tie**; a quiet locked rerun with at least 20 runs is pending on `v0.0.13`.
3. **Durability semantics (`open_file` and `Fs.sync` vs Go `file.Sync`):**
   - **No parent-directory `fsync`:** `WalSink.open_file` (matching `os.OpenFile` in `go/main.go`) does **not** `fsync` the parent directory after creating the WAL file, so the newly created directory entry itself is not guaranteed durable across sudden power loss (a production engine should also sync the parent directory on file creation).
   - **`std.sys.Fs.sync(fd, .Stable)` vs Go `(*os.File).Sync()`:** Blood's `.Stable` mode calls `std.os.sync_as(fd, .Stable)` -> `fsync(2)` (retrying `EINTR`) on Linux, `fcntl(F_FULLFSYNC)` (falling back to `fsync(2)` when unsupported) on macOS, and `FlushFileBuffers` on Windows. (By contrast, `.Ordered` calls `fdatasync(2)` on Linux and `fcntl(F_BARRIERFSYNC)` on macOS.) Go's `(*os.File).Sync()` calls `syscall.Fsync` (retrying `EINTR`) on Linux, `fcntl(F_FULLFSYNC)` (falling back to `fsync(2)` on `ENOTSUP`) on macOS, and `FlushFileBuffers` on Windows. Both issue equivalent `fsync(2)` barriers on Linux for the measured `fsync` workloads.
4. **Reduced hand-written Go engine (NOT Temporal):**
   - `go/main.go` implements only the benchmarked sequential-step path (`WorkflowCtx.Step`) plus `verify-wal`. It omits `Shared<Mutex<ReplayState>>` locking (using an unsynchronized `*ReplayState` pointer receiver), `StepFailed` / `step_attempt` / `step_retry`, `sleep` / virtual timers, `random`, `signal` / `wait_signal` / `SignalMissed`, the `crash_after_live` fault-injection counter checked on every `append_live`, lenient tail-recovery scanning, idempotent `History.apply_idempotent`, and the conformance test suite.
5. **Blood `0.0.12` minor language/compiler notes encountered:**
   - `Shared.with_mutex` does not accept `fails { E }` on a closure literal directly (`std.sync.Shared.with_mutex` returned a non-fallible type when wrapping `?` in `WorkflowLayer`); returning `Result<T, WorkflowError>` and unwrapping via a tiny helper `unwrap_wf` works cleanly.
   - Service op closure parameters cannot carry a `from {}` clause (`[contract] unsupported construct: fn_type_from`).
   - `Shared.with` inside a nested closure requires being extracted into a named helper with explicit type arguments (`atomic_inc`, `atomic_load`), matching the `blood` skill guidance.

## Reproducing

*(Note: no `run.sh` is committed yet; commands below use gitignored `out/` and `.blood-db-temporal-mini/` directories under `benches/temporal-mini/`. For official `v0.0.13` receipts, use `--lock --order abba --runs 20 --warmup 3 --max-load 0.5` with `taskset` pinning and record SHA-256 hashes of all timed binaries.)*

```sh
# From benches/temporal-mini/
mkdir -p out
export BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3

# Build Blood (both release and thin-LTO)
(cd blood && \
  blood --db ../.blood-db-temporal-mini build bflow.main --release -o ../out/bflow && \
  blood --db ../.blood-db-temporal-mini build bflow.main --release --lto=thin -o ../out/bflow-thin)

# Build Go reference
(cd go && GOAMD64=v3 go build -o ../out/bflow-go .)

# Run conformance suite + blood test + runtime scrub (11/11 in current source)
(cd blood && blood --db ../.blood-db-temporal-mini test)
BLOOD_RT_SCRUB=1 ./out/bflow test out/bflow-conf.wal
BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 ./out/bflow-thin test out/bflow-conf.wal
rm -f out/bflow-conf.wal

# Run 30-day virtual-clock chaos simulator
./out/bflow sim

# Benchmark (3-step in-memory example; quiet locked gate for v0.0.13)
bbench --hw --lock --order abba --max-load 0.5 --runs 20 --warmup 3 \
  -n blood-release './out/bflow bench --mode in-mem --steps 3 --workflows 50000 --batch 250' \
  -n blood-release-thin './out/bflow-thin bench --mode in-mem --steps 3 --workflows 50000 --batch 250' \
  -n go './out/bflow-go bench --mode in-mem --steps 3 --workflows 50000 --batch 250'
```