# 1BRC — One Billion Row Challenge

Pinned benchmark wrapper for `bench/1brc/` in `anomalyco/blood` at `d55636d4ce536d48b0efaa3c3886f1fe924b7641`, comparing Blood `0.0.13` against the in-tree C11 (`clang-23`) and Rust (`rustc 1.100.1`) AVX2/BMI2 entries on the deterministic 413-station generator from `gunnarmorling/1brc`.

> **Source note:** Source and `std` are not vendored here; pass `BLOOD_SRC=/path/to/blood` to `./run.sh`.

## Honest summary (Blood loses on wall clock, wins by ~714× on Peak RSS)

On **1B rows (13,795,314,997 B / 12.85 GiB, 8 vCPUs, warm page cache, `n=5` ABBA, load `0.44`)**, pure memory-safe `blood-rel` completes in **2.432 s** (`5.282 GiB/s` / `5.672 GB/s` SI, `411.12M rows/s`) vs **1.983 s** for `c-rel` (`6.480 GiB/s`), **1.911 s** for `c-thin` (`6.725 GiB/s`), **2.046 s** for `rust-rel`, and **1.866 s** for `rust-thin` (`6.886 GiB/s`). That is **0.815×** of `c-rel` by ratio of medians (**1.23× slower**; `bbench` paired `0.79x [0.77..1.04]`, Welch `p = 0.033`, flagged `Inconclusive: InsufficientSamples` at `n=5`). Peak RSS is **18.43 MiB** for `blood-rel` vs **12.86 GiB** (`13,166 MiB`) for C and Rust (**~714× smaller**).

On **10M rows strict 1T (`taskset -c 2`, `n=10` ABBA, load `0.54`)**, `blood-thin` finishes in **173.85 ms** vs **117.10 ms** for `rust-rel` (**Slower: `0.66x [0.61..0.69]`**, Welch `p = 5.2e-6`, **3.76 MiB** vs **134.65 MiB** Peak RSS).

## Fairness & architectural differences (read before comparing)

| Axis | `blood_1brc.blood` (757 LOC) | `c_1brc.c` (445 LOC) | `rust_1brc.rs` (475 LOC) |
| --- | --- | --- | --- |
| **Tier / safety** | `idiomatic-safe` (**0** `unsafe`, `@overflow(wrap)` hot math, empty `ffi: Ffi {}` for `std.os.Libc`) | `unchecked` (C11 raw pointers + AVX2/BMI2 intrinsics) | `unchecked` (**8** `unsafe` tokens: `mmap`, `read_unaligned`, AVX2, `get_unchecked_mut`) |
| **I/O model** | Reusable `1 MiB + 256 B` per-worker buffers via `pread64` (`Bytes.read_at`; 13,157 segments on 1B) | Zero-copy `mmap(PROT_READ, MAP_PRIVATE)`, `2 MiB` segments | Zero-copy `mmap(PROT_READ, MAP_PRIVATE)`, `2 MiB` segments |
| **Input validation** | **Strict per-row** (`\n` bitmask, non-empty `1..=1 MiB` name, validating `[-]d[d].d\n` temp parser, streaming long lines). Exits `2` on malformed input. | **None** (assumes well-formed input). Exits `0` on malformed input. | **None** (assumes well-formed input). Exits `0` on malformed input. |
| **Hash table** | General 16,384-slot open-addressed (not hardcoded 413); 1-mul hash (`6/413` = `1.45%` primary collisions) | General 16,384-slot open-addressed; 2-mul xor-shift hash (`7/413` = `1.69%` primary collisions) | General 16,384-slot open-addressed; 2-mul xor-shift hash (`7/413` = `1.69%` primary collisions) |
| **`Entry` alignment** | `@repr(C)` 64 B, 8 B aligned (`vmovdqu`) | `__attribute__((aligned(64)))` + `posix_memalign(64)` (`vmovdqa`) | `#[repr(C, align(64))]` |
| **Threads (MT / `taskset -c 2`)** | `PoolTasks`: **8** `clone3` + main (7 forked + main = 8 scan workers) / **0** clones (also `BLOOD_THREADS=1` -> 0) | `sysconf(_SC_NPROCESSORS_ONLN)`: **7** `clone3` + main / **7** clones (ignores `taskset`!) | `available_parallelism()`: **7** `clone3` + main / **0** clones |
| **CLI thread flag** | None | None | None |

## Environment and binaries

- **Host:** AMD EPYC 9554P 64-Core Processor (8 vCPU KVM VM, 1 thread/core, 32 MiB L3, 31 GiB RAM, Ubuntu 24.04.5 LTS, Linux `6.12.115`, `x86_64`)
- **Blood:** `blood 0.0.13 (#23cf2d4e, store vintage #6d46aeab)` (37,961,952 B, SHA-256 `a945b9eb93c109ed34b1b42d400f4e12ad163fc620a23a1443b95b2215cd41eb`, `0 %zmm`)
- **Build env:** `LC_ALL=C BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3` (workspace with `std` and `bench/1brc` from `d55636d4ce536d48b0efaa3c3886f1fe924b7641`)
- **Rival compilers:** `clang-23` 23.1.6, `rustc` 1.100.1 (`20ddd0171 2026-11-25`), `glibc` 2.39-0ubuntu8.9
- **Runner:** `bbench 0.1.0` (`--hw --lock`, `perf_event_paranoid=1`, 3 simultaneous `:u` events: `instructions`, `cycles`, `branch_misses`). Note `bbench 0.1.0` does not emit `hw_time_enabled`/`hw_time_running` fields.
- **Checks:** `blood check` PASS, `blood lint` 0 findings, `blood test` 3/3 PASS under `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`, 10M CLI scrub PASS on both `blood_1brc` and `blood_1brc_thin`, empty-file (`{}\n`) PASS, malformed-input rejection (`BadRowNoSemi\n`, `BadTemp;99.x\n`, `;1.0\n`): Blood exits `2`, C and Rust exit `0`.

| Binary | Flags | Raw (B) | Stripped (B) | `.text` (B) | `NEEDED` | `%zmm` |
| --- | --- | ---: | ---: | ---: | --- | ---: |
| `blood_1brc` | `--release` | 306,800 | 306,792 | 293,997 | `libc.so.6` | 0 |
| `blood_1brc_thin` | `--release --lto=thin` | 344,224 | 344,216 | 339,747 | `libc.so.6` | 0 |
| `c_1brc` | `-O3 -march=x86-64-v3 -pthread -lm` | 21,296 | 18,824 | 9,052 | `libm.so.6, libc.so.6` | 0 |
| `c_1brc_thin` | `-O3 -march=x86-64-v3 -flto=thin -pthread -lm` | 21,280 | 18,824 | 9,020 | `libm.so.6, libc.so.6` | 0 |
| `rust_1brc` | `-O -C target-cpu=x86-64-v3` | 4,591,792 | 412,296 | 393,837 | `libgcc_s.so.1, libc.so.6, ld-linux-x86-64.so.2` | 0 |
| `rust_1brc_thin` | `-C opt-level=3 -C lto=thin -C codegen-units=1 -C target-cpu=x86-64-v3 -C panic=abort` | 2,436,008 | 382,104 | 364,887 | `libgcc_s.so.1, libc.so.6` | 0 |

`libm.so.6` and `libgcc_s.so.1` were also verified at `0 %zmm`.

## Results (verbatim from `results/v0.0.13/1brc.json`)

Throughput is `bytes / median(time)` (binary `GiB/s` = `1024^3`, SI `GB/s` = `10^9`).

### 1B rows, MT — ABBA primary (`n=5`, 1 warmup, warm page cache, load `0.44`, `--verify` PASS)

Output parity: all 6 binaries match `expected_1b.out` byte-for-byte (`10,664` B, SHA-256 `136eeb99f5bc39946b2d3a36ca8e4c18e436e7f98567f4724d91f3b1e2503533`, BLAKE3 `fc2034cc47a4aba59f77e1e3ad4c54ef713d3ba7b38be5569a5b8711fb2eeff2`).

| Arm | Median ± MAD | CV | GiB/s (GB/s SI) | M rows/s | Peak RSS | Minor flt | CPU usr / sys (s) | Insns (B) | IPC | Branch miss | Ratio (med) | `bbench` verdict vs `c-rel` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| `c-rel` | 1.983 ± 0.115 s | 11.1% | 6.480 (6.958) | 504.35 | 13,166.1 MiB | 212,849 | 11.84 / 1.18 | 88.53 | 2.62 | 131.89M | 1.000× | baseline |
| `c-thin` | 1.911 ± 0.008 s | 1.7% | 6.725 (7.221) | 523.41 | 13,166.0 MiB | 212,851 | 11.38 / 1.27 | 88.54 | 2.52 | 130.16M | 1.038× | 1.03× [0.99..1.27] (Inconclusive: InsufficientSamples) |
| `rust-rel` | 2.046 ± 0.045 s | 8.3% | 6.279 (6.742) | 488.70 | 13,166.4 MiB | 212,875 | 11.95 / 1.33 | 90.52 | 2.70 | 133.01M | 0.969× | 1.04× [0.87..1.16] (Inconclusive: InsufficientSamples) |
| `rust-thin` | 1.866 ± 0.100 s | 10.8% | 6.886 (7.394) | 535.98 | 13,166.3 MiB | 212,865 | 11.39 / 1.15 | 90.55 | 2.55 | 130.34M | 1.063× | 1.08× [0.92..1.20] (Inconclusive: InsufficientSamples) |
| `blood-rel` | 2.432 ± 0.088 s | 3.9% | 5.282 (5.672) | 411.12 | **18.43 MiB** | **4,417** | 16.06 / 3.32 | 138.13 | 2.93 | 177.21M | 0.815× | 0.79× [0.77..1.04] (Inconclusive: InsufficientSamples; p=0.033) |
| `blood-thin` | 2.693 ± 0.342 s | 14.1% | 4.770 (5.122) | 371.30 | **18.52 MiB** | **4,417** | 17.23 / 3.96 | 137.01 | 2.93 | 179.03M | 0.736× | 0.70× [0.65..1.05] (Inconclusive: InsufficientSamples; p=0.018) |

*Note on `blood-thin`:* In ABBA (`n=5`), `blood-thin` hit two noisy slow samples (`3.035 s`, `3.181 s`). In the exploratory random-order run (`seed=42`, `load=6.35` EMA from the preceding run), `blood-thin` was `2.440 s` vs `blood-rel` `2.513 s` (`c-rel` `1.980 s`), consistent with `blood-thin` retiring slightly fewer instructions (`137.01B` vs `138.13B`) and cycles (`46.71B` vs `47.22B`).

### 10M rows, strict 1T — ABBA (`taskset -c 2`, `n=10`, 3 warmup, load `0.54`, `--verify` PASS)

Output parity: all 6 binaries (plus scrub runs) match byte-for-byte (`10,645` B, SHA-256 `f34fc680bf972cc8a837f2e6ad6b5b8a3942e54f5582cc667e8d68410dffb1c8`, BLAKE3 `35e2caf75cd84740de0fe10cceba7f6bc3907246ef1deaced544494301f71bf1`). `c_1brc` is excluded from strict 1T because `sysconf(_SC_NPROCESSORS_ONLN)` ignores `taskset -c 2`.

| Arm | Median ± MAD | CV | MiB/s | Peak RSS | CPU usr / sys (ms) | Insns | IPC | `bbench` verdict vs `rust-rel` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| `rust-rel` | 117.10 ± 6.27 ms | 10.7% | 1,123.5 | 134.65 MiB | 96.50 / 22.37 | 905.74M | 2.63 | baseline |
| `rust-thin` | 124.27 ± 9.73 ms | 39.4% | 1,058.7 | 134.65 MiB | 100.92 / 24.36 | 906.08M | 2.55 | 0.98× [0.92..1.02] (Inconclusive: OverlappingCi) |
| `blood-rel` | 184.98 ± 9.89 ms | 25.4% | 711.2 | **3.76 MiB** | 143.06 / 46.21 | 1.38B | 2.90 | 0.64× [0.49..0.68] (Inconclusive: Bimodal; p=3.9e-4) |
| `blood-thin` | 173.85 ± 6.85 ms | 13.5% | 756.8 | **3.76 MiB** | 139.21 / 44.48 | 1.37B | 2.95 | **Slower: 0.66× [0.61..0.69]** (p=5.2e-6) |

*Informational pinned `c-rel` (8 threads on 1 core, `n=6`, load `0.61`):* `c-rel-8on1` `141.03 ± 8.40 ms` vs `blood-thin-1t` `184.11 ± 5.31 ms` (`0.77× [0.67..0.94]`, Inconclusive: Noisy).

### 10M rows, MT — ABBA (`n=10`, 3 warmup, load `0.46`, `--verify` PASS)

High shared-VM scheduling jitter on ~50 ms 8-thread bursts (CV `27.2–72.7%`; all pairs `Inconclusive: Bimodal`).

| Arm | Median ± MAD | CV | Peak RSS | CPU usr / sys (ms) | Insns | IPC |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `c-rel` | 64.93 ± 17.03 ms | 34.7% | 141.63 MiB | 222.82 / 68.07 | 886.99M | 2.37 |
| `c-thin` | 48.47 ± 7.08 ms | 52.9% | 141.59 MiB | 194.20 / 66.04 | 886.99M | 2.37 |
| `rust-rel` | 50.64 ± 6.93 ms | 53.5% | 141.80 MiB | 175.39 / 48.06 | 907.15M | 2.40 |
| `rust-thin` | 48.66 ± 10.18 ms | 72.7% | 141.76 MiB | 178.73 / 51.80 | 907.44M | 2.47 |
| `blood-rel` | 71.32 ± 11.29 ms | 27.2% | **18.56 MiB** | 257.75 / 115.51 | 1.38B | 2.67 |
| `blood-thin` | 61.29 ± 9.75 ms | 34.7% | **18.57 MiB** | 255.69 / 107.40 | 1.37B | 2.76 |

## Root-cause bottleneck breakdown (`blood-rel` vs `c-rel` on 1B MT)

Total CPU time delta across 8 cores: `+6.354 s` (`19.372 s` vs `13.017 s`):

1. **User-space instruction count (`+4.216 s`, `66.3%` of gap; `138.13B` vs `88.53B`, `+49.6B` / `+56.0%`):** Disassembly of `blood_1brc_thin` vs `c_1brc` confirms LLVM **eliminated all array bounds checks** in the fast path (`std.simd.u8x64`, `std.bytes.load_u64_le`, `slots[idx]`). Instead, `blood_1brc_thin` executes **130 static fast-path instructions/row** (vs **85** in `c_1brc`) and **34 instructions per 64 B chunk** (vs ~**13** in `c_1brc`), matching the `+48.5B` instruction gap:
   - **Strict per-row validation** (newline bitmask scanning/tracking, validating `parse_temp_fast`, empty-name and `bad` guards) that C and Rust skip.
   - **Register spills & frame-pointer pressure:** **15 `%rbp`-frame spill/reload memory ops per row** in `blood_1brc_thin` (vs **0** in `c_1brc`) from retaining `%rbp` and keeping live state across the 11-argument `record_slow` call, plus unhoisted `vpbroadcastq` (inside the row loop) and `vpbroadcastd` (inside the 64 B chunk loop).
2. **Kernel page-cache copy (`+2.138 s`, `33.7%` of gap; `3.316 s` vs `1.177 s` sys CPU):** `pread64` (`73.5%` of `strace -f -c` syscall time on 10M; ~13,157 calls on 1B) copies all 12.85 GiB into user buffers to cap RSS at 18.4 MiB, whereas `mmap` maps page-cache pages zero-copy (212.8K minor faults via 64 KiB fault-around, 12.86 GiB RSS).

## Reproduce

```sh
cd benches/1brc
export BLOOD_SRC=/path/to/anomalyco/blood   # pinned to d55636d4ce536d48b0efaa3c3886f1fe924b7641
export BLOOD=blood-0.0.13
./run.sh                                          # set SKIP_1B=1 to skip the 12.85 GiB 1B corpus
```
