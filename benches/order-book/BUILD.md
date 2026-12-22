# `order-book` — FIFO Limit-Order-Book Matching Engine

Idiomatic-safe FIFO limit-order-book matching engine (zero-`unsafe` Blood matching core; thin C11 FFI adapter and outbound buffer) in Blood `0.0.12` (trap-checked integer overflow and bounds checks, `x86-64-v3`), targeting the upstream [`flash1-dev/matching-engine-benchmark`](https://github.com/flash1-dev/matching-engine-benchmark) C ABI at commit `424e4e5649652febb5b0c4c80859d74c4654131e`.

> **Status & headline note (`UNQUALIFIED / NEEDS_RERUN`):**
> - **Full-throughput multiplier is `UNQUALIFIED / NEEDS_RERUN`:** The `v0.0.12` throughput sweep cannot support a headline multiplier until rerun.
> - **33.0% variance between byte-identical binaries (A/A gap):** `blood` (`--release`, `n=10`) and `blood_thin` (`--release --lto=thin`, `n=10`) produced **byte-identical** `liborder_book.so` (SHA-256 `ab4c5975...`) and `blood_engine.so` (SHA-256 `10d3def6...`), yet scored **`10.12 M/s`** (`10.1222 M/s`, worst case: `swing-40`) vs **`13.47 M/s`** (`13.4661 M/s`, worst case: `flash-crash`) — a **`33.0%`** gap (`1.51×` vs `2.01×` against `lcv3_v3_buf4096` at `6.7042 M/s`). The previously surfaced `1.64×` (`11.0081` vs `6.7042 M/s`) pooled those two identical runs to `n=20` vs `n=10` and compared worst cases from **different scenarios** (`swing-40` vs `flash-crash`).
> - **`1.76 M/s` no-batch observation:** `results/v0.0.12/order-book.json` contains `blood_nobatch_normal` at median **`1.7636 M/s`** (`n=5`, stdev `0.4364`, samples `[1.6019, 1.7636, 2.76, 1.9806, 1.5757]`), whereas unmodified per-message `lcv3_v3` scores **`3.6294 M/s`** on `normal` (Blood is `~2.06×` slower on that path). The receipt does not document the exact no-batch harness setup or run it on the other four scenarios.
> - **Custom C++ adapter absent from repo:** Verified `benches/order-book/` contains **no C++ files** (only `blood/`, `blood-imm/`, and `core/`). The custom `lcv3_v3_buf4096` C++ adapter (and the `micro_driver` harness) are **currently absent from this repository**, so the matched-buffer comparison cannot be reproduced or audited for fairness until they are committed.
> - **Narrower isolated matching-core PMU note (corrected instruction count):** With synchronous null transport (`micro_driver_delta_per_run = (5iter - 1iter) / 4`, seed-23 `normal`, `1,996,097` msgs/run), `blood` executes **`425.1M`** instructions/run (`425,057,408`; **`212.94`**, rounded **`213` insns/msg**) vs matched `lcv3_v3_buf4096` at **`573.9M`** instructions/run (`573,921,082`; **`287.52`**, rounded **`288` insns/msg**) — `0.741×` (`25.9%` fewer). *(Correction: an earlier note cited `556.0M`, which is the **unbuffered** `lcv3_v3` arm at `556,019,379` insns/run, not the matched `lcv3_v3_buf4096` arm.)* Note that this PMU observation still requires committing `lcv3_v3_buf4096` and `micro_driver` for audit, and ran at `load_1m = 0.78–0.84`.
> - **Other rerun blockers:** Default harness pins matcher/drainer to vCPUs `2` and `3`, which share L1/L2 instance 1 on the test VM (likely SMT contention); challenge-sweep host load was not recorded; `bbench --hw` ran at `load_1m = 0.78–0.92` with `--max-load 2.0`.

## Layout

| Path | Role |
|---|---|
| `workspace.blood` | Workspace joining `core`, `blood`, and `blood-imm` |
| `core/package.blood` | Pure-Blood library package `order_book_core` (`deps: []`, no FFI, zero `unsafe`) |
| `core/src/book.blood` | Single shared matching engine, parameterized by `service ReportSink` |
| `core/src/book_tests.blood` | Pure-Blood unit tests (duplicate live IDs, ID reuse, unknown kinds, invalid sides, overflow prices) |
| `core/adapter_common.h` | Shared C11 `_Static_assert` size, alignment, and offset checks between `matching_engine_api.h` and the generated Blood header |
| `core/cpu_pause.h` | Architecture-guarded spin-wait pause (`_mm_pause` on x86, `yield` on AArch64, no-op fallback) |
| `blood/` | Buffered-report adapter (`blood_engine.so` + `liborder_book.so` + `libob_buf_sink.so`) |
| `blood-imm/` | Zero-buffer immediate adapter (`blood_imm_engine.so` + `liborder_book_imm.so` + `libob_imm_sink.so`) |
| `bench.toml` | Benchmark metadata, upstream commit pin, rival references, and conformance gate pointer |

Both `blood` and `blood-imm` compile the exact same `order_book_core` engine with zero duplicated matching code. `order_book_core` emits execution reports exclusively through `pub service ReportSink { fn push(r: Report); }`, which the compiler devirtualizes and inlines into each variant's `layer`. Because Blood `layer` bindings cannot capture mutable borrows in place, `blood`'s 4096-report outbound chunk buffer lives behind `ReportSink` in `blood/src/sink.c`; this keeps `Book` and both Blood paths completely free of `pending` spill vectors, `drain_pending`, and unused buffer plumbing.

## Data-Structure Capacities & Fallbacks

All direct-indexed fast paths have exact cold fallbacks so arbitrary 64-bit IDs and signed 64-bit tick prices remain valid *(note: the benchmark's 1M orders per run fit comfortably inside the fast paths; cold fallbacks are correctness-tested on 21 messages, never timed)*:

- **Order-ID table:** `DIRECT_ID_CAP = 2^21` (`2,097,152`) `u32` slots in `id_to_slot` for order IDs in `[0, 2^21)`. IDs `>= 2^21` fall back to a cold `Map<u64, u32>` (`id_map`).
- **Price-level table:** `PRICE_CAP = 2^18` (`262,144`) ticks in `[0, 262,144)`, backed by a flat `Vec<Level>` and a 3-level 64-bit hierarchical bitmap (`64^3 = 262,144`). Negative ticks and ticks `>= 262,144` fall back to a cold sorted `Vec<OverflowLevel>` plus `Map<u32, i64>` (`ov_prices`).
- **Order slab:** `INIT_SLAB_CAP = 65,536` compact 16-byte `Order` entries (4 per 64-byte cache line) with an intrusive LIFO free list and a parallel `slot_ids: Vec<u64>` read only on fills. Capacity doubles on demand.

## Semantics & Contract Notes

Pinned by the upstream 34-case conformance gate (`34/34` report-stream hashes, `33/33` book-state audits) and the 5 canonical seed-23 scenarios:

- **Trade reports:** `side` is always emitted as `0`, matching the three-baseline upstream consensus (`liquibook`, `quantcup`, `exchange_core`). `price_ticks` is the resting maker's price; `sequence_number` is the incoming aggressive order's sequence number.
- **Modify semantics:** Handled as cancel + reinsert at the new price and quantity, losing FIFO time priority (matching `api/matching_engine_api.h`). If a modified order crosses, it matches immediately and reuses its slab slot if a remainder rests.
- **IOC residuals:** Any unfilled remainder of an immediate-or-cancel order does not rest and emits a `CancelAck`.
- **Defensive guards:** Duplicate live `order_id` values (in either `id_to_slot` or `id_map`), unknown message `kind` values (not `0`/`1`/`2`), and invalid `side` values (not `0`/`1`) are ignored cleanly without emitting spurious reports, leaking slab slots, or orphaning existing resting orders. Reuse of an `order_id` after full fill or cancel continues to work.

## Delivery Modes & Fairness

The upstream harness models the matcher-to-publisher boundary with a default `boost::lockfree::spsc_queue`. Both variants keep that unmodified harness transport and use the optional `engine_on_batch` hook strictly in array order with zero cross-message lookahead:

- **`blood` (`blood_engine.so`):** `ReportSink` appends to an aligned 4096-report outbound chunk buffer (`OB_OUT_CAP = 4096`) in `blood/src/sink.c` and drains per-report via `transport->push` whenever the buffer fills (so single-message sweeps larger than 4096 reports flush inline with zero heap spill), at the end of `engine_on_batch`, on `engine_flush`, and on `engine_shutdown`. `results/v0.0.12/order-book.json` pairs this against `lcv3_v3_buf4096` (intended to give `lcv3` the same `engine_on_batch` + 4096-report chunk buffer), **but the `lcv3_v3_buf4096` C++ adapter source is currently absent from this repository** and therefore cannot yet be reproduced or audited independently.
- **`blood-imm` (`blood_imm_engine.so`):** `ReportSink` calls `transport->push` immediately on every report (zero outbound buffering). **Inbound batching is NOT matched** against unmodified `lcv3_v3` and `llc993`: `blood-imm` still uses `engine_on_batch` to amortize inbound C-ABI crossings, whereas `lcv3_v3` and `llc993` are driven per message. Only outbound report buffering (`0`) is matched. Their throughput distributions are also heavily skewed and overlap (see table below).
- **Scope of "zero `unsafe`":** Applies strictly to the Blood matching core (`core/`). Every emitted report crosses into a C11 shared library (`adapter.c` / `sink.c`), and the 4096-report outbound chunk buffer is written in C.
- **SMT / topology confound:** The upstream harness pins `matcher_core=2` and `drainer_core=3`, which the receipt reports share L1/L2 cache instance 1 on the 8-vCPU test VM (even though the harness prints `same_physical_core=false`). Unmodified `lcv3_v3` achieves `3.4211 M/s` worst-case here versus `9.25 M/s` published by its author on different hardware.

## Benchmark Results (Verbatim from `results/v0.0.12/order-book.json`)

### Seed-23 Full-Harness Throughput (`UNQUALIFIED / NEEDS_RERUN`)

Host load was **not recorded** for the `run_challenge.py` sweep. All recorded perf runs matched the expected per-scenario report-stream SHA-256. Values are scenario medians in **M messages/s** (`1,996,097` messages/run, `1,000,000` new orders, seed `23`):

| Engine | `n` | `static` | `normal` | `swing-25` | `swing-40` | `flash-crash` | Worst-Case (Scenario) | Notes |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `blood` (`--release`) | 10 | 18.0750 | 11.7386 | 11.0917 | 10.1222 | 10.3633 | 10.1222 (`swing-40`) | Byte-identical to `blood_thin` |
| `blood_thin` (`--lto=thin`) | 10 | 14.9718 | 14.5083 | 13.6477 | 14.5685 | 13.4661 | 13.4661 (`flash-crash`) | **+33.0% vs identical `blood`** |
| `blood_pooled_n20` | 20 | 15.7918 | 13.3468 | 12.4710 | 11.0081 | 12.0580 | 11.0081 (`swing-40`) | Pooled `blood` + `blood_thin` (`n=20` vs rival `n=10`) |
| `lcv3_v3_buf4096` (C++) | 10 | 10.8708 | 6.7974 | 7.7853 | 7.0214 | 6.7042 | 6.7042 (`flash-crash`) | **Adapter source absent from repo** |
| `blood_imm` (0 out buf) | 10 | 5.7912 | 4.5221 | 4.2485 | 5.7522 | 4.5290 | 4.2485 (`swing-25`) | Uses `engine_on_batch`; `swing-25` stdev `3.8020`, range `3.8627–12.8896` |
| `blood_nobatch_normal` | 5 | — | 1.7636 | — | — | — | — | Stdev `0.4364`, range `1.5757–2.7600`; setup undocumented in receipt |
| `lcv3_v3` (C++, unmod.) | 10 | 4.1508 | 3.6294 | 4.0161 | 3.5011 | 3.4211 | 3.4211 (`flash-crash`) | Per-message; `swing-25` range `3.2575–8.2439` |
| `lcv3_native` (C++, unmod.) | 10 | 6.9793 | 3.8361 | 3.1966 | 3.3011 | 4.7400 | 3.1966 (`swing-25`) | Per-message, `-march=native` |
| `llc993` (Rust, unmod.) | 10 | 3.6014 | 4.8783 | 4.1484 | 3.8991 | 3.5297 | 3.5297 (`flash-crash`) | Per-message, `target-cpu=native` |
| `cpp_orderbook` (C++) | 10 | 2.8172 | 2.9316 | 2.6281 | 2.6882 | 3.0005 | 2.6281 (`swing-25`) | Conformance oracle |
| `liquibook` (C++) | 1 / 10 | 0.0152 | 2.1663 | 2.1608 | 2.5077 | 2.4024 | 0.0152 (`static`) | `n=1` on `static`, `n=10` on others |

- **No-batch observation:** On `normal`, `blood_nobatch_normal` (`1.7636 M/s`, `n=5`, samples `[1.6019, 1.7636, 2.76, 1.9806, 1.5757]`) is `~2.06×` slower than unmodified per-message `lcv3_v3` (`3.6294 M/s`).
- **A/A ambiguity:** Depending on which of the two byte-identical Blood runs is picked, `blood` / `lcv3_v3_buf4096` is `1.51×` (`10.1222 / 6.7042`) or `2.01×` (`13.4661 / 6.7042`).

### Isolated Matching-Core PMU Delta (Null Transport, Seed-23 `normal`)

Captured with `bbench 0.1.0 --hw --max-load 2.0` (`micro_driver_1iter` `load_1m = 0.7783`, `micro_driver_5iter` `load_1m = 0.8423`; both above the `0.5` methodology cap; `full_harness_perf` `load_1m = 0.9204`). Synchronous null transport removes SPSC queue contention; `delta = (5iter - 1iter) / 4` removes process load and workload I/O (`1,996,097` messages/run). Note that neither `micro_driver` nor `lcv3_v3_buf4096` is currently committed in this repo:

| Engine | Insns / Run | Insns / Msg | Cycles / Run | Branch Misses / Run | IPC |
|---|---:|---:|---:|---:|---:|
| `blood` (`--release`) | 425,057,408 (425.1M) | 212.94 | 194,973,536 | 1,437,819 | 2.180 |
| `blood-thin` (`--lto=thin`) | 425,057,401 (425.1M) | 212.94 | 181,166,058 | 1,437,616 | 2.346 |
| `blood` (`--lto=off`) | 429,776,379 (429.8M) | 215.31 | 261,863,538 | 1,477,302 | 1.641 |
| `blood-imm` (0 out buf) | 407,570,007 (407.6M) | 204.18 | 163,957,878 | 1,343,710 | 2.486 |
| `lcv3-v3-buf4096` *(matched buf)* | **573,921,082 (573.9M)** | **287.52** | 493,783,911 | 3,015,519 | 1.162 |
| `lcv3-v3` *(unbuffered)* | 556,019,379 (556.0M) | 278.55 | 466,743,925 | 2,982,179 | 1.191 |
| `llc993` *(unbuffered)* | 1,480,658,800 (1,480.7M) | 741.78 | 519,925,377 | 2,696,745 | 2.848 |

*(Matched comparison: `blood` `425.1M` vs `lcv3-v3-buf4096` `573.9M` insns/run — `213` vs `288` insns/msg rounded, `0.741×` / `25.9%` fewer. The `556.0M` count belongs to unbuffered `lcv3-v3`, not `lcv3-v3-buf4096`.)*

### Queued `v0.0.13` Rerun Requirements

1. Commit the `lcv3_v3_buf4096` C++ adapter and `micro_driver` source under `benches/order-book/`.
2. Pin matcher and drainer to **separate physical cores** (not sharing L1/L2) on a quiet host (`load_1m <= 0.5`, recorded for every sweep).
3. Rerun **equal interleaved samples** (`n >= 30`) across all engines and report confidence intervals (do not pool two arms of Blood against `n=10` of a rival).
4. Compare every scenario with **identical batching**; document and run `blood_nobatch` across all 5 scenarios (and/or give `lcv3` and `llc993` the same `engine_on_batch` entry point).

## Build, Test & Verify

Run Blood builds, tests, lint, and benchmarks on the Linux x86-64 benchmark target (`BLOOD_CPU=x86-64-v3`). Both `build.sh` scripts stage into a temporary directory via `mktemp -d` and remove it on exit, leaving the source tree untouched.

```sh
# 1. Type-check, unit-test, and lint the workspace (from benches/order-book/)
export BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3
mkdir -p out
blood --db out/db-order-book check
blood --db out/db-order-book test core/
blood --db out/db-order-book lint core/ blood/ blood-imm/

# 2. Build both variants against a checkout of flash1-dev/matching-engine-benchmark
BLOOD=blood ./benches/order-book/blood/build.sh <meb_dir> <out_dir>
BLOOD=blood ./benches/order-book/blood-imm/build.sh <meb_dir> <out_dir>

# 3. Upstream conformance gate (34 report cases, 33 book-state cases)
#    scripts/conformance_check.py lives in <meb_dir> (not vendored here).
(cd <meb_dir> && python3 scripts/conformance_check.py <out_dir>/blood_engine.so)
(cd <meb_dir> && python3 scripts/conformance_check.py <out_dir>/blood_imm_engine.so)

# 4. Seed-23 audit under allocator scrubbing
(cd <meb_dir> && BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 \
    ./harness --engine <out_dir>/blood_engine.so --scenario normal --mode audit)

# 5. Full seed-23 challenge sweep (perf + audit)
(cd <meb_dir> && python3 scripts/run_challenge.py <out_dir>/blood_engine.so)
(cd <meb_dir> && python3 scripts/run_challenge.py <out_dir>/blood_imm_engine.so)
```
