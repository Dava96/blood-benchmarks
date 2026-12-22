# `wasm-opt` (`bwasmopt`) — Wave 0 + Working Core

Self-contained, **zero-`unsafe`** WebAssembly 1.0/2.0 binary decoder, validator, custom-section stripper, and core optimizer written in Blood `0.0.12` (`deps: []`, pure `std.sys.Host`, no FFI).

> **Status: `NEEDS_RERUN` (withdrawn headline).**
> - The `v0.0.12` **`984 KB -> 39 KB`** (`clang_real.wasm`, `1.421 ms` vs `4.193 ms`, `2.95x`) validation headline is **withdrawn** pending a quiet `v0.0.13` rerun on a substantial real-world module (multi-megabyte code section, plus an empty-module startup baseline). `clang_real.wasm` (`983,863 B`) is compiled from 300 generated random C kernels (`data/gen_c.py`) and strips to `39,234 B` (`944,629 B` is DWARF custom sections skipped by validation). Both tools finish under `5 ms`, so startup of a `253,848 B` stripped binary vs a `15,458,630 B` stripped CLI is a large unmeasured share. On larger synthetic modules, the median ratio over default `wasm-tools` MT narrows to `1.22x` (`validate_large`, `1.91 MB`) and `1.04x` (`validate_xl`, `3.80 MB`).
> - **Post-receipt validator fix:** `decode.blood` now records `elem_types: Vec<ValType>` on `Module`, and `validate.blood` enforces `table.init` segment-vs-table reference type matching (`funcref` vs `externref`) across passive, active, and declarative segments (pinned by an inline unit test in `blood/validate.blood`). The official WebAssembly spec testsuite has not yet been run.
> - **Optimize output size delta:** on the self-hosted `bwasmopt_self.wasm` (`168,938 B`), `bwasmopt -O2` removes **`484 B`** (to `168,454 B`), whereas matched Binaryen `wasm-opt` removes **`8,639 B`** (to `160,299 B`, ~18x more reduction). Do not describe `opt_self` as "similar output size."
> - **Historical receipt limits (to resolve in `v0.0.13`):** `8` runs with multiple `Inconclusive (Bimodal/Noisy)` arms (`validate_clang` `bwasmopt-release` CV `51.1%`, `bwasmopt-thinlto` CV `18.7%`); `opt_medium` ran at `load_1m = 1.32` (and `validate_xl` `0.53`, `validate_large`/`strip_xl`/`opt_large` `0.57`, above `0.5`); `-1t` rival rows invoked `env RAYON_NUM_THREADS=1` / `env BINARYEN_CORES=1` (extra `exec` on the rival only — use `bbench -e`); rival binary build flags/ISA were not recorded; `opt` rows write `0` stdout bytes so `bbench` stdout parity is vacuous (`valid, output differs`).

## Layout

| File | Role |
|---|---|
| `blood/package.blood` | Standalone package manifest (`deps: []`, zero `unsafe`) |
| `blood/decode.blood` | Zero-copy streaming header/section decoder split into per-section helpers, `ValType` and `SectionId` enums, fast/slow LEB128 (`u32`, `i32`, `i64`, `s33` blocktype), UTF-8 name checks, section ordering, duplicate export checks, and constant-expression validation |
| `blood/opcode.blood` | Single source of truth for Wasm 1.0/2.0 opcode immediate descriptors (`OP_IMM` for `0x00..=0xFF`, `FC_IMM` for `0xFC 0..=17`, `SIMD_TABLE` for `0xFD 0..=255`), `read_fc_imm`, and `skip_op_immediate` shared across `validate.blood`, `opt.blood`, and `encode.blood` |
| `blood/validate.blood` | Single-pass polymorphic operand-stack validator with `ValidatedModule` proof wrapper, `ValidateMode` and `CtrlKind` enums, per-opcode-family helpers (`validate_control`, `validate_call`, `validate_parametric`, `validate_variable`, `validate_memory`, `validate_const`, `validate_numeric`, `validate_ref`, `validate_fc`, `validate_fd`), compact `MEM_TABLE`/`NUMERIC_TABLE` descriptors, register-cached top control frame, reusable scratch buffers, and optional fused call-edge collection |
| `blood/opt.blood` | Accepts `ValidatedModule`; BFS unreachable defined-function DCE (`keep_def: Vec<bool>`, rooted at exports, `start`, element segments, and global `ref.func` initializers) and fused single-pass bytecode peephole with `flush_span`, `remap_index`, and `skip_op_immediate`: `nop` stripping, chained wrapping `i32.const` folding (`add`, `sub`, `mul`, `and`, `or`, `xor`), `i32.const; drop` elimination, and `call`/`ref.func` index remapping |
| `blood/encode.blood` | Fast coalesced `strip_bytes_fast` (matching `wasm-tools strip --all`) reusing `check_wasm_header` and `flush_span`, plus `encode_module` (accepting `ValidatedModule`) with verbatim passthrough for untouched sections, `skip_op_immediate` in `rewrite_const_expr`, and index-remapping re-encoding for Function, Global, Export, Start, Element, and Code |
| `blood/main.blood` | CLI (`Mode` enum; `validate`, `strip [--validate]`, `opt` / `-O1` / `-O2` / `-O3` / `-Os` / `-Oz`, `--no-dce`, `--no-fold`, `--no-nop`, `--keep-custom`, `-o`), `std.sys.Fs` I/O, and pure `wasm_self_check` entry for `--target wasm32` |
| `data/gen_c.py` | Deterministic C fixture compiled with `clang --target=wasm32 -nostdlib -O2 -g` (`clang_real.wasm`, 984 KB, 300 `noinline` kernels with ~945 KB DWARF debug info) |
| `data/gen.py` | Deterministic generator for the 78-module validation corpus, optimization unit fixtures, and **synthetic microbenchmarks** `bench_{medium,large,xl}.wasm` (seeded with 1/3 dead functions + `nop`s + foldable `i32.const` chains + padded `.debug_info` custom sections) |
| `bench.toml` | Reproducible build, fixture, and benchmark specification (real compiled modules first, synthetic microbenchmarks second) |

## CLI Notes

- `-O1`, `-O2`, `-O3`, `-Os`, and `-Oz` all alias the **single Wave 0 core pass pipeline** (`opt`): strip custom sections, unreachable defined-function DCE, `nop` removal, chained wrapping `i32.const` folding, and `i32.const; drop` elimination. This is also printed by `bwasmopt --help`.
- `opt` (and `-O*`) and `strip --validate` always validate the full module into a `ValidatedModule` before rewriting. Plain `strip` runs the streaming section-framing stripper (matching `wasm-tools strip --all`).
- Combining `strip` with `opt` or any `-O*` flag is rejected with exit code `2`.

## Build

```sh
export BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3
mkdir -p out data/generated
(cd blood && blood --db ../out/db-wasm-opt build --release bwasmopt.main -o ../out/bwasmopt-release)
(cd blood && blood --db ../out/db-wasm-opt build --release --lto=thin bwasmopt.main -o ../out/bwasmopt-thinlto)

# Bonus: compile bwasmopt's own core pipeline to WebAssembly
(cd blood && blood --db ../out/db-wasm-opt build --release --target wasm32 bwasmopt.wasm_self_check -o ../data/generated/bwasmopt_self.wasm)
```

Binary sizes (`blood 0.0.12 #c289a641`, Linux x86-64-v3, default overflow checks):

- `bwasmopt-release`: **269,368 B** (269,296 B stripped, `.text` 234,554 B, dynamic `libc.so.6`)
- `bwasmopt-thinlto`: **253,920 B** (253,848 B stripped, `.text` 220,898 B)
- `bwasmopt_self.wasm` (`--target wasm32`): **168,938 B** (118 functions, 1,755 SIMD128 instruction tokens)
- Rivals: `wasm-tools 1.264.0` = 15,458,630 B stripped (~57x larger); `wasm-opt 134` = 19,379,140 B stripped (~72x larger)

## Verification & Parity

| Check | Result |
|---|---|
| `blood check` & `blood lint` | **ok / 0 lint findings** |
| `blood test validate.blood` (`table.init` reftype checks) | **1 / 1 PASS** (passive/active/declarative `funcref` vs `externref` + OOB indices) |
| Validation corpus vs `wasm-tools validate --features=wasm2` (self-generated, not official spec testsuite) | **78 / 78** (21 valid + 57 rejected; 2 files prefixed `v_` in `gen.py` contain type mismatches rejected by both tools; 21/57 re-verified after `table.init` fix) |
| Validation corpus vs `wasm-tools validate` (default features) | **78 / 78** |
| `bwasmopt-thinlto` vs `bwasmopt-release` across corpus & outputs | **100% identical** |
| `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1` across all 78 corpus cases + all optimizations | **PASS** (0 traps/crashes) |
| `bwasmopt strip` & `strip --validate` vs `wasm-tools strip --all` (all 8 unit + bench `.wasm` files) | **8 / 8 byte-for-byte identical** |
| Optimized output validated by `wasm-tools validate --features=wasm2` | **8 / 8 PASS** |
| Optimized output validated by `wasm-opt --all-features` | **8 / 8 PASS** |
| Optimized output validated by `bwasmopt validate` & idempotent (`-O2` twice) | **8 / 8 PASS & byte-identical** |
| `opt` / `-O1` / `-O2` / `-O3` / `-Os` / `-Oz` alias parity | **PASS** (byte-identical) |
| Self-hosted `bwasmopt_self.wasm` validated & optimized by `bwasmopt` | **valid, output differs from Binaryen** (168,938 B -> 168,454 B, `-484 B`, idempotent) |
| `unsafe` / `@intrinsic` count in `blood/*.blood` code | **0** |

### Output size & bytes saved (verified against `results/v0.0.12/wasm-opt.json`)

Compiled modules are listed first; synthetic microbenchmarks from `data/gen.py` are listed second. Parentheses show bytes removed relative to `Input`.

| Artifact | Kind | Input | `strip` (exact) | `bwasmopt -O2` (saved) | `wasm-opt` matched\* (saved) | `wasm-opt -O2` stripped\*\* (saved) |
|---|---|---:|---:|---:|---:|---:|
| `clang_real.wasm` | generated C (`gen_c.py`, debug-heavy) | 983,863 | 39,234 (`-944,629`) | 38,874 (`-944,989`; `-360` past strip) | 38,617 (`-945,246`; `-617` past strip) | 36,690 (`-947,173`) |
| `bwasmopt_self.wasm` | self-hosted (compiled) | 168,938 | 168,938 (`0`) | 168,454 (**`-484`**) | 160,299 (**`-8,639`**, ~18x more) | 154,529 (`-14,409`) |
| `bench_medium.wasm` | synthetic (`gen.py`) | 482,902 | 338,606 (`-144,296`) | 108,920 (`-373,982`) | 109,207 (`-373,695`) | 87,313 (`-395,589`) |
| `bench_large.wasm` | synthetic (`gen.py`) | 1,914,398 | 1,367,284 (`-547,114`) | 438,454 (`-1,475,944`) | 439,725 (`-1,474,673`) | 348,611 (`-1,565,787`) |
| `bench_xl.wasm` | synthetic (`gen.py`) | 3,799,077 | 2,727,675 (`-1,071,402`) | 864,135 (`-2,934,942`) | 866,645 (`-2,932,432`) | 688,642 (`-3,110,435`) |

\* `wasm-opt` matched flags: `--all-features --strip-debug --strip-dwarf --strip-producers --strip-target-features --remove-unused-module-elements --vacuum --precompute`.  
\*\* `wasm-opt -O2` with `--strip-debug --strip-dwarf --strip-producers --strip-target-features` (plain `-O2` retains `.debug_info` custom sections).

## Historical `v0.0.12` Benchmark Results (`NEEDS_RERUN` — headline withdrawn)

Measured prior to the `table.init` fix with `bbench 0.1.0` (`--hw --max-load 2.0 --lock --warmup 2 --runs 8 --order abba --json`) on Linux x86-64 (AMD EPYC 9554P, 8 vCPU, 31 GB RAM). Raw receipts live in `../../results/v0.0.12/wasm-opt.json`. Numbers below are preserved verbatim from that receipt as directional/historical only; do not publish them as headline wins pending a quiet `v0.0.13` rerun.

> **Workload note:** `clang_real.wasm` is compiled with `clang --target=wasm32 -O2 -g` from generated C kernels (`data/gen_c.py`) and strips from `983,863 B` to `39,234 B` (`944,629 B` DWARF). `bwasmopt_self.wasm` is compiled from `bwasmopt` itself via `blood --target wasm32`. `bench_{medium,large,xl}.wasm` are **synthetic microbenchmarks** generated by `data/gen.py`, seeded with **1/3 dead functions + `nop`s + foldable `i32.const` chains** plus padded `.debug_info` custom sections (128 KB / 512 KB / 1024 KB).  
> **Load & noise note:** Recorded `load_1m`: `0.32` (`*_clang`, `*_self`), `0.53` (`validate_xl`), `0.57` (`validate_large`, `strip_xl`, `opt_large`), and **`1.32`** (`opt_medium`). Most arms have CV `> 10%` and are flagged `Inconclusive (Bimodal/Noisy)` by `bbench`.  
> **PMU counter note:** `perf_event_open` was refused by the host kernel (`perf_event_paranoid=4`), so hardware `instructions:u` / `cycles:u` counters are unavailable (`null` in the JSON receipt).  
> **Comparison note:** Binaryen's `wasm-opt-matched` row compares a **streaming byte peephole vs full IR pipeline** (not identical pass internals or equal output reduction — on `bwasmopt_self.wasm`, `bwasmopt -O2` saves `484 B` vs `8,639 B` for `wasm-opt` matched). `wasm-opt -O2` runs Binaryen's full ~60-pass optimizer. Single-threaded rival rows (`-1t`) were invoked via `env RAYON_NUM_THREADS=1` / `env BINARYEN_CORES=1`, adding an extra `exec` to the rival only. Rival build flags/ISA were not recorded in the receipt.

### Validate (historical `v0.0.12`, median wall-clock, 8 runs ABBA — directional only)

| Workload | `bwasmopt` rel | `bwasmopt` thinLTO | `wasm-tools` 1T | `wasm-tools` MT (8 vCPU) | Median ratio vs 1T / MT |
|---|---:|---:|---:|---:|---:|
| `clang_real.wasm` (984 KB; 39 KB stripped, generated C — headline withdrawn) | 1.674 ms | 1.421 ms (2.75 MiB) | 4.680 ms (10.46 MiB) | 4.193 ms (10.58 MiB) | 3.29x / 2.95x (sub-5 ms, noisy) |
| `bwasmopt_self.wasm` (169 KB, self-hosted) | 1.382 ms | 1.251 ms (1.97 MiB) | 4.613 ms (9.93 MiB) | 3.275 ms (10.03 MiB) | 3.69x / 2.62x (sub-5 ms, noisy) |
| `bench_xl.wasm` (3.80 MB, synthetic) | 10.512 ms | 10.336 ms (6.71 ms usr, 5.83 MiB) | 23.743 ms (16.52 ms usr, 14.18 MiB) | 10.698 ms (21.76 ms usr, 14.34 MiB) | 2.30x / 1.04x |
| `bench_large.wasm` (1.91 MB, synthetic) | 5.354 ms | 5.021 ms (3.66 ms usr, 3.86 MiB) | 11.680 ms (7.85 ms usr, 11.84 MiB) | 6.124 ms (10.77 ms usr, 12.14 MiB) | 2.33x / 1.22x |

### Strip (historical `v0.0.12`, byte-for-byte identical vs `wasm-tools strip --all`)

| Workload | `bwasmopt` rel | `bwasmopt` thinLTO | `wasm-tools strip --all` | Median ratio |
|---|---:|---:|---:|---:|
| `clang_real.wasm` (983,863 -> 39,234 B, generated C) | 1.355 ms | 1.226 ms (2.78 MiB) | 2.774 ms (10.32 MiB) | 2.26x (sub-5 ms, noisy) |
| `bench_xl.wasm` (3,799,077 -> 2,727,675 B, synthetic) | 5.764 ms | 5.533 ms (8.03 MiB) | 8.414 ms (15.57 MiB) | 1.52x |

### Optimize (historical `v0.0.12`, median wall-clock, 8 runs ABBA — valid, output differs)

| Workload | `bwasmopt` rel | `bwasmopt` thinLTO | `wasm-opt` matched 1T | `wasm-opt` matched MT | `wasm-opt -O2` MT (wider scope) | Bytes saved (`bwasmopt` vs matched) | Parity |
|---|---:|---:|---:|---:|---:|---:|---|
| `clang_real.wasm` (983,863 B; 39,234 B stripped) | 1.906 ms | 1.865 ms (2.84 MiB) | — | 9.480 ms (16.55 MiB) | 145.060 ms (79.86 MiB) | 944,989 vs 945,246 (360 vs 617 past strip) | valid, output differs |
| `bwasmopt_self.wasm` (168,938 B, self-hosted) | 2.508 ms | 2.347 ms (2.38 MiB) | — | 24.859 ms (18.73 MiB) | 586.290 ms (42.96 MiB) | **484 vs 8,639** | valid, output differs |
| `bench_large.wasm` (1,914,398 B, synthetic) | 10.039 ms | 7.655 ms (5.22 ms usr, 4.70 MiB) | 191.833 ms (33.55 MiB) | 107.033 ms (37.73 MiB) | 369.315 ms (53.04 MiB) | 1,475,944 vs 1,474,673 | valid, output differs |
| `bench_medium.wasm` (482,902 B, synthetic, load 1.32) | 3.041 ms | 3.039 ms (2.55 MiB) | 49.656 ms (19.74 MiB) | 28.980 ms (19.89 MiB) | 105.229 ms (28.32 MiB) | 373,982 vs 373,695 | valid, output differs |

## Exact Parity vs Remaining Holes

**Implemented (Wave 0 + core):**
- All 13 Wasm 1.0/2.0 sections (Custom, Type, Import, Function, Table, Memory, Global, Export, Start, Element flags 0..7, Code, Data modes 0..2, DataCount).
- Strict LEB128 decoding (rejects overlong and out-of-range unused upper bits), UTF-8 name validation, duplicate export rejection, strict section ordering, `DataCount` matching, `ref.func` declaration tracking, natural alignment checks, and immutable global checks.
- Wasm 2.0 instruction decoding & polymorphic operand-stack validation (MVP, sign-extension `0xC0..0xC4`, saturating float-to-int `0xFC 0..7`, bulk memory & table `0xFC 8..17` including `table.init` and `table.copy` reftype checks, reference types `0xD0..0xD2`/`0x25..0x26`, typed `select t*` `0x1C`, multi-value blocks/functions, extended-const `i32`/`i64` `add`/`sub`/`mul`, and fixed-width SIMD128 `0xFD`, 235 descriptor entries in `SIMD_TABLE`; not yet run against the official WebAssembly spec testsuite).
- Streaming custom-section strip (`strip`, byte-exact with `wasm-tools strip --all`; `--validate` opts into full validation).
- Core optimizer (`opt` / `-O1` / `-O2` / `-O3` / `-Os` / `-Oz`, all aliasing the same Wave 0 pipeline): custom-section strip, unreachable defined-function DCE with index remapping, `nop` stripping, chained wrapping `i32.const` folding (`add`/`sub`/`mul`/`and`/`or`/`xor`), and `i32.const; drop` elimination.

**Remaining holes (future waves):**
- **Post-Wasm-2.0 proposals:** multi-memory (`mems.len() > 1`), memory64, threads/atomics (`0xFE`), tail-call (`0x12`/`0x13`), exception handling, typed function references & GC (`0xFB`), relaxed SIMD (`0xFD >= 256`), component model, and `table64`.
- **Subtle validator edge cases & spec suite:** `extended-const` allows `global.get` only of immutable imported globals (matching Wasm 2.0; Wasm 3.0 allows preceding immutable defined globals); `bwasmopt` rejects `select t*` with `len != 1` (matching Wasm 2.0). `table.init` segment/table reftype matching (`funcref` vs `externref`) is now enforced in `validate_fc` against `Module.elem_types`, but the official WebAssembly spec testsuite has not yet been run.
- **Optimizer passes:** no `i64`/`f32`/`f64`/div/rem/shift/cmp constant folding yet; no dead-code removal after `unreachable`/`br`/`return` inside a function; no local/global/table/type/import pruning; declarative element segments are currently kept as DCE roots; no inlining, local coalescing, GVN, CSE, control-flow simplification, or parallel multi-threaded validation (`std.tasks.PoolTasks`).
- **WAT text format:** binary `.wasm` only (no `.wat` parser/printer).
- **Selective custom-section retention:** `strip` drops all custom sections (equivalent to `wasm-tools strip --all`); keeping `name`/`dylink.0` selectively is not yet wired.
