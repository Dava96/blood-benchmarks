# Blood 0.0.17 Multi-Scale Compile-Time, Incremental, Test & Lint Report

**Date:** 2026-12-21 · **Blood:** `v0.0.17` (`2e8cd6bb41ad93468c0dec6d35b1355393e0ce77`, compiler `#e0a1eb2f`, store vintage `#b1c459d8`) · **Rust/Cargo:** `1.100.1` (default bundled `rust-lld 23.1.5`, plus GNU `ld 2.42` comparison) · **Go:** `1.27.4` · **Host:** Linux 6.12.115 `x86_64`, AMD EPYC 9554P (8 vCPUs, 31 GiB RAM, shared cloud VM)

## Executive Summary

All **3 synthetic scales** (`small` ~206 LOC, `medium` ~35.7k LOC, `large` ~1.045M LOC across 50 linearly chained packages) and the **real-world `anomalyco/blood` `v0.0.17` compiler self-build** (`1.58M` non-blank LOC bootstrap closure) completed with **zero errors, zero timeouts, zero load-gate violations (`load_1m <= 0.42`), and 100% bit-exact output checksum parity** across every arm and edit state (4 distinct checksums per scale).

### Headline Findings at 1.045M LOC (`large`: 50 chained pkgs, 4,500 files, 94,706 fns, 200 tests)

| Workflow | Blood 0.0.17 | Cargo 1.100.1 (`rust-lld`) | Go 1.27.4 | Blood vs Cargo | Blood vs Go |
|---|---:|---:|---:|---:|---:|
| Cold check | 18.46 s | 39.04 s | — | **2.11× faster** | — |
| Cold build (`--dev`) | 37.71 s | 48.20 s | 34.20 s | **1.28× faster** | 1.10× slower |
| Cold build (`--release`) | 62.46 s | 41.80 s | — | 1.49× slower | — |
| Warm no-op check | 28.1 ms | 179.2 ms | — | **6.38× faster** | — |
| Warm no-op build (`--dev`) | 59.2 ms | 64.4 ms | 294.0 ms | **1.09× faster** | **4.97× faster** |
| Warm no-op test (all 200) | 46.7 ms | 14.18 s | 427.4 ms | **303.60× faster** | **9.15× faster** |
| Comment edit -> check (`pkg_mid`) | 50.4 ms | 7.93 s | — | **157.25× faster** | — |
| Comment edit -> build (`pkg_mid`) | 1.41 s | 7.05 s | 865.4 ms | **5.00× faster** | 1.63× slower |
| Body edit leaf -> check (compact) | 77.8 ms | 541.2 ms | — | **6.95× faster** | — |
| Body edit leaf -> check (`--json`) | 115.8 ms | 541.2 ms | — | **4.67× faster** | — |
| Body edit mid -> check (compact) | 80.5 ms | 7.57 s | — | **93.99× faster** | — |
| Body edit mid -> check (`--json`) | 120.2 ms | 7.57 s | — | **62.95× faster** | — |
| Body edit leaf -> build (`--dev`) | 9.48 s | 742.9 ms | 1.46 s | 12.76× slower | 6.50× slower |
| Body edit mid -> build (`--dev`) | 11.26 s | 7.37 s | 2.43 s | 1.53× slower | 4.63× slower |
| Body edit leaf -> test 1 | 1.06 s | 667.3 ms | 1.25 s | 1.58× slower | **1.18× faster** |
| Body edit mid -> test 1 | 972.8 ms | 811.8 ms | 1.23 s | 1.20× slower | **1.27× faster** |
| Sig edit mid (valid) -> check | 74.8 ms | 7.43 s | — | **99.30× faster** | — |
| Sig edit mid (break) -> check | 455.8 ms | 573.7 ms | — | **1.26× faster** | — |
| Sig edit mid (valid) -> build (`--dev`) | 14.56 s | 7.39 s | 2.75 s | 1.97× slower | 5.29× slower |

### Key Takeaways (Wins & Honest Bottlenecks)

- **Near-O(1) semantic checking across 5,000× LOC growth:** Mid-chain private body edit `check` scales from **33.6 ms** (206 LOC) -> **37.1 ms** (35.7k LOC) -> **80.5 ms** (1.045M LOC) in Blood, and stays invariant to chain depth at 1M LOC (**77.8 ms** leaf vs **80.5 ms** mid). Cargo scales **130.4 ms -> 446.0 ms -> 7.57 s** (**94.0× slower** than Blood at 1M LOC mid-chain).
- **Comment edits, signature checks, and warm tests:** At 1.045M LOC, Blood is **157.3× faster** than Cargo on `comment_edit_check` (**50.4 ms** vs **7.93 s**), **99.3× faster** on valid `sig_edit_mid_check` (**74.8 ms** vs **7.43 s**), and **303.6× faster** on `warm_noop_test` (**46.7 ms** vs **14.18 s**, and **9.15× faster** than Go's **427.4 ms**).
- **Cold throughput at 1.045M LOC:** Blood `cold_check` (**18.46 s**; `cold_load` **14.03 s**) beats Cargo (**39.04 s**) by **2.11×**. Blood `cold_build_dev` (**37.71 s**) beats Cargo (**48.20 s**) by **1.28×** and trails Go (**34.20 s**) by only 10%.
- **JSON overhead is small in `v0.0.17`:** At 1.045M LOC, `--json` adds only **+37.9 ms** (leaf) to **+39.7 ms** (mid) over compact `check` (down from >2 s observed on earlier builds).
- **Honest bottleneck #1 — Incremental `build --dev` at 1M LOC:** Blood's incremental `--dev` rebuild takes **9.48 s** on a 1-line leaf edit and **11.26 s** on a mid-chain edit (vs Cargo's **742.9 ms** leaf / **7.37 s** mid and Go's **1.46 s** leaf / **2.43 s** mid). Valid `sig_edit_mid_build_dev` is **14.56 s** vs Cargo **7.39 s** vs Go **2.75 s**.
- **Honest bottleneck #2 — Cold `--release` & bare `lint` at 1M LOC:** Cargo beats Blood on `cold_build_release` (**41.80 s** vs **62.46 s**, **1.49× faster**). After a 1-line mid-chain body edit at 1.045M LOC, bare `blood lint` takes **13.74 s** (1.40 GiB RSS), whereas scoped `blood lint pkg_25/` drops to **1.91 s** (**7.21× faster**).
- **Honest bottleneck #3 — Peak RSS:** On `large`, Blood peaks at **3.02 GiB** (`cold_build_dev`), **3.66 GiB** (`cold_build_release`), and **1.66 GiB** (`body_edit_leaf_build_dev`), compared to **425 MiB** / **208 MiB** max single-process RSS for Cargo (note `os.wait4` caveat below) and **450 MiB** for Go.
- **Real-world `anomalyco/blood` self-build (`1.58M` non-blank LOC, 2,678 files):** Cold `load --stage-only` = **8.49 s**, cold `load .` = **83.26 s**, cold `build --dev blood.drive.main` = **95.11 s** (6.59 GiB RSS), `warm_noop_build_dev` (`blood build --dev`) = **72.1 ms**, `warm_noop_check` (`blood check`) = **51.5 ms**, warm 1-line private body edit `check` (`body_edit_check`) = **143.0 ms**, and warm 1-line private body edit `build --dev` (`body_edit_build_dev`) = **24.90 s** (verified `./blood-dev --version` hash changed `#d9b0b895` -> `#45bd716f`).
- **Linker finding (`rustc 1.100.1`):** `rustc 1.100.1` already uses **bundled `rust-lld 23.1.5` by default** on `x86_64-unknown-linux-gnu` (matching Blood's **Ubuntu LLD 23.1.6**). Comparing against GNU `ld 2.42` (`-C linker-features=-lld`) showed wall-clock times within steal-noise on this single-binary linear chain (**46.65 s** GNU `ld` vs **48.20 s** `rust-lld` at 1M LOC, with GNU `ld` using +143 MiB RSS).
- **Noisy-neighbor caveat:** This was a shared cloud VM. Even though every timed block started at `load_1m <= 0.42` (0 violations), total CPU steal across all timed invocations was **53,698 jiffies** (536.98 CPU-s across 8 vCPUs at `USER_HZ=100`: 41,376 matrix + 12,322 self-build). High-steal blocks are flagged directly in the tables below.

> **Honest Caveats**
>
> - **50-deep linear chain serializes Cargo:** The synthetic `large` workspace is a strict 50-package linear chain (`pkg_00 -> ... -> pkg_49 -> app`), so a mid-chain edit at `pkg_25` forces Cargo to run **26 crates serially** (`pkg_25`..`pkg_49` plus `app`). Real workspaces with wider dependency DAGs expose more cross-crate parallelism.
> - **Monomorphic `u64` functions only:** Generated workloads contain strictly monomorphic `u64` arithmetic functions — no generics/monomorphization, traits/interfaces, macros, async, or complex borrow-checking/type inference.
> - **`cargo test` lacked `--lib` (50 doctests included):** `warm_noop_test` invoked `cargo test --workspace` without `--lib`, so Cargo also ran/checked the 50 library-crate doctests on `large` (3 on `small`, 10 on `medium`). The single-test `body_edit_*_test_one` rows did pass `-p <pkg> --lib`.
> - **Unmatched dev debuginfo in `cold_build_dev`:** On `large`, `cold_build_dev` compared Blood without DWARF (`24.6 MiB` binary) against Cargo's default dev profile with debuginfo (`101.6 MiB` binary).
> - **First un-warmed edit after cold load not recorded:** Every warm edit row runs `1–2` warmup iterations before timed trials; the first un-warmed edit immediately after a cold `load` was not recorded in this pass.

## Workspace Shapes

Every synthetic workspace is generated deterministically by `gen_matrix.py` with a strict linear dependency chain `pkg_00 -> pkg_01 -> ... -> pkg_{P-1} -> app`, zero `unsafe`, zero external dependencies, and identical wrapping `u64` SplitMix64 + LCG arithmetic. Manifest files (`workspace.blood`, `package.blood`, `Cargo.toml`, `go.mod`) are excluded from source LOC.

| Scale | Chain `P` | Files/pkg | Pkg files | Functions | Unit tests | Blood LOC | Rust LOC | Go LOC | `pkg_mid` | `pkg_leaf` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|
| `small` | 3 | 1 | 3 | 24 | 51 | 206 | 195 | 204 | `pkg_01` | `pkg_02` |
| `medium` | 10 | 10 | 100 | 3,046 | 100 | 35,661 | 35,643 | 35,681 | `pkg_05` | `pkg_09` |
| `large` | 50 | 90 | 4,500 | 94,706 | 200 | 1,044,881 | 1,044,823 | 1,045,021 | `pkg_25` | `pkg_49` |
| `anomalyco/blood` bootstrap | 6 | — | 2,678 | — | — | 1,581,180 | — | — | — | — |

*Note: Go stores unit tests in separate `f00_test.go` files (`+P` source files total); Blood and Rust place tests inline in `f00.blood` / `lib.rs`. For `anomalyco/blood` `v0.0.17`, the full repository has 5,688 `.blood` files (3,203,486 non-blank LOC incl. manifests); the CI-canonical bootstrap closure staged via `tools/stage-bootstrap-ws.sh` (`std`, `compiler`, `pkg/{binfmt,core,diff,verify}`) has 2,678 source files and 1,581,180 non-blank LOC (1,690,402 total lines).*

## Environment & Methodology

| Component | Version / Configuration |
|---|---|
| OS / Kernel / Arch | Linux 6.12.115 `x86_64` (shared cloud VM) |
| CPU / RAM | AMD EPYC 9554P 64-Core Processor, 8 vCPUs (1 thread/core), 31 GiB RAM, `perf_event_paranoid=1`, `USER_HZ=100` |
| Blood | `0.0.17` (`#e0a1eb2f`, store vintage `#b1c459d8`), read-only bundled `std-store`, `BLOOD_CPU=x86-64-v3`, `BLOOD_JOBS=8`, `BLOOD_THREADS=8`, `BLOOD_DAEMON=0` |
| Blood C/Linker | Ubuntu `clang` 23.1.6, Ubuntu `LLD 23.1.6` (verified via `readelf -p .comment`) |
| Cargo / Rust | `cargo 1.100.1` (`3acc79c0c`), `rustc 1.100.1` (`20ddd0171`), LLVM 23.1.5, edition 2024, `CARGO_BUILD_JOBS=8`, `--offline`, release `RUSTFLAGS="-C target-cpu=x86-64-v3"` |
| Cargo Linker (primary) | Bundled `rust-lld` (`LLD 23.1.5`) — default on `x86_64-unknown-linux-gnu` in Rust 1.100.1 |
| Cargo Linker (GNU `ld` arm) | `GNU ld (GNU Binutils for Ubuntu) 2.42` via `RUSTFLAGS="-C linker-features=-lld"` |
| Cargo Clippy | Not installed for `stable-x86_64-unknown-linux-gnu` (`warm_noop_lint` recorded as `skipped`) |
| Go | `go1.27.4 linux/amd64`, `GOMAXPROCS=8`, `GOAMD64=v3`, internal `cmd/link` |
| Timing / RSS / Steal | `CLOCK_MONOTONIC` (ns), `os.wait4(pid, 0)` `ru_maxrss` (KiB), `/proc/stat` aggregate steal jiffies delta |
| Load gate | `load_1m <= 0.42` before every timed block (and before repeats > 5 s); **0 violations**; max `load_1m` before block = **0.419** |
| Cache isolation | Fresh `--db`, `BLOOD_CACHE_DIR`, `BLOOD_OBJ_CACHE`, `CARGO_TARGET_DIR`, `GOCACHE`, `GOPATH`, `GOMODCACHE`, `HOME`, `XDG_*` on every cold run |
| Trial counts | `small`: 1w+5r cold, 2w+5r warm · `medium`: 1w+3r · `large`: 0w+2r cold, 1w+2–3r warm (900 s timeout; Go 300 s) · `selfbuild`: 1r cold, 1w+2–3r warm |

**Important measurement caveats:**
1. **Peak RSS (`os.wait4`):** On Linux, `ru_maxrss` returns the maximum single-process RSS across the waited process and its children, not the instantaneous sum of concurrent child processes. Because Blood runs typechecking/codegen in-process while Cargo spawns separate `rustc` processes, Cargo's RSS reflects its largest single `rustc`/`ld` child.
2. **Go cold `GOCACHE`:** Go 1.20+ does not ship precompiled `.a` archives for `std`, so an empty `GOCACHE` rebuilds `std` packages (noticeable on `small` at 4.24 s).
3. **Go filtered test `(cached)`:** On `body_edit_*_test_one`, `TestLeaf0`/`TestMid0` assert `(editKernel(0) & 1) == 1`. Go constant-folded this expression after recompiling the package, yielding a content-identical test binary whose execution `go test` marked `(cached)` (Go still paid full package recompilation + test-binary relink: e.g. 220.8 ms vs 77.6 ms on `small`, 1.25 s vs 0.43 s on `large`). Blood and Cargo both genuinely re-executed the 1 selected test (`picked=1 executed=1 passed=1` / `1 passed`).
4. **Signature edits:** `sig_edit_mid_check` and `sig_edit_mid_build_dev` apply a *valid* return-type change (`u64 -> i64`) in `pkg_mid` plus the matching 1-line conversion in `pkg_{mid+1}` (exit 0, re-priming baseline `u64` between trials). `sig_edit_mid_break_check` applies a *strictly 1-line* unadapted return-type break in `pkg_mid` only (exit 1 for Blood, exit 101 for Cargo).

## Checksum Parity Verification

**Overall parity:** PASS (100% match across all 3 scales × 4 states, all 4 states distinct per scale)

| Scale | Baseline (6 arms) | `body_edit_leaf` (salt `200201`, 3 arms) | `body_edit_mid` (salt `200301`, 3 arms) | `sig_edit_mid` (salt `200401`, 3 arms) |
|---|---|---|---|---|
| `small` | `15592698432115153403` (6/6) | `3698663164502768503` (3/3) | `16701946525265336683` (3/3) | `1894759357388921513` (3/3) |
| `medium` | `12515379448214097616` (6/6) | `11528410383945670352` (3/3) | `8303914920341571280` (3/3) | `12047227495406274480` (3/3) |
| `large` | `10953182600788936536` (6/6) | `16831149377509820712` (3/3) | `11484341796843527000` (3/3) | `16812750061883726120` (3/3) |

## Scaling Trajectory (`small` -> `medium` -> `large`)

| Workflow | Blood (`S` / `M` / `L`) | Cargo `rust-lld` (`S` / `M` / `L`) | Go (`S` / `M` / `L`) | Blood vs Cargo (`S` / `M` / `L`) |
|---|---|---|---|---|
| `cold_check` | 302.1 ms / 786.3 ms / 18.46 s | 215.4 ms / 1.94 s / 39.04 s | — / — / — | 1/1.40× / **2.47×** / **2.11×** |
| `cold_build_dev` | 614.6 ms / 1.50 s / 37.71 s | 493.1 ms / 2.22 s / 48.20 s | 4.24 s / 4.98 s / 34.20 s | 1/1.25× / **1.48×** / **1.28×** |
| `cold_build_release` | 942.9 ms / 2.63 s / 62.46 s | 295.4 ms / 1.95 s / 41.80 s | — / — / — | 1/3.19× / 1/1.35× / 1/1.49× |
| `warm_noop_check` | 5.2 ms / 6.2 ms / 28.1 ms | 75.3 ms / 32.8 ms / 179.2 ms | — / — / — | **14.4×** / **5.32×** / **6.38×** |
| `warm_noop_build_dev` | 7.9 ms / 10.3 ms / 59.2 ms | 28.9 ms / 57.3 ms / 64.4 ms | 85.9 ms / 41.1 ms / 294.0 ms | **3.66×** / **5.56×** / **1.09×** |
| `warm_noop_test` | 8.7 ms / 10.1 ms / 46.7 ms | 286.6 ms / 664.8 ms / 14.18 s | 77.6 ms / 86.3 ms / 427.4 ms | **32.9×** / **65.7×** / **303.6×** |
| `comment_edit_check` | 20.1 ms / 18.9 ms / 50.4 ms | 158.1 ms / 419.2 ms / 7.93 s | — / — / — | **7.88×** / **22.2×** / **157.3×** |
| `comment_edit_build_dev` | 51.5 ms / 78.6 ms / 1.41 s | 193.0 ms / 415.2 ms / 7.05 s | 50.1 ms / 225.4 ms / 865.4 ms | **3.75×** / **5.28×** / **5.00×** |
| `body_edit_leaf_check` | 33.5 ms / 37.9 ms / 77.8 ms | 90.0 ms / 130.6 ms / 541.2 ms | — / — / — | **2.69×** / **3.45×** / **6.95×** |
| `body_edit_mid_check` | 33.6 ms / 37.1 ms / 80.5 ms | 130.4 ms / 446.0 ms / 7.57 s | — / — / — | **3.88×** / **12.0×** / **94.0×** |
| `body_edit_leaf_build_dev` | 245.5 ms / 552.8 ms / 9.48 s | 153.5 ms / 322.6 ms / 742.9 ms | 152.3 ms / 255.1 ms / 1.46 s | 1/1.60× / 1/1.71× / 1/12.76× |
| `body_edit_mid_build_dev` | 242.5 ms / 601.3 ms / 11.26 s | 212.9 ms / 651.9 ms / 7.37 s | 151.0 ms / 450.1 ms / 2.43 s | 1/1.14× / **1.08×** / 1/1.53× |
| `body_edit_leaf_test_one` | 342.4 ms / 297.4 ms / 1.06 s | 150.7 ms / 197.5 ms / 667.3 ms | 220.8 ms / 506.2 ms / 1.25 s | 1/2.27× / 1/1.51× / 1/1.58× |
| `body_edit_mid_test_one` | 320.7 ms / 414.0 ms / 972.8 ms | 162.2 ms / 348.6 ms / 811.8 ms | 274.2 ms / 354.1 ms / 1.23 s | 1/1.98× / 1/1.19× / 1/1.20× |
| `sig_edit_mid_check` | 36.7 ms / 48.3 ms / 74.8 ms | 143.3 ms / 402.6 ms / 7.43 s | — / — / — | **3.91×** / **8.34×** / **99.3×** |
| `sig_edit_mid_break_check` | 58.5 ms / 66.8 ms / 455.8 ms | 119.4 ms / 178.1 ms / 573.7 ms | — / — / — | **2.04×** / **2.67×** / **1.26×** |
| `sig_edit_mid_build_dev` | 394.4 ms / 873.2 ms / 14.56 s | 180.2 ms / 521.5 ms / 7.39 s | 181.1 ms / 488.4 ms / 2.75 s | 1/2.19× / 1/1.67× / 1/1.97× |

*In the ratio column, `> 1×` (bold) means Blood is faster; `1/N×` means Blood is `N×` slower.*

## Detailed Results: Small Scale (3 pkgs, 3 pkg files, 24 fns, ~206 LOC, 51 tests)

| Workflow | Arm | Runs | Median | Min – Max | Peak RSS (MiB) | Steal (jiffies) | Exit | `load_1m` before -> after |
|---|---|---:|---:|---:|---:|---:|---|---|
| `cold_load` | `blood` | 5 | 316.3 ms | 263.6 ms – 344.3 ms | 97 | 41 | `0` | 0.12 -> 0.12 |
| `cold_check` | `blood` | 5 | 302.1 ms | 281.1 ms – 420.5 ms | 97 | 53 | `0` | 0.12 -> 0.19 |
| `cold_check` | `cargo` | 5 | 215.4 ms | 173.1 ms – 218.3 ms | 79 | 21 | `0` | 0.41 -> 0.41 |
| `cold_build_dev` | `blood` | 5 | 614.6 ms | 557.7 ms – 745.5 ms | 202 | 101 | `0` | 0.26 -> 0.26 |
| `cold_build_dev` | `cargo` | 5 | 493.1 ms | 440.1 ms – 680.8 ms | 98 | 558 ⚠ | `0` | 0.39 -> 0.52 |
| `cold_build_dev` | `cargo_gnuld` | 5 | 362.9 ms | 327.0 ms – 751.1 ms | 101 | 232 | `0` | 0.39 -> 0.60 |
| `cold_build_dev` | `go` | 5 | 4.24 s | 3.89 s – 5.37 s | 280 | 773 ⚠ | `0` | 0.41 -> 0.47 |
| `cold_build_release` | `blood` | 5 | 942.9 ms | 874.3 ms – 1.11 s | 216 | 121 | `0` | 0.19 -> 0.26 |
| `cold_build_release` | `cargo` | 5 | 295.4 ms | 236.3 ms – 307.0 ms | 91 | 71 | `0` | 0.41 -> 0.70 |
| `warm_noop_check` | `blood` | 5 | 5.2 ms | 3.5 ms – 5.9 ms | 19 | 0 | `0` | 0.26 -> 0.26 |
| `warm_noop_check` | `cargo` | 5 | 75.3 ms | 34.3 ms – 107.8 ms | 19 | 65 | `0` | 0.40 -> 0.40 |
| `warm_noop_build_dev` | `blood` | 5 | 7.9 ms | 7.3 ms – 9.9 ms | 23 | 0 | `0` | 0.32 -> 0.32 |
| `warm_noop_build_dev` | `cargo` | 5 | 28.9 ms | 27.1 ms – 29.3 ms | 19 | 10 | `0` | 0.40 -> 0.40 |
| `warm_noop_build_dev` | `go` | 5 | 85.9 ms | 44.8 ms – 157.0 ms | 22 | 60 | `0` | 0.40 -> 0.40 |
| `warm_noop_test` | `blood` | 5 | 8.7 ms | 8.0 ms – 9.4 ms | 19 | 0 | `0` | 0.32 -> 0.32 |
| `warm_noop_test` | `cargo` | 5 | 286.6 ms | 241.3 ms – 486.6 ms | 63 | 253 | `0` | 0.40 -> 0.53 |
| `warm_noop_test` | `go` | 5 | 77.6 ms | 67.4 ms – 96.9 ms | 26 | 16 | `0` | 0.40 -> 0.52 |
| `warm_noop_lint` | `cargo` | 0 | skipped | — | — | 0 | — | — |
| `warm_noop_lint_bare` | `blood` | 5 | 5.6 ms | 5.2 ms – 6.5 ms | 20 | 0 | `0` | 0.32 -> 0.32 |
| `warm_noop_lint_scoped` | `blood` | 5 | 4.3 ms | 3.7 ms – 5.1 ms | 19 | 0 | `0` | 0.32 -> 0.32 |
| `comment_edit_check` | `blood` | 5 | 20.1 ms | 18.8 ms – 46.2 ms | 28 | 4 | `0` | 0.32 -> 0.32 |
| `comment_edit_check` | `cargo` | 5 | 158.1 ms | 138.1 ms – 223.3 ms | 63 | 62 | `0` | 0.41 -> 0.41 |
| `comment_edit_build_dev` | `blood` | 5 | 51.5 ms | 43.8 ms – 56.9 ms | 50 | 2 | `0` | 0.32 -> 0.32 |
| `comment_edit_build_dev` | `cargo` | 5 | 193.0 ms | 136.3 ms – 349.2 ms | 74 | 80 | `0` | 0.41 -> 0.41 |
| `comment_edit_build_dev` | `go` | 5 | 50.1 ms | 41.6 ms – 60.9 ms | 23 | 8 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_check` | `blood` | 5 | 33.5 ms | 29.2 ms – 146.3 ms | 39 | 0 | `0` | 0.32 -> 0.32 |
| `body_edit_leaf_check` | `cargo` | 5 | 90.0 ms | 86.6 ms – 97.7 ms | 77 | 9 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_check_json` | `blood` | 5 | 60.9 ms | 49.8 ms – 112.9 ms | 39 | 23 | `0` | 0.32 -> 0.32 |
| `body_edit_leaf_build_dev` | `blood` | 5 | 245.5 ms | 225.2 ms – 308.1 ms | 131 | 15 | `0` | 0.32 -> 0.32 |
| `body_edit_leaf_build_dev` | `cargo` | 5 | 153.5 ms | 122.0 ms – 230.6 ms | 89 | 51 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_build_dev` | `go` | 5 | 152.3 ms | 139.9 ms – 177.8 ms | 61 | 4 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_test_one` | `blood` | 5 | 342.4 ms | 318.4 ms – 388.9 ms | 155 | 56 | `0` | 0.32 -> 0.37 |
| `body_edit_leaf_test_one` | `cargo` | 5 | 150.7 ms | 130.1 ms – 173.2 ms | 115 | 33 | `0` | 0.38 -> 0.38 |
| `body_edit_leaf_test_one` | `go` | 5 | 220.8 ms | 202.8 ms – 240.6 ms | 86 | 7 | `0` | 0.41 -> 0.41 |
| `body_edit_mid_check` | `blood` | 5 | 33.6 ms | 32.1 ms – 38.4 ms | 39 | 0 | `0` | 0.37 -> 0.37 |
| `body_edit_mid_check` | `cargo` | 5 | 130.4 ms | 106.7 ms – 149.0 ms | 77 | 19 | `0` | 0.38 -> 0.38 |
| `body_edit_mid_check_json` | `blood` | 5 | 32.4 ms | 31.1 ms – 36.7 ms | 40 | 1 | `0` | 0.37 -> 0.37 |
| `body_edit_mid_build_dev` | `blood` | 5 | 242.5 ms | 219.2 ms – 271.2 ms | 131 | 16 | `0` | 0.37 -> 0.37 |
| `body_edit_mid_build_dev` | `cargo` | 5 | 212.9 ms | 186.0 ms – 241.7 ms | 89 | 81 | `0` | 0.38 -> 0.38 |
| `body_edit_mid_build_dev` | `cargo_gnuld` | 5 | 428.3 ms | 334.9 ms – 456.1 ms | 88 | 195 | `0` | 0.39 -> 0.39 |
| `body_edit_mid_build_dev` | `go` | 5 | 151.0 ms | 142.1 ms – 184.2 ms | 61 | 6 | `0` | 0.41 -> 0.61 |
| `body_edit_mid_test_one` | `blood` | 5 | 320.7 ms | 261.0 ms – 556.3 ms | 155 | 80 | `0` | 0.37 -> 0.42 |
| `body_edit_mid_test_one` | `cargo` | 5 | 162.2 ms | 108.0 ms – 342.3 ms | 114 | 81 | `0` | 0.38 -> 0.38 |
| `body_edit_mid_test_one` | `go` | 5 | 274.2 ms | 248.8 ms – 311.6 ms | 85 | 31 | `0` | 0.40 -> 0.40 |
| `body_edit_mid_lint_bare` | `blood` | 5 | 143.7 ms | 127.3 ms – 248.7 ms | 85 | 2 | `0` | 0.39 -> 0.39 |
| `body_edit_mid_lint_scoped` | `blood` | 5 | 74.7 ms | 71.3 ms – 94.6 ms | 57 | 2 | `0` | 0.39 -> 0.39 |
| `body_edit_mid_cbl` | `blood` | 5 | 388.0 ms | 354.9 ms – 481.5 ms | 131 | 38 | `0` | 0.39 -> 0.44 |
| `body_edit_mid_cbl_scoped` | `blood` | 5 | 327.4 ms | 301.2 ms – 439.5 ms | 131 | 21 | `0` | 0.40 -> 0.40 |
| `sig_edit_mid_check` | `blood` | 5 | 36.7 ms | 31.4 ms – 39.0 ms | 41 | 0 | `0` | 0.40 -> 0.40 |
| `sig_edit_mid_check` | `cargo` | 5 | 143.3 ms | 102.8 ms – 170.5 ms | 78 | 32 | `0` | 0.35 -> 0.35 |
| `sig_edit_mid_break_check` | `blood` | 5 | 58.5 ms | 44.4 ms – 85.6 ms | 54 | 12 | `1` | 0.41 -> 0.41 |
| `sig_edit_mid_break_check` | `cargo` | 5 | 119.4 ms | 94.9 ms – 365.2 ms | 103 | 97 | `101` | 0.39 -> 0.39 |
| `sig_edit_mid_build_dev` | `blood` | 5 | 394.4 ms | 326.6 ms – 555.7 ms | 159 | 158 | `0` | 0.40 -> 0.45 |
| `sig_edit_mid_build_dev` | `cargo` | 5 | 180.2 ms | 152.1 ms – 214.3 ms | 91 | 44 | `0` | 0.35 -> 0.64 |
| `sig_edit_mid_build_dev` | `go` | 5 | 181.1 ms | 157.1 ms – 237.2 ms | 61 | 19 | `0` | 0.40 -> 0.45 |

## Detailed Results: Medium Scale (10 pkgs, 100 pkg files, 3,046 fns, ~35.7k LOC, 100 tests)

| Workflow | Arm | Runs | Median | Min – Max | Peak RSS (MiB) | Steal (jiffies) | Exit | `load_1m` before -> after |
|---|---|---:|---:|---:|---:|---:|---|---|
| `cold_load` | `blood` | 3 | 826.2 ms | 819.4 ms – 1.20 s | 181 | 342 | `0` | 0.30 -> 0.35 |
| `cold_check` | `blood` | 3 | 786.3 ms | 739.7 ms – 816.9 ms | 179 | 123 | `0` | 0.35 -> 0.97 |
| `cold_check` | `cargo` | 3 | 1.94 s | 1.69 s – 2.00 s | 95 | 92 | `0` | 0.39 -> 0.44 |
| `cold_build_dev` | `blood` | 3 | 1.50 s | 1.36 s – 1.63 s | 282 | 121 | `0` | 0.41 -> 0.46 |
| `cold_build_dev` | `cargo` | 3 | 2.22 s | 2.00 s – 2.36 s | 118 | 293 | `0` | 0.42 -> 0.62 |
| `cold_build_dev` | `cargo_gnuld` | 3 | 2.18 s | 1.84 s – 2.48 s | 119 | 273 | `0` | 0.39 -> 0.36 |
| `cold_build_dev` | `go` | 3 | 4.98 s | 4.72 s – 5.03 s | 266 | 889 ⚠ | `0` | 0.42 -> 0.62 |
| `cold_build_release` | `blood` | 3 | 2.63 s | 2.56 s – 2.65 s | 293 | 274 | `0` | 0.42 -> 0.88 |
| `cold_build_release` | `cargo` | 3 | 1.95 s | 1.93 s – 2.23 s | 107 | 213 | `0` | 0.40 -> 0.69 |
| `warm_noop_check` | `blood` | 3 | 6.2 ms | 5.0 ms – 6.2 ms | 19 | 0 | `0` | 0.39 -> 0.39 |
| `warm_noop_check` | `cargo` | 3 | 32.8 ms | 32.7 ms – 34.1 ms | 19 | 13 | `0` | 0.40 -> 0.40 |
| `warm_noop_build_dev` | `blood` | 3 | 10.3 ms | 8.4 ms – 11.3 ms | 23 | 1 | `0` | 0.39 -> 0.39 |
| `warm_noop_build_dev` | `cargo` | 3 | 57.3 ms | 42.1 ms – 100.4 ms | 18 | 27 | `0` | 0.40 -> 0.40 |
| `warm_noop_build_dev` | `go` | 3 | 41.1 ms | 40.1 ms – 57.6 ms | 22 | 1 | `0` | 0.41 -> 0.41 |
| `warm_noop_test` | `blood` | 3 | 10.1 ms | 9.2 ms – 10.5 ms | 19 | 0 | `0` | 0.39 -> 0.39 |
| `warm_noop_test` | `cargo` | 3 | 664.8 ms | 535.5 ms – 701.9 ms | 70 | 58 | `0` | 0.40 -> 0.45 |
| `warm_noop_test` | `go` | 3 | 86.3 ms | 77.8 ms – 92.8 ms | 27 | 6 | `0` | 0.41 -> 0.41 |
| `warm_noop_lint` | `cargo` | 0 | skipped | — | — | 0 | — | — |
| `warm_noop_lint_bare` | `blood` | 3 | 7.1 ms | 6.5 ms – 7.2 ms | 20 | 0 | `0` | 0.39 -> 0.39 |
| `warm_noop_lint_scoped` | `blood` | 3 | 5.9 ms | 5.4 ms – 6.2 ms | 19 | 0 | `0` | 0.39 -> 0.39 |
| `comment_edit_check` | `blood` | 3 | 18.9 ms | 18.0 ms – 21.3 ms | 27 | 1 | `0` | 0.39 -> 0.39 |
| `comment_edit_check` | `cargo` | 3 | 419.2 ms | 389.3 ms – 450.7 ms | 73 | 22 | `0` | 0.41 -> 0.41 |
| `comment_edit_build_dev` | `blood` | 3 | 78.6 ms | 74.8 ms – 82.0 ms | 59 | 1 | `0` | 0.39 -> 0.39 |
| `comment_edit_build_dev` | `cargo` | 3 | 415.2 ms | 370.2 ms – 453.8 ms | 78 | 31 | `0` | 0.41 -> 0.41 |
| `comment_edit_build_dev` | `go` | 3 | 225.4 ms | 173.0 ms – 374.4 ms | 71 | 107 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_check` | `blood` | 3 | 37.9 ms | 33.9 ms – 41.0 ms | 41 | 0 | `0` | 0.39 -> 0.39 |
| `body_edit_leaf_check` | `cargo` | 3 | 130.6 ms | 116.4 ms – 139.1 ms | 86 | 3 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_check_json` | `blood` | 3 | 53.1 ms | 41.4 ms – 151.3 ms | 42 | 1 | `0` | 0.39 -> 0.39 |
| `body_edit_leaf_build_dev` | `blood` | 3 | 552.8 ms | 543.2 ms – 633.9 ms | 195 | 65 | `0` | 0.39 -> 0.44 |
| `body_edit_leaf_build_dev` | `cargo` | 3 | 322.6 ms | 246.1 ms – 340.1 ms | 105 | 79 | `0` | 0.42 -> 0.42 |
| `body_edit_leaf_build_dev` | `go` | 3 | 255.1 ms | 251.8 ms – 256.5 ms | 75 | 3 | `0` | 0.39 -> 0.39 |
| `body_edit_leaf_test_one` | `blood` | 3 | 297.4 ms | 288.8 ms – 303.4 ms | 164 | 2 | `0` | 0.40 -> 0.40 |
| `body_edit_leaf_test_one` | `cargo` | 3 | 197.5 ms | 186.2 ms – 236.5 ms | 123 | 36 | `0` | 0.42 -> 0.42 |
| `body_edit_leaf_test_one` | `go` | 3 | 506.2 ms | 376.9 ms – 539.2 ms | 90 | 121 | `0` | 0.39 -> 0.39 |
| `body_edit_mid_check` | `blood` | 3 | 37.1 ms | 36.1 ms – 43.2 ms | 40 | 0 | `0` | 0.40 -> 0.40 |
| `body_edit_mid_check` | `cargo` | 3 | 446.0 ms | 427.0 ms – 851.2 ms | 86 | 96 | `0` | 0.42 -> 0.46 |
| `body_edit_mid_check_json` | `blood` | 3 | 45.0 ms | 41.9 ms – 46.5 ms | 41 | 1 | `0` | 0.40 -> 0.40 |
| `body_edit_mid_build_dev` | `blood` | 3 | 601.3 ms | 459.5 ms – 659.2 ms | 197 | 36 | `0` | 0.40 -> 0.40 |
| `body_edit_mid_build_dev` | `cargo` | 3 | 651.9 ms | 512.5 ms – 912.2 ms | 103 | 340 | `0` | 0.39 -> 0.39 |
| `body_edit_mid_build_dev` | `cargo_gnuld` | 3 | 641.1 ms | 593.1 ms – 658.3 ms | 104 | 36 | `0` | 0.41 -> 0.41 |
| `body_edit_mid_build_dev` | `go` | 3 | 450.1 ms | 428.0 ms – 452.5 ms | 75 | 42 | `0` | 0.39 -> 0.39 |
| `body_edit_mid_test_one` | `blood` | 3 | 414.0 ms | 355.7 ms – 647.9 ms | 164 | 78 | `0` | 0.41 -> 0.41 |
| `body_edit_mid_test_one` | `cargo` | 3 | 348.6 ms | 278.3 ms – 364.2 ms | 123 | 125 | `0` | 0.39 -> 0.39 |
| `body_edit_mid_test_one` | `go` | 3 | 354.1 ms | 342.0 ms – 438.1 ms | 88 | 40 | `0` | 0.39 -> 0.35 |
| `body_edit_mid_lint_bare` | `blood` | 3 | 494.8 ms | 474.0 ms – 508.0 ms | 144 | 2 | `0` | 0.41 -> 0.41 |
| `body_edit_mid_lint_scoped` | `blood` | 3 | 166.0 ms | 161.4 ms – 175.2 ms | 84 | 4 | `0` | 0.41 -> 0.54 |
| `body_edit_mid_cbl` | `blood` | 3 | 1.33 s | 1.08 s – 1.46 s | 196 | 154 | `0` | 0.39 -> 0.39 |
| `body_edit_mid_cbl_scoped` | `blood` | 3 | 781.4 ms | 765.1 ms – 947.9 ms | 196 | 81 | `0` | 0.40 -> 0.40 |
| `sig_edit_mid_check` | `blood` | 3 | 48.3 ms | 42.0 ms – 50.7 ms | 42 | 0 | `0` | 0.40 -> 0.40 |
| `sig_edit_mid_check` | `cargo` | 3 | 402.6 ms | 393.7 ms – 576.6 ms | 88 | 26 | `0` | 0.41 -> 0.41 |
| `sig_edit_mid_break_check` | `blood` | 3 | 66.8 ms | 64.9 ms – 69.5 ms | 64 | 2 | `1` | 0.39 -> 0.39 |
| `sig_edit_mid_break_check` | `cargo` | 3 | 178.1 ms | 159.8 ms – 188.5 ms | 111 | 10 | `101` | 0.37 -> 0.42 |
| `sig_edit_mid_build_dev` | `blood` | 3 | 873.2 ms | 788.2 ms – 1.25 s | 261 | 210 | `0` | 0.41 -> 0.46 |
| `sig_edit_mid_build_dev` | `cargo` | 3 | 521.5 ms | 400.5 ms – 595.5 ms | 107 | 100 | `0` | 0.37 -> 0.37 |
| `sig_edit_mid_build_dev` | `go` | 3 | 488.4 ms | 459.8 ms – 559.5 ms | 75 | 28 | `0` | 0.35 -> 0.35 |

## Detailed Results: Large Scale (50 pkgs, 4,500 pkg files, 94,706 fns, ~1.045M LOC, 200 tests)

| Workflow | Arm | Runs | Median | Min – Max | Peak RSS (MiB) | Steal (jiffies) | Exit | `load_1m` before -> after |
|---|---|---:|---:|---:|---:|---:|---|---|
| `cold_load` | `blood` | 2 | 14.03 s | 12.64 s – 15.42 s | 2,015 | 795 ⚠ | `0` | 0.23 -> 0.48 |
| `cold_check` | `blood` | 2 | 18.46 s | 14.68 s – 22.24 s | 1,969 | 3,332 ⚠ | `0` | 0.41 -> 1.33 |
| `cold_check` | `cargo` | 2 | 39.04 s | 38.05 s – 40.03 s | 179 | 150 | `0` | 0.20 -> 0.67 |
| `cold_build_dev` | `blood` | 2 | 37.71 s | 33.65 s – 41.78 s | 3,094 | 3,629 ⚠ | `0` | 0.39 -> 1.56 |
| `cold_build_dev` | `cargo` | 2 | 48.20 s | 47.28 s – 49.13 s | 425 | 2,743 ⚠ | `0` | 0.41 -> 1.24 |
| `cold_build_dev` | `cargo_gnuld` | 2 | 46.65 s | 46.35 s – 46.96 s | 568 | 1,101 ⚠ | `0` | 0.38 -> 0.83 |
| `cold_build_dev` | `go` | 2 | 34.20 s | 32.77 s – 35.63 s | 450 | 2,181 ⚠ | `0` | 0.39 -> 1.75 |
| `cold_build_release` | `blood` | 2 | 62.46 s | 61.05 s – 63.87 s | 3,743 | 10,071 ⚠ | `0` | 0.41 -> 3.37 |
| `cold_build_release` | `cargo` | 2 | 41.80 s | 41.69 s – 41.92 s | 208 | 1,781 ⚠ | `0` | 0.39 -> 1.84 |
| `warm_noop_check` | `blood` | 3 | 28.1 ms | 22.1 ms – 31.1 ms | 23 | 0 | `0` | 0.41 -> 0.41 |
| `warm_noop_check` | `cargo` | 3 | 179.2 ms | 170.3 ms – 208.3 ms | 22 | 7 | `0` | 0.39 -> 0.39 |
| `warm_noop_build_dev` | `blood` | 3 | 59.2 ms | 59.0 ms – 66.2 ms | 27 | 8 | `0` | 0.39 -> 0.39 |
| `warm_noop_build_dev` | `cargo` | 3 | 64.4 ms | 47.0 ms – 73.9 ms | 23 | 3 | `0` | 0.39 -> 0.39 |
| `warm_noop_build_dev` | `go` | 3 | 294.0 ms | 210.9 ms – 436.3 ms | 29 | 138 | `0` | 0.39 -> 0.39 |
| `warm_noop_test` | `blood` | 3 | 46.7 ms | 45.2 ms – 60.9 ms | 20 | 10 | `0` | 0.41 -> 0.41 |
| `warm_noop_test` | `cargo` | 3 | 14.18 s | 13.21 s – 15.80 s | 112 | 1,203 ⚠ | `0` | 0.41 -> 0.70 |
| `warm_noop_test` | `go` | 3 | 427.4 ms | 383.4 ms – 536.6 ms | 40 | 70 | `0` | 0.39 -> 0.39 |
| `warm_noop_lint` | `cargo` | 0 | skipped | — | — | 0 | — | — |
| `warm_noop_lint_bare` | `blood` | 3 | 25.0 ms | 21.1 ms – 29.8 ms | 25 | 0 | `0` | 0.39 -> 0.39 |
| `warm_noop_lint_scoped` | `blood` | 3 | 20.7 ms | 20.5 ms – 27.1 ms | 23 | 0 | `0` | 0.39 -> 0.39 |
| `comment_edit_check` | `blood` | 3 | 50.4 ms | 47.9 ms – 58.8 ms | 39 | 0 | `0` | 0.39 -> 0.39 |
| `comment_edit_check` | `cargo` | 3 | 7.93 s | 7.34 s – 8.04 s | 131 | 274 | `0` | 0.39 -> 0.62 |
| `comment_edit_build_dev` | `blood` | 3 | 1.41 s | 1.38 s – 1.43 s | 515 | 15 | `0` | 0.39 -> 0.44 |
| `comment_edit_build_dev` | `cargo` | 3 | 7.05 s | 6.61 s – 7.42 s | 424 | 965 ⚠ | `0` | 0.40 -> 1.25 |
| `comment_edit_build_dev` | `go` | 3 | 865.4 ms | 841.3 ms – 1.05 s | 160 | 78 | `0` | 0.39 -> 1.00 |
| `body_edit_leaf_check` | `blood` | 3 | 77.8 ms | 74.5 ms – 80.9 ms | 53 | 0 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_check` | `cargo` | 3 | 541.2 ms | 518.6 ms – 603.0 ms | 148 | 20 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_check_json` | `blood` | 3 | 115.8 ms | 114.7 ms – 821.1 ms | 87 | 4 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_build_dev` | `blood` | 2 | 9.48 s | 9.10 s – 9.86 s | 1,699 | 291 | `0` | 0.41 -> 0.54 |
| `body_edit_leaf_build_dev` | `cargo` | 3 | 742.9 ms | 678.1 ms – 791.0 ms | 425 | 28 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_build_dev` | `go` | 3 | 1.46 s | 1.33 s – 1.50 s | 448 | 30 | `0` | 0.40 -> 0.45 |
| `body_edit_leaf_test_one` | `blood` | 3 | 1.06 s | 1.01 s – 1.06 s | 288 | 34 | `0` | 0.41 -> 0.41 |
| `body_edit_leaf_test_one` | `cargo` | 3 | 667.3 ms | 639.8 ms – 693.8 ms | 386 | 58 | `0` | 0.41 -> 0.45 |
| `body_edit_leaf_test_one` | `go` | 3 | 1.25 s | 1.22 s – 1.49 s | 228 | 93 | `0` | 0.41 -> 0.41 |
| `body_edit_mid_check` | `blood` | 3 | 80.5 ms | 75.8 ms – 88.5 ms | 53 | 1 | `0` | 0.41 -> 0.41 |
| `body_edit_mid_check` | `cargo` | 3 | 7.57 s | 7.23 s – 8.28 s | 144 | 171 | `0` | 0.41 -> 0.65 |
| `body_edit_mid_check_json` | `blood` | 3 | 120.2 ms | 113.3 ms – 130.7 ms | 86 | 3 | `0` | 0.41 -> 0.41 |
| `body_edit_mid_build_dev` | `blood` | 3 | 11.26 s | 10.44 s – 12.30 s | 1,698 | 880 ⚠ | `0` | 0.42 -> 1.05 |
| `body_edit_mid_build_dev` | `cargo` | 3 | 7.37 s | 7.19 s – 7.86 s | 424 | 705 ⚠ | `0` | 0.40 -> 1.81 |
| `body_edit_mid_build_dev` | `go` | 3 | 2.43 s | 2.06 s – 2.46 s | 453 | 211 | `0` | 0.39 -> 0.60 |
| `body_edit_mid_test_one` | `blood` | 3 | 972.8 ms | 970.5 ms – 1.04 s | 281 | 11 | `0` | 0.42 -> 0.42 |
| `body_edit_mid_test_one` | `cargo` | 3 | 811.8 ms | 784.2 ms – 939.2 ms | 230 | 209 | `0` | 0.40 -> 0.40 |
| `body_edit_mid_test_one` | `go` | 3 | 1.23 s | 1.19 s – 1.35 s | 157 | 177 | `0` | 0.39 -> 0.44 |
| `body_edit_mid_lint_bare` | `blood` | 3 | 13.74 s | 13.42 s – 14.32 s | 1,432 | 62 | `0` | 0.39 -> 0.69 |
| `body_edit_mid_lint_scoped` | `blood` | 3 | 1.91 s | 1.83 s – 1.99 s | 661 | 13 | `0` | 0.41 -> 0.46 |
| `body_edit_mid_cbl` | `blood` | 2 | 21.65 s | 21.27 s – 22.03 s | 1,696 | 95 | `0` | 0.42 -> 1.04 |
| `body_edit_mid_cbl_scoped` | `blood` | 3 | 10.27 s | 10.19 s – 10.78 s | 1,698 | 352 | `0` | 0.41 -> 0.72 |
| `sig_edit_mid_check` | `blood` | 3 | 74.8 ms | 65.1 ms – 76.1 ms | 53 | 0 | `0` | 0.39 -> 0.39 |
| `sig_edit_mid_check` | `cargo` | 3 | 7.43 s | 7.30 s – 7.50 s | 144 | 79 | `0` | 0.40 -> 0.62 |
| `sig_edit_mid_break_check` | `blood` | 3 | 455.8 ms | 441.6 ms – 502.7 ms | 321 | 1 | `1` | 0.39 -> 0.39 |
| `sig_edit_mid_break_check` | `cargo` | 3 | 573.7 ms | 532.6 ms – 584.6 ms | 157 | 6 | `101` | 0.41 -> 0.58 |
| `sig_edit_mid_build_dev` | `blood` | 3 | 14.56 s | 14.17 s – 15.15 s | 2,649 | 330 | `0` | 0.40 -> 0.67 |
| `sig_edit_mid_build_dev` | `cargo` | 3 | 7.39 s | 7.27 s – 8.55 s | 426 | 594 ⚠ | `0` | 0.39 -> 0.52 |
| `sig_edit_mid_build_dev` | `go` | 3 | 2.75 s | 2.46 s – 2.76 s | 453 | 91 | `0` | 0.40 -> 1.14 |

## Blood-Specific Breakdowns

### 1. Compact vs `--json` Check Overhead (`body_edit`)

| Scale | Leaf compact | Leaf `--json` | Delta | Mid compact | Mid `--json` | Delta |
|---|---:|---:|---:|---:|---:|---:|
| `small` | 33.5 ms | 60.9 ms | +27.4 ms | 33.6 ms | 32.4 ms | -1.2 ms |
| `medium` | 37.9 ms | 53.1 ms | +15.2 ms | 37.1 ms | 45.0 ms | +7.9 ms |
| `large` | 77.8 ms | 115.8 ms | +37.9 ms | 80.5 ms | 120.2 ms | +39.7 ms |

### 2. Sequential `check -> build --dev -> lint` (`body_edit_mid_cbl`)

| Scale | Variant | Total median | `check` stage | `build --dev` stage | `lint` stage |
|---|---|---:|---:|---:|---:|
| `small` | Bare `lint` | **388.0 ms** | 35.4 ms | 235.6 ms | 118.0 ms |
| `small` | Scoped `lint pkg_mid/` | **327.4 ms** | 34.1 ms | 214.3 ms | 77.1 ms |
| `medium` | Bare `lint` | **1.33 s** | 44.3 ms | 745.9 ms | 488.3 ms |
| `medium` | Scoped `lint pkg_mid/` | **781.4 ms** | 55.0 ms | 595.2 ms | 143.2 ms |
| `large` | Bare `lint` | **21.65 s** | 88.5 ms | 8.90 s | 12.66 s |
| `large` | Scoped `lint pkg_mid/` | **10.27 s** | 91.5 ms | 9.36 s | 813.7 ms |

### 3. Cargo Linker Comparison: Default `rust-lld 23.1.5` vs GNU `ld 2.42`

| Scale | Workflow | `rust-lld 23.1.5` (default) | Steal | RSS (MiB) | GNU `ld 2.42` (`-C linker-features=-lld`) | Steal | RSS (MiB) |
|---|---|---:|---:|---:|---:|---:|---:|
| `small` | `cold_build_dev` | 493.1 ms | 558 | 98 | 362.9 ms | 232 | 101 |
| `small` | `body_edit_mid_build_dev` | 212.9 ms | 81 | 89 | 428.3 ms | 195 | 88 |
| `medium` | `cold_build_dev` | 2.22 s | 293 | 118 | 2.18 s | 273 | 119 |
| `medium` | `body_edit_mid_build_dev` | 651.9 ms | 340 | 103 | 641.1 ms | 36 | 104 |
| `large` | `cold_build_dev` | 48.20 s | 2,743 | 425 | 46.65 s | 1,101 | 568 |

*In `small` `cold_build_dev`, `rust-lld` experienced a 558-jiffy steal burst (vs 232 for GNU `ld`); on `body_edit_mid_build_dev`, `rust-lld` was 2.01× faster (213.0 ms vs 428.3 ms). On `medium` and `large`, sequential 10- and 50-crate compilation dominates wall time over linking the single `app` binary; GNU `ld` used 143 MiB more peak RSS at 1.045M LOC (568 vs 425 MiB).*

## `anomalyco/blood` `v0.0.17` Self-Build (`--dev`)

Staged from tag `v0.0.17` (`2e8cd6bb41ad93468c0dec6d35b1355393e0ce77`) using `tools/stage-bootstrap-ws.sh` (`std`, `compiler`, `pkg/binfmt`, `pkg/core`, `pkg/diff`, `pkg/verify` — **2,678 `.blood` source files, 1,581,180 non-blank LOC, 1,690,402 total lines**, `BLOOD_STD_STORE=0`, `BLOOD_JOBS=8`). The 1-line private body edit modifies the initial capacity constant in `compiler/drive/text.blood` (`priv fn ws_normalize_eol`: `s.len() + 16` -> `s.len() + <unique>`).

| Step | Command | Runs | Median | Min – Max | Peak RSS (MiB) | Steal (jiffies) | Exit | `load_1m` before -> after |
|---|---|---:|---:|---:|---:|---:|---|---|
| `cold_load_stage_only` | `blood load --stage-only .` | 1 | 8.49 s | 8.49 s – 8.49 s | 1,982 | 737 ⚠ | `0` | 0.10 -> 0.68 |
| `cold_load` | `blood load .` | 1 | 83.26 s | 83.26 s – 83.26 s | 6,499 | 4,729 ⚠ | `0` | 0.41 -> 4.15 |
| `cold_build_dev` | `blood build --dev blood.drive.main -o <out>` | 1 | 95.11 s | 95.11 s – 95.11 s | 6,748 | 2,064 ⚠ | `0` | 0.39 -> 4.88 |
| `warm_noop_build_dev` | `blood build --dev blood.drive.main -o <out>` | 3 | 72.1 ms | 71.4 ms – 76.8 ms | 25 | 0 | `0` | 0.40 -> 0.40 |
| `warm_noop_check` | `blood check` | 3 | 51.5 ms | 37.2 ms – 55.1 ms | 21 | 7 | `0` | 0.41 -> 0.41 |
| `body_edit_check` | `blood check` | 3 | 143.0 ms | 109.4 ms – 389.3 ms | 75 | 61 | `0` | 0.41 -> 0.41 |
| `body_edit_build_dev` | `blood build --dev blood.drive.main -o <out>` | 2 | 24.90 s | 21.64 s – 28.16 s | 4,177 | 4,724 ⚠ | `0` | 0.41 -> 0.60 |

- **Built binary verification (cold):** `blood-dev --version` -> `blood 0.0.17 (#d9b0b895, store vintage #b1c459d8)` (103,680,520 bytes / 98.9 MiB, exit 0).
- **Built binary verification (post-edit):** `blood-dev --version` -> `blood 0.0.17 (#45bd716f, store vintage #b1c459d8)` (exit 0; updated compiler identity hash confirms the 1-line edit was compiled in).

## Noise & Steal Audit

- **Load gate (`load_1m <= 0.42`):** **0 / 168** timed blocks exceeded the gate. Maximum observed `load_1m` at block start was **0.419** (total gate wait: 2518 s matrix + 526 s self-build).
- **CPU steal (`USER_HZ=100`):** Total across timed runs = **53,698 jiffies** (536.98 CPU-seconds across 8 vCPUs: **41,376** in matrix + **12,322** in self-build).
- **Top steal blocks (`>= 1,000` jiffies):**
  - `large/blood/cold_build_release`: **10,071** jiffies (100.71 CPU-s across 2 run(s), median 62.46 s)
  - `selfbuild/blood/cold_load`: **4,729** jiffies (47.29 CPU-s across 1 run(s), median 83.26 s)
  - `selfbuild/blood/body_edit_build_dev`: **4,724** jiffies (47.24 CPU-s across 2 run(s), median 24.90 s)
  - `large/blood/cold_build_dev`: **3,629** jiffies (36.29 CPU-s across 2 run(s), median 37.71 s)
  - `large/blood/cold_check`: **3,332** jiffies (33.32 CPU-s across 2 run(s), median 18.46 s)
  - `large/cargo/cold_build_dev`: **2,743** jiffies (27.43 CPU-s across 2 run(s), median 48.20 s)
  - `large/go/cold_build_dev`: **2,181** jiffies (21.81 CPU-s across 2 run(s), median 34.20 s)
  - `selfbuild/blood/cold_build_dev`: **2,064** jiffies (20.64 CPU-s across 1 run(s), median 95.11 s)
  - `large/cargo/cold_build_release`: **1,781** jiffies (17.81 CPU-s across 2 run(s), median 41.80 s)
  - `large/cargo/warm_noop_test`: **1,203** jiffies (12.03 CPU-s across 3 run(s), median 14.18 s)

*Note: Steal values in the tables above are aggregate `steal_jiffies` summed across each row's timed runs (not per-run medians). Only **Blood's** `warm_noop_*` and `body_edit_*_check` rows (including self-build `body_edit_check` at 61 and `*_check_json` at 1–23) stayed within `0–61` jiffies. That bound does **not** hold across all arms: **7 Cargo/Go rows** in `warm_noop_*` and `body_edit_*_check` exceeded 61 jiffies, reaching up to **1,203** (`large/cargo/warm_noop_test` 1,203, `small/cargo/warm_noop_test` 253, `large/cargo/body_edit_mid_check` 171, `large/go/warm_noop_build_dev` 138, `medium/cargo/body_edit_mid_check` 96, `large/go/warm_noop_test` 70, and `small/cargo/warm_noop_check` 65). Cold multi-core blocks at 1M LOC and self-build (`blood` `cold_build_release` 10,071 jiffies, `blood` `cold_check` 3,332 jiffies, `blood` `cold_build_dev` 3,629 jiffies, `cargo` `cold_build_dev` 2,743 jiffies) should be read as representative shared-VM medians with ±10–15% steal variance.*

## Reproduction

Suite files live under `benches/compile-scale/` and the committed receipt lives under `results/v0.0.17/`:

- `benches/compile-scale/gen_matrix.py` — deterministic generator for `small`, `medium`, and `large` workspaces (Blood, Rust, Go).
- `benches/compile-scale/run_matrix.py` — sanitized benchmark runner (set `BLOOD_BIN`, `BLOOD_STD_STORE`, `CARGO_HOME`, `RUSTUP_HOME` via env vars; also wrapped by `benches/compile-scale/run.sh`).
- `results/v0.0.17/compile-scale.json` — full sanitized machine-readable receipt (`blood-benchmarks.compile-scale.v1`).

```sh
python3 benches/compile-scale/gen_matrix.py --scale small  --out ./ws_small
python3 benches/compile-scale/gen_matrix.py --scale medium --out ./ws_medium
python3 benches/compile-scale/gen_matrix.py --scale large  --out ./ws_large

BLOOD_BIN=/path/to/blood BLOOD_STD_STORE=/path/to/std-store \
  sh benches/compile-scale/run.sh --work ./work --ledger ./ledger.json --scales small,medium,large
```
