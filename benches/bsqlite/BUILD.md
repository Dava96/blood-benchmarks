# `bsqlite` — Pure-Blood SQLite 3 Engine vs C SQLite 3.45.1

Pinned benchmark wrapper for `pkg/bsqlite` (`anomalyco/blood` at `d55636d4ce536d48b0efaa3c3886f1fe924b7641`) compiled with `blood 0.0.13` (`#23cf2d4e`, store vintage `#6d46aeab`) against the official **SQLite 3.45.1** amalgamation compiled from source with `clang-23 -O3 -march=x86-64-v3 -flto=thin`.

- **Tier:** `idiomatic-safe` (0 non-comment `unsafe` tokens across all 187 `.blood` files / 147,373 lines; 92 non-test files / 84,432 lines).
- **FFI boundary:** `pkg/bsqlite` exports 51 `bsqlite_*` C ABI functions via `--cdylib` (`libbsqlite.so`). Both `bsqlite` and `sqlite3` are driven through identical C11 harnesses (`bench_cell.c` and upstream `bench/bsqlite/bench_v2.c`) compiled with `clang-23 -std=c11 -O3 -march=x86-64-v3 -Wall -Wextra -Werror`. No custom C accelerates `bsqlite`.
- **Source isolation:** `std/` and `pkg/bsqlite/` are not vendored into `blood-benchmarks`; `run.sh` stages them from `BLOOD_SRC`.
- **ISA check:** `0 %zmm` across `blood-0.0.13`, `libbsqlite.so` (`22,165 %ymm`), `libbsqlite-nolto.so`, `libsqlite3.so.0.8.6` (`3,617 %ymm`), system `libsqlite3.so.0.8.6` (`0 %ymm`), and all compiled harness binaries.
- **Receipt:** `results/v0.0.13/bsqlite.json`.

## Reproducing

```sh
BLOOD_SRC=/path/to/blood \
BLOOD=blood-0.0.13 BBENCH=bbench CC=clang-23 \
sh benches/bsqlite/run.sh
```

Key environment flags: `LC_ALL=C BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3`, `PIN_CPU=2` (`taskset -c 2`), `MAX_LOAD=0.5` (fallback `2.0`). `run.sh` downloads `https://www.sqlite.org/2024/sqlite-amalgamation-3450100.zip`, checks SHA-256 `5592243caf28b2cdef41e6ab58d25d653dfc53deded8450eb66072c929f030c4`, and generates all 8 synthetic fixtures deterministically via `bench_v2_driver`.

## Binary sizes

In `blood 0.0.13`, `--release --cdylib` enables `--lto=thin` by default: `--release` and `--release --lto=thin` produce byte-identical `libbsqlite.so` binaries (`92f5659d080a288dac3fa2926f70fef1f30d5aefa5b1cf6ac4c9ffa09e07845d`).

| Artifact | Flags | Raw (B) | Stripped (B) | `.text` (B) | `%zmm` | `%ymm` | Needed libs |
|---|---|---:|---:|---:|---:|---:|---|
| `libbsqlite.so` | `--release` (= `--lto=thin`) `--cdylib` | 4,589,816 | 4,589,816 | 4,115,877 | 0 | 22,165 | `libc.so.6` |
| `libbsqlite-nolto.so` | `--release --lto=off --cdylib` | 4,348,832 | 4,348,832 | — | 0 | — | `libc.so.6` |
| `libsqlite3.so` (primary) | `clang-23 -O3 -march=x86-64-v3 -flto=thin` | 1,709,544 | 1,619,352 | 1,330,975 | 0 | 3,617 | `libm.so.6`, `libc.so.6` |
| `libsqlite3.so` (distro ref) | `gcc-13.3.0`, baseline `x86-64` (Ubuntu 24.04) | 1,468,440 | 1,468,440 | — | 0 | 0 | `libm.so.6`, `libc.so.6` |

## Parity & sanitizer checks

- **Suite A (`bbench --verify`):** `33/33` exact stdout BLAKE3 + exit code `0` parity across all 10 ABBA rounds + 3 warmup runs (31 workloads + `noop` + A/A control; 0 mismatches).
- **Suite C (`bench_v2`, `nomutex`, 5 rounds):** `1320/1320` verified digests (`66` cells × `4` engines × `5` rounds), `0` mismatches, verified against independent C oracles plus SQLite re-digest, `PRAGMA integrity_check`, `EXPLAIN QUERY PLAN` / `sqlite_master` index check, and `VACUUM` shrink check.
- **Suite C (`bench_v2`, `fullmutex`, 3 rounds):** `792/792` verified digests, `0` mismatches.
- **Negative-control `--selftest`:** passed (driver rejected `BENCH_V2_PERTURB=wrong:del_ro_count` with exit `3`, no TSV emitted).
- **`BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`:** passed `66/66` cells (`rc=0`, `0/66` digest mismatches vs `sq_stock` round 1 reference).

## Suite A — `bbench --hw` strictly matched pragmas (31 workloads + 2 controls)

Both engines run with identical pragmas: `PRAGMA cache_size=-65536` (64 MiB), `PRAGMA mmap_size=0`, `PRAGMA temp_store=0`, and `SQLITE_OPEN_NOMUTEX` (matching `bsqlite`'s single-active-execution-per-connection contract). WAL rows use `PRAGMA journal_mode=WAL`, `PRAGMA synchronous=NORMAL` (or `OFF`), and `PRAGMA wal_autocheckpoint=0`; WAL reads use a template containing one active uncheckpointed 4,152 B `-wal` frame.

Ratios are **`sqlite3 / bsqlite`** (`> 1.00x` means `bsqlite` is faster / uses fewer instructions).

- **Wall-clock geomean (31 workloads):** **`1.0008x`** (reads `1.0190x`, writes `0.9763x`).
- **Instruction geomean (31 workloads):** **`0.7595x`** (reads `0.8462x`, writes `0.6539x` — i.e., `bsqlite` retires ~1.32x more user instructions overall, offset by higher IPC).
- **Verdicts (`bbench` paired 95% CI, shared KVM VM):** `3` Faster, `5` Slower, `23` Inconclusive (raw median wall: `17/31` faster; deterministic `instructions:u`: `7/31` fewer).
- **A/A control (`del_ro_sum`, `bsqlite` vs `bsqlite`):** `1.0339x` wall, `1,621,849,894` vs `1,621,849,871` instructions (`23` insns apart out of 1.62B).

| Workload | Kind | `bsqlite` (ms) | `sqlite3` (ms) | Wall `sq/bsq` | `bsqlite` insns | `sqlite3` insns | Insn `sq/bsq` | IPC (b/s) | RSS MiB (b/s) | Verdict (`bsqlite` vs `sqlite3`) |
|---|---|---:|---:|---:|---:|---:|---:|---|---|---|
| `noop` | control | 2.14 | 2.10 | 0.98x | 334,761 | 505,641 | 1.51x | 0.45/0.60 | 2.1/2.2 | Inconclusive (Noisy) [0.83..1.09] |
| `mem_pk_scatter_1` | read | 106.33 | 95.65 | 0.90x | 745,451,217 | 608,726,042 | 0.82x | 2.28/1.94 | 8.2/4.5 | Slower [0.83..0.94] |
| `mem_pk_adj_1` | read | 76.77 | 89.79 | 1.17x | 673,481,611 | 605,894,658 | 0.90x | 2.70/1.98 | 8.2/4.5 | Inconclusive (Noisy) [0.95..1.25] |
| `mem_pk_scatter_3` | read | 98.22 | 102.38 | 1.04x | 913,808,766 | 678,336,649 | 0.74x | 2.70/1.99 | 8.3/4.4 | Inconclusive (Noisy) [0.94..1.26] |
| `prep_pk_1` | read | 68.41 | 139.73 | 2.04x | 575,392,458 | 903,386,005 | 1.57x | 2.53/2.24 | 6.8/3.5 | Inconclusive (Bimodal) [1.50..2.17] |
| `img_pk_scatter_1` | read | 91.19 | 115.32 | 1.26x | 702,442,925 | 653,294,559 | 0.93x | 2.27/1.70 | 7.6/5.2 | Faster [1.21..1.31] |
| `del_ro_count` | read | 105.19 | 108.57 | 1.03x | 386,419,787 | 498,450,953 | 1.29x | 2.49/2.03 | 8.4/5.0 | Inconclusive (Bimodal) [0.84..1.25] |
| `del_ro_sum` | read | 158.58 | 167.72 | 1.06x | 1,621,850,257 | 1,770,465,956 | 1.09x | 4.10/3.05 | 5.9/5.0 | Inconclusive (Bimodal) [1.01..1.67] |
| `del_ro_filt_agg` | read | 160.65 | 139.94 | 0.87x | 1,772,568,958 | 1,347,491,668 | 0.76x | 3.48/2.74 | 6.1/5.0 | Inconclusive (Bimodal) [0.74..0.95] |
| `del_ro_group_by` | read | 78.71 | 241.54 | 3.07x | 760,531,176 | 2,327,633,950 | 3.06x | 3.02/2.78 | 6.1/7.6 | Faster [2.97..3.66] |
| `top10` | read | 119.24 | 120.35 | 1.01x | 1,166,892,671 | 1,015,330,805 | 0.87x | 3.27/2.61 | 6.2/5.1 | Inconclusive (Bimodal) [0.91..1.21] |
| `order_by_10k` | read | 89.77 | 82.45 | 0.92x | 788,991,406 | 716,740,061 | 0.91x | 2.72/2.69 | 7.7/3.9 | Inconclusive (Bimodal) [0.70..1.12] |
| `in_subq_100k` | read | 78.31 | 129.70 | 1.66x | 926,045,703 | 1,306,326,231 | 1.41x | 3.98/2.88 | 5.9/5.0 | Faster [1.54..1.77] |
| `join_10k_1k` | read | 82.06 | 88.43 | 1.08x | 757,875,519 | 807,792,602 | 1.07x | 2.88/2.71 | 6.2/3.8 | Inconclusive (Noisy) [1.07..1.21] |
| `indexed_eq_100` | read | 175.29 | 108.69 | 0.62x | 921,388,632 | 448,093,685 | 0.49x | 1.72/1.43 | 9.3/6.1 | Slower [0.54..0.66] |
| `wal_ac_pk_scatter_1` | read | 132.09 | 137.61 | 1.04x | 407,832,355 | 166,220,926 | 0.41x | 1.80/0.91 | 9.6/6.6 | Inconclusive (Noisy) [0.85..1.02] |
| `wal_tx_pk_scatter_1` | read | 143.73 | 116.02 | 0.81x | 834,331,281 | 490,642,731 | 0.59x | 1.81/1.40 | 9.8/6.5 | Slower [0.76..0.89] |
| `wal_tx_range100_sum` | read | 276.66 | 144.81 | 0.52x | 1,882,088,288 | 1,119,448,363 | 0.59x | 2.79/2.42 | 7.9/6.4 | Slower [0.45..0.60] |
| `wal_tx_range100_rows` | read | 178.84 | 67.17 | 0.38x | 1,691,853,778 | 389,631,263 | 0.23x | 3.08/2.44 | 8.0/6.7 | Inconclusive (Bimodal) [0.32..0.45] |
| `mem_ins50k_app` | write | 25.66 | 24.43 | 0.95x | 262,278,579 | 212,763,837 | 0.81x | 3.42/2.89 | 8.3/4.0 | Inconclusive (Noisy) [0.83..0.99] |
| `mem_ins50k_rnd` | write | 77.99 | 49.30 | 0.63x | 480,949,377 | 276,235,718 | 0.57x | 2.05/1.79 | 9.0/4.7 | Slower [0.59..0.70] |
| `wal_ins50k_app` | write | 65.47 | 67.07 | 1.02x | 275,206,195 | 213,677,174 | 0.78x | 2.54/2.19 | 7.7/4.3 | Inconclusive (Bimodal) [0.67..1.63] |
| `wal_ins50k_rnd` | write | 104.39 | 88.49 | 0.85x | 494,274,483 | 277,287,831 | 0.56x | 1.92/1.62 | 8.4/4.8 | Inconclusive (Bimodal) [0.68..1.02] |
| `wal_upd10k_plain` | write | 15.28 | 17.86 | 1.17x | 88,365,896 | 60,469,806 | 0.68x | 3.23/2.28 | 7.5/3.9 | Inconclusive (Noisy) [1.05..1.38] |
| `wal_upd10k_add` | write | 15.03 | 19.99 | 1.33x | 64,959,360 | 55,530,294 | 0.85x | 2.66/2.08 | 7.5/3.8 | Inconclusive (Bimodal) [1.06..1.56] |
| `wal_del10k` | write | 21.78 | 22.60 | 1.04x | 76,269,675 | 37,159,713 | 0.49x | 2.08/1.45 | 7.8/3.8 | Inconclusive (Bimodal) [0.84..1.36] |
| `wal_ac_ins1k` | write | 41.03 | 37.81 | 0.92x | 28,052,409 | 11,885,272 | 0.42x | 1.02/0.96 | 6.4/3.6 | Inconclusive (Bimodal) [0.74..1.36] |
| `wal_ac_ins1k_sync_off` | write | 41.07 | 26.35 | 0.64x | 28,052,002 | 11,880,679 | 0.42x | 0.98/1.03 | 6.4/3.7 | Inconclusive (Bimodal) [0.55..0.77] |
| `wal_ac_ins1k_excl` | write | 36.27 | 30.58 | 0.84x | 22,819,150 | 10,228,586 | 0.45x | 1.01/0.99 | 6.5/3.4 | Inconclusive (Bimodal) [0.73..1.05] |
| `vacuum_delete_40k` | write | 29.49 | 30.00 | 1.02x | 39,790,139 | 36,436,814 | 0.92x | 1.97/1.50 | 11.2/8.4 | Inconclusive (Bimodal) [0.87..1.14] |
| `create_index_50k` | write | 33.92 | 30.69 | 0.91x | 214,135,786 | 164,710,887 | 0.77x | 3.46/2.63 | 8.1/5.9 | Inconclusive (Bimodal) [0.78..1.11] |
| `upd_20k_spilled` | write | 13.82 | 26.12 | 1.89x | 39,114,647 | 47,743,486 | 1.22x | 2.69/2.47 | 7.5/3.6 | Inconclusive (Bimodal) [0.99..2.63] |
| `aa_control_del_ro_sum` | control | 108.44 | 112.12 | 1.03x | 1,621,849,894 | 1,621,849,871 | 1.00x | 4.91/4.72 | 6.0/5.9 | Inconclusive (OverlappingCi) [0.96..1.11] |

## Suite C — Upstream 22-family `bench/bsqlite` suite

Run verbatim against `clang-23 -O3 -march=x86-64-v3 -flto=thin` SQLite 3.45.1 (`sq_stock`, `sq_tuned`, `sq_mmap`).

| Mode | Rounds | Opponent | Row wins (/47) | Read (/31) | Write (/16) | Row geomean | Family wins (/22) | Family geomean |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| `nomutex` | 5 | `sq_stock` | 26/47 | 19/31 | 7/16 | 1.065x | 12/22 | 1.079x |
| `nomutex` | 5 | `sq_tuned` | 22/47 | 19/31 | 3/16 | 1.101x | 9/22 | 1.094x |
| `nomutex` | 5 | `sq_mmap` | 25/47 | 20/31 | 5/16 | 1.111x | 12/22 | 1.115x |
| `fullmutex` | 3 | `sq_stock` | 24/47 | 19/31 | 5/16 | 1.077x | 11/22 | 1.052x |
| `fullmutex` | 3 | `sq_tuned` | 20/47 | 19/31 | 1/16 | 1.016x | 6/22 | 0.963x |
| `fullmutex` | 3 | `sq_mmap` | 18/47 | 14/31 | 4/16 | 0.993x | 7/22 | 0.954x |

Under `nomutex` (5 rounds), `bsqlite` beats all three SQLite configs on **20/47** scoring rows and **7/22** families (`PREPARE`, `COUNT`, `SUM`, `GROUP_BY`, `TOP_K`, `IN_NOT_IN`, `CREATE_INDEX`). Under `fullmutex` (3 rounds), it beats all three on **14/47** rows and **5/22** families.

### Equal-family breakdown (`nomutex`, 5 rounds)

| Family | R/W | Rows | `stock/bsq` | `tuned/bsq` | `mmap/bsq` | Beats all 3 |
|---|---|---:|---:|---:|---:|---|
| `PK` | read | 12 | 0.94x | 0.98x | 1.02x | false |
| `PREPARE` | read | 2 | 2.09x | 2.20x | 2.23x | true |
| `COUNT` | read | 2 | 1.51x | 1.62x | 2.14x | true |
| `SUM` | read | 2 | 1.23x | 1.29x | 1.29x | true |
| `FILTERED_AGG` | read | 2 | 0.88x | 0.90x | 0.88x | false |
| `GROUP_BY` | read | 2 | 3.98x | 12.56x | 11.20x | true |
| `TOP_K` | read | 2 | 1.20x | 1.28x | 1.17x | true |
| `FULL_SORT` | read | 1 | 0.95x | 1.22x | 1.11x | false |
| `IN_NOT_IN` | read | 2 | 1.86x | 1.91x | 1.52x | true |
| `JOIN` | read | 1 | 1.32x | 0.98x | 1.31x | false |
| `INDEXED_EQ` | read | 1 | 0.83x | 0.53x | 0.58x | false |
| `RANGE_SUM` | read | 1 | 0.84x | 0.81x | 0.78x | false |
| `RANGE_ROWS` | read | 1 | 0.59x | 0.52x | 0.59x | false |
| `APPEND_INSERT` | write | 2 | 0.75x | 0.74x | 0.67x | false |
| `RANDOM_INSERT` | write | 2 | 0.66x | 0.52x | 0.60x | false |
| `PLAIN_UPDATE` | write | 2 | 1.01x | 0.78x | 0.69x | false |
| `ARITH_UPDATE` | write | 2 | 1.14x | 1.02x | 0.97x | false |
| `DELETE` | write | 2 | 0.64x | 0.59x | 0.66x | false |
| `WAL_AUTOCOMMIT_INSERT` | write | 3 | 0.80x | 0.84x | 0.73x | false |
| `VACUUM` | write | 1 | 1.05x | 0.90x | 1.13x | false |
| `CREATE_INDEX` | write | 1 | 1.06x | 1.62x | 1.53x | true |
| `SPILLED_UPDATE` | write | 1 | 1.13x | 0.97x | 1.16x | false |

## Sensitivity checks (Suite B)

### 1. `bsqlite` ThinLTO (`--release`) vs `--release --lto=off`

| Workload | ThinLTO (ms) | ThinLTO insns | No-LTO (ms) | No-LTO insns | Insn ratio `nolto/thin` |
|---|---:|---:|---:|---:|---:|
| `mem_pk_scatter_1` | 101.39 | 745,451,320 | 149.00 | 867,292,525 | 1.163x |
| `del_ro_sum` | 139.82 | 1,621,849,954 | 308.10 | 3,029,389,945 | 1.868x |
| `del_ro_group_by` | 80.20 | 760,531,170 | 121.27 | 1,105,259,664 | 1.453x |
| `indexed_eq_100` | 208.47 | 921,388,809 | 251.84 | 1,052,661,557 | 1.143x |
| `wal_tx_range100_rows` | 200.70 | 1,691,853,248 | 244.06 | 1,937,576,684 | 1.145x |
| `create_index_50k` | 44.15 | 214,135,823 | 55.50 | 265,900,437 | 1.242x |

### 2. SQLite 3.45.1 rival ISA/compiler & mutex sensitivity

| Workload | `v3` `nomutex` insns | Distro `gcc` insns | `sys/v3` | `v3` `fullmutex` insns | `full/no` |
|---|---:|---:|---:|---:|---:|
| `mem_pk_scatter_1` | 608,725,772 | 798,715,232 | 1.312x | 699,111,859 | 1.149x |
| `del_ro_sum` | 1,770,465,891 | 1,985,284,228 | 1.121x | 1,770,645,948 | 1.000x |
| `del_ro_group_by` | 2,327,635,503 | 2,526,889,838 | 1.086x | 2,328,137,298 | 1.000x |
| `indexed_eq_100` | 448,093,663 | 592,352,820 | 1.322x | 498,975,565 | 1.114x |

### 3. SQLite `GROUP BY` under `PRAGMA temp_store=MEMORY`

On `del_ro_group_by` (10× `GROUP BY kind` over 100k rows), setting `PRAGMA temp_store=MEMORY` slows SQLite 3.45.1 by **2.70x** (228.37 ms → 615.89 ms), adds **+17.9% instructions** (2,327,634,009 → 2,745,251,766), and drops IPC from **3.04** to **1.29**. This explains why `bench_v2` reports `12.56x` / `11.20x` on `GROUP_BY` against `sq_tuned` / `sq_mmap` vs `3.98x` against `sq_stock` (and `3.07x` wall / `3.06x` insns in matched `temp_store=0` Suite A).

## Top bottlenecks & honest caveats

1. **wal_tx_range100_rows / scan_page transient read-ahead bypasses BufferPool:** In pkg/bsqlite/pool.blood:875, fn scan_page returns .Window(span) from a transient read-ahead buffer on a BufferPool miss instead of inserting pages into p.pool (and only hits p.pool if an earlier point lookup populated it). On a cold pool, 20k WAL BETWEEN sum queries execute 48,794 pread64 syscalls vs 449 in SQLite (108.7x; identical 48,795 across cache_size=-65536/-8192/16384/0), and 5k WAL BETWEEN row queries execute 12,279 vs 449 pread64 (27.3x) plus 4.34x more user instructions (1.692B vs 389.6M; 3,384 vs 779 insns/row). Even after prior PK lookups warm BufferPool (bench_v2), wal_tx_range100_rows stays 0.52x (15.0 us vs 7.86 us) and wal_tx_range100_sum 0.81x (7.93 us vs 6.46 us).
2. **Write-path user instruction overhead (random insert, delete, WAL autocommit):** Across the 13 write workloads in Suite A, bsqlite executes 1.53x more instructions (geomean sq/bsq=0.6539x). Worst: wal_ac_ins1k / wal_ac_ins1k_sync_off (28.1M vs 11.9M = 2.36x more insns, despite 2.48x fewer syscalls: 3,384 vs 8,393), wal_del10k (76.3M vs 37.2M = 2.05x), wal_ins50k_rnd (494.3M vs 277.3M = 1.78x), mem_ins50k_rnd (480.9M vs 276.2M = 1.74x).
3. **Secondary-index equality & WAL point-lookup instruction overhead:** indexed_eq_100 executes 2.06x more instructions (921.4M vs 448.1M, 0.62x wall); wal_tx_pk_scatter_1 executes 1.70x more (834.3M vs 490.6M, 0.81x wall); wal_ac_pk_scatter_1 executes 2.45x more (407.8M vs 166.2M, though wall is tied at 1.04x due to shared 80.6k fcntl/stat syscall cost).

### Caveats

- Shared KVM VM: wall-clock medians experience bimodal/scheduling jitter (23/31 Suite A rows marked Inconclusive by bbench's 95% CI gate). Rely on deterministic user-space instructions:u (A/A control differed by 23 instructions out of 1.622B) and paired 95% CIs rather than sub-10% point ratios.
- 28/31 Suite A workloads hit the --max-load 0.50 gate due to self-induced 1-minute loadavg (0.40 -> 0.86) from sequential single-core bbench execution with no competing jobs, and fell back to --max-load 2.0.
- In Suite A (bench_cell.c), WAL range scans run without prior PK lookups, exposing pkg/bsqlite's scan_page BufferPool bypass (48,794 vs 449 pread64 on wal_tx_range100_sum). In Suite C (bench_v2.c), 200k PK lookups run immediately before WAL range scans and pre-warm BufferPool, so Suite C reports warm-pool range timings (0.81x sum, 0.52x rows vs sq_tuned).
- In Suite A write workloads, an untimed fixture copy runs in --prepare, and the timed process appends a post-commit COUNT(*)/SUM(...) checksum query for stdout BLAKE3 parity (<2% overhead on 50k rows, slightly higher on 1k-10k rows). Suite C (bench_v2.c) times strictly around BEGIN..COMMIT with clock_gettime before verification.
- In Suite C (bench_v2.c), sq_tuned and sq_mmap set PRAGMA temp_store=MEMORY while bsqlite keeps temp_store=0. SQLite 3.45.1 is 2.70x slower on GROUP BY under temp_store=MEMORY (615.89 ms vs 228.37 ms; IPC drops 3.04 -> 1.29), inflating bench_v2's tuned/mmap GROUP_BY ratios (12.56x / 11.20x) relative to the matched temp_store=0 advantage (3.07x wall / 3.06x insns in Suite A; 3.98x vs sq_stock in Suite C).
- In Suite C, sq_stock uses SQLite's default cache_size=-2000 (~2 MiB), which is smaller than fix_100k_idx.db (2.9 MiB) and fix_40k_del_half.db (3.3 MiB), whereas bsqlite defaults to -8192 (8 MiB reader) / -16384 (16 MiB writer). Suite A sets PRAGMA cache_size=-65536 (64 MiB) on both engines.
- bsqlite supports one active execution per connection (single-threaded); Suite A compares against SQLite SQLITE_OPEN_NOMUTEX for a matched 1T comparison. Suite B measures FULLMUTEX (+11.4% to +14.8% instructions on FFI-heavy point/index lookups; ~0% on scans), and Suite C runs both nomutex (5 rounds) and fullmutex (3 rounds).
- In Suite C, bench_v2.c sweeps 4 engines in alternating order (A B C D | D C B A) per round rather than balanced Latin-square rotations.
- In blood 0.0.13, --release --cdylib defaults to --lto=thin (byte-identical output). Suite B shows --release --lto=off executes 1.14x-1.87x more instructions than --release.
