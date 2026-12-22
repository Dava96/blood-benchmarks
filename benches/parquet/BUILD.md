# parquet (`bparquet` — Wave 0)

Self-contained, zero-`unsafe`, zero-FFI Apache Parquet 1.0/2.0 columnar reader written in Blood `0.0.12` (`deps: []`, bundled sealed `std-store`), benchmarked head-to-head against an upgraded safe Rust `arrow-rs` rival (`parquet 54.3.1`, `#![forbid(unsafe_code)]`) and DuckDB `v1.5.5` (1 thread).

## Layout

- `.gitignore` — ignores generated `data/`, `out/`, and `.blood-db*/` locally so the ~466 MB corpus is never committed.
- `blood/package.blood` — standalone manifest (`name: "bparquet"`, `deps: []`, no `ffi`, no `unsafe`).
- `blood/thrift.blood` — typed `ParquetError` enum, resource limits (`MAX_THRIFT_DEPTH = 32`, `MAX_FOOTER_BYTES = 128 MiB`, `MAX_PAGE_BYTES = 64 MiB`, `MAX_RG_ROWS = 67,108,864`, `MAX_PAGE_VALUES = 16,777,216`, `MAX_LIST_LEN = 16,777,216`), exact signed 128-bit accumulator (`I128`), SWAR `popcount64`, and Thrift `TCompactProtocol` decoder.
- `blood/meta.blood` — Parquet metadata decoders (`FileMetaData`, `SchemaElement` including `LogicalType.INTEGER(isSigned)`, `FileMetaData.column_orders` `TYPE_DEFINED_ORDER`, `RowGroup`, `ColumnChunk`, `ColumnMetaData`, `Statistics`, `KeyValue`, `PageHeader` V1/V2/Dictionary) with bounded list caps (`MAX_KV_METADATA = MAX_PATH_LEN = MAX_ENCODINGS = 65,536`) and capped upfront `reserve` (`4,096`).
- `blood/snappy.blood` — zero-`unsafe` Snappy raw-block decompressor using `Vec.write_spare_u8` / `SpareWriter`, rejecting `target_len > MAX_PAGE_BYTES` (64 MiB) and `target_len > 22 * src_len + 64` before allocating, plus page codec dispatch for `UNCOMPRESSED`, `SNAPPY`, `ZSTD` (`std.compress.zstd.decompress_with_scratch_into`), and `GZIP` (`std.compress.gzip.decompress_into`).
- `blood/encoding.blood` — bounded RLE/Bit-Packed Hybrid decoder (`1..16` 8-at-a-time unpackers, `17..32` generic shift-register), O(1) all-valid definition-level fast path and bitset decoder, legacy MSB-first `BIT_PACKED` definition levels, direct SWAR/specialized dictionary-code equality scan into a `u64` selection bitset (`bw = 1, 2, 4, 5, 7`), sparse dictionary gather (`sum_selected_rle_dict_i64_dense`), and Parquet V2 `DELTA_BINARY_PACKED` (`INT32` decoded via full 64-bit zigzag before narrowing to `i32`, and `INT64`).
- `blood/reader.blood` — streaming row-group + column-pruned reader over positioned `std.sys.Fs.read_at` (default) and zero-`unsafe` `std.sys.Fs.mmap_ro_fd` (`--mmap`), sound row-group min/max statistics pruning (requiring `TYPE_DEFINED_ORDER`, skipping unsigned integers and floating-point `!=`), duplicate-safe dictionary equality pushdown, late-materialized selection-bitset aggregation with page skipping, and reused `QueryScratch` buffers.
- `blood/main.blood` — CLI supporting `info`, `count`, `sum --col <X>`, `stats [--col <X>]`, and `filter-sum [--query q1|q2] [--where <col><op><val>]... [--sum <col>]...` (plus optional `--mmap`).
- `blood/tests.blood` — 11 unit test suites covering arithmetic, Thrift, Snappy, RLE/SWAR (`bw = 2, 4, 5`), V1/V2/ZSTD/GZIP/`DELTA_BINARY_PACKED` (including >32-bit zigzag `INT32` `min_delta`), 34 malformed-input and allocation-bomb negative controls, unsigned/`column_orders`/`NaN` stats pruning, and duplicate dictionary entries (including `-0.0`/`+0.0`).
- `rust/` — upgraded safe Rust `arrow-rs` rival (`#![forbid(unsafe_code)]`, `parquet 54.3.1`, `arrow-array`, `arrow-arith`, `arrow-ord`, `arrow-select`, `arrow-schema 54.3.1`, `bytes 1.12.2`, `Cargo.lock` pinned) exposing the identical CLI plus `--io file|pooled|bytes` and `--filter-mode proj-filter|row-filter`.
- `queries/` — tracked DuckDB SQL corpus generator (`generate.sql`) and all 6 benchmark query files (`q_sum_uncomp.sql`, `q_sum_snappy.sql`, `q_sum_zstd.sql`, `q_q1_snappy.sql`, `q_q1_zstd.sql`, `q_info.sql`).
- `verify.sh` — standalone parity, scrub, regression, and `%zmm` verification script (338 checks).
- `bench.toml` — suite manifest and environment record.
- `../../results/v0.0.12/parquet.json` — canonical sanitized receipt with all 10 ABBA samples per command, 5-run control experiments, PMU counters, and BLAKE3 digests.

## Environment

Mirrors `[environment]` in `bench.toml`:

| Field | Value |
| :--- | :--- |
| CPU target | `x86-64-v3` (`0 %zmm` in both Blood binaries and the `blood 0.0.12` compiler) |
| Host CPU / OS | AMD EPYC 9554P 64-Core Processor (8 vCPU VM, Linux `6.12.115` `x86_64`, AVX-512 capable, 31.3 GiB RAM) |
| Caches | L1d `128 KiB × 4`, L2 `4 MiB × 4`, L3 `32 MiB × 1` |
| Blood compiler | `blood 0.0.12` (`#c289a641`, store vintage `#6d46aeab`), `BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3` |
| C compiler | `Ubuntu clang version 18.1.3 (1ubuntu1)` |
| Rust rival | `rustc 1.100.1 (20ddd0171 2026-11-25)`, `parquet 54.3.1`, `arrow-*{array,arith,ord,select,schema} 54.3.1`, `bytes 1.12.2`, `snap 1.1.2`, `zstd-sys 2.2.0+zstd.1.6.0`, `flate2 1.1.11`, `RUSTFLAGS="-C target-cpu=x86-64-v3"`, `opt-level=3`, `lto="thin"`, `codegen-units=1`, `#![forbid(unsafe_code)]` |
| DuckDB rival | `v1.5.5 (Variegata) d8cdaa33fd` (prebuilt Linux `x86_64` CLI, pinned `SET threads=1`) |
| libc | `glibc 2.39-0ubuntu8.9` |
| Locale | `LC_ALL=C` |
| Pinning | `taskset -c 2` (installed `bbench 0.1.0` predates `--pin`) |
| PMU counters | `perf_event_paranoid = 1`; 3 user-space events (`instructions:u`, `cycles:u`, `branch-misses:u`, IPC) |
| Allocators | Blood default zero-RC 24B buffers (`libc.so.6`) vs Rust default `glibc 2.39` `malloc` (and `rust-arrow-rs-tuned` with `GLIBC_TUNABLES=glibc.malloc.mmap_threshold=33554432:glibc.malloc.trim_threshold=33554432`) vs DuckDB BufferManager / `glibc 2.39` |

## ISA, I/O, Safety, and Fairness Disclosures

1. **`%zmm` instruction audit:**
   - `bparquet-rel`: **0** `%zmm`
   - `bparquet-thin`: **0** `%zmm`
   - `blood 0.0.12` compiler: **0** `%zmm`
   - `duckdb`: **0** `%zmm`
   - `rparquet`: **52** `%zmm` — all 52 reside in `crc32fast::specialized::pclmulqdq::calculate_avx512` (runtime-dispatched AVX-512 CRC32 used only for GZIP/CRC, never invoked in the timed `UNCOMPRESSED`/`SNAPPY`/`ZSTD` benchmarks).
   - Shared `glibc 2.39` `libc.so.6` provides identical runtime-dispatched `memcpy`/`memmove`/`strlen` to all three binaries.
2. **SWAR dictionary-equality bit widths:** `filter_and_rle_eq_dense` in `blood/encoding.blood` implements specialized/SWAR 64-row fast paths for `bw = 1, 2, 4, 5, 7` (which match this corpus's `flag` 2-bit, `vendor` 5-bit, and `tag` 7-bit dictionary-encoded columns). Every other bit width (`3, 6, 8..32`) falls back to scalar `unpack8_u32`. When a dictionary contains duplicate matching entries (`match_count > 1`, including `-0.0`/`+0.0`) or the predicate column is floating-point, `apply_predicate_chunk` disables single-code pushdown and falls back to the general dictionary evaluation path.
3. **I/O modes and `--mmap` TOCTOU/SIGBUS semantics:** `blood-rel` and `blood-thin` use positioned `std.sys.Fs.read_at`, copying each column chunk into a reused owned buffer (peak RSS `9.68–19.31 MiB`). `blood-rel-mmap` and `blood-thin-mmap` use zero-`unsafe` `std.sys.Fs.mmap_ro_fd` (zero-copy demand-paged mapping, peak RSS `23.68–78.81 MiB`). **Warning:** `--mmap` maps the underlying file directly and is **not** memory-stable if another process concurrently mutates or truncates the file; concurrent truncation can deliver `SIGBUS`. Use default `read_at` for untrusted or concurrently modified files.
4. **Upgraded Rust `arrow-rs` rival & glibc `brk`/mmap-threshold analysis:**
   - **Accumulation:** Replaced per-row `v as i128` with 4-way exact `i128` accumulation for `INT64` and chunked `i32 -> i64 -> i128` accumulation for `INT32` over `NullBuffer::valid_slices()` (preserving exact overflow-proof `i128` sums matching Blood's `I128` and DuckDB's `HUGEINT`). This lowered `sum_uncompressed` instructions from `78.06M` to `63.08M` (fewer than `blood-thin`'s `73.03M`).
   - **Vectorized `filter-sum`:** Replaced scalar `a.iter().map(...)` closures + `a.iter().flatten()` with idiomatic `arrow_ord::cmp` (`eq`/`neq`/`lt`/`lt_eq`/`gt`/`gt_eq`), `arrow_arith::boolean::and`, and `arrow_select::filter::filter` (using `BooleanArray::from_unary` for `Float64` to preserve IEEE 754 `NaN` semantics instead of `arrow-ord`'s `total_cmp`). Switching the default from `RowFilter` to projection+filter (`--filter-mode proj-filter`) cut Rust instructions from `2.04B` to `1.08B` on `filter_agg_snappy` and `2.60B` to `1.64B` on `filter_agg_zstd`, and avoids the `parquet 54.3.1` V2 `RowFilter` panic (`encodings/decoding.rs:798`).
   - **Why `rust-arrow-rs-tuned` is reported:** Because DuckDB 1.5.5 does not emit a Parquet `OffsetIndex`, `parquet 54.3.1`'s `SerializedPageReaderState::Values` (`serialized_reader.rs:783`) always calls `ChunkReader::get_read` and allocates a fresh `Vec::with_capacity(data_len)` (~8 MiB per row group on `sum_uncompressed`). Under default `glibc 2.39`, that triggers `brk` grow/trim churn (`12,322` minor faults, `69.28 ms`). Even a whole-file `Bytes::from(std::fs::read(..))` reader (`--io bytes`) or pooled `get_bytes` reader (`--io pooled`) hits `get_read` when no `OffsetIndex` exists (and `--io bytes` reads all 274 MB instead of 80 MB, running in `238.71 ms`). Setting `GLIBC_TUNABLES=glibc.malloc.mmap_threshold=33554432:glibc.malloc.trim_threshold=33554432` eliminates the `brk` trim churn (`4,263` minor faults, `42.12 ms`) without changing any Rust code or allocator. Both default `rust-arrow-rs` and `rust-arrow-rs-tuned` are reported in every data workload table. The remaining `25.63 ms` vs `42.12 ms` gap reflects `arrow-rs` copying each 8 MiB page into both the page `Vec<u8>` and `Int64Array` batches (`20.88 MiB` RSS, `4,263` minor faults vs `bparquet`'s single reused 8 MiB buffer, `9.79 MiB` RSS, `2,045` minor faults).
5. **Sound statistics pruning & DoS hardening:** Both `bparquet` and `rparquet` require `FileMetaData.column_orders` = `TYPE_DEFINED_ORDER` and non-deprecated `min_value`/`max_value` before pruning, skip min/max pruning for unsigned integers (`UINT_8..UINT_64` or `LogicalType.INTEGER(isSigned=false)`) and non-lexicographic byte arrays (`DECIMAL`, `INTERVAL`, `UUID`), and never prune floating-point `!=` (since `Statistics` carries no `nan_count == 0`, and `x != NaN` is true for every non-null row). `bparquet` also rejects `rg_rows > 67,108,864`, `num_values > 16,777,216`, `page_bytes > 64 MiB`, Snappy `target_len > 22 * src_len + 64`, `BYTE_ARRAY` dict `count > payload_len / 4`, `DELTA_BINARY_PACKED` `block_size`/`miniblocks_per_block > 16,777,216`, and `key_value_metadata`/`path_in_schema`/`encodings` `> 65,536` (with upfront reserve capped at `4,096`).
6. **Host load and `NOISY` warning count:** An unrelated background compiler workload ran on other cores of the 8-vCPU VM during the timed suite (host 1-minute load `3.39–3.91`), so `bbench` used `--max-load 4.0` (with `--lock` and `taskset -c 2`). Across all **39** command rows in the 6 main workloads, **27** emitted a `bbench` `NOISY` warning (`CV > 10%` or outlier beyond `Q3 + 3×IQR`): `sum_uncompressed` 2/7, `sum_snappy` 6/7, `sum_zstd` 6/7, `filter_agg_snappy` 4/7, `filter_agg_zstd` 5/7, `info` 4/4. On `sum_snappy`, `blood-thin-mmap` exhibited bimodal host scheduling (`100.47 ms` median, 95% CI `[67.72 .. 107.48 ms]`, `20.4%` CV) versus `70.32 ms` for `blood-rel-mmap`; all samples are retained verbatim. Deterministic user-space `instructions:u` matched a quiet-host (`load 0.08–0.29`) 5-run probe to 4 significant digits.
7. **DuckDB CLI startup overhead:** Each DuckDB invocation starts a fresh CLI process (`23.94 ms` / `58.75M` instructions on `info`), compared to `0.984 ms` for `blood-thin` and `1.633 ms` for `rparquet`. Both raw and startup-adjusted deltas are reported below.
8. **Sparse dictionary gather:** `sum_selected_rle_dict_i64_dense` validates every run header's byte bounds and skips unpacking unselected 64-row groups, bounds-checking dictionary indices on every selected row (matching Arrow `RowSelection` and DuckDB late materialization). Full scans (`sum`, `stats`) validate every code.
9. **`bbench` binary metadata:** Every timed invocation passed one explicit `--bin` flag per command, aligning stripped sizes and linkage cleanly across all rows (GNU `strip` values are also verified directly in the Binary Sizes table).

## Dataset Generation

Generate the deterministic Apache Parquet corpus into the ignored `data/` directory using the tracked `queries/generate.sql` script (DuckDB `v1.5.5`):

```sh
mkdir -p data && duckdb -f queries/generate.sql
```

The main 10M-row files (10 row groups) are `274,356,482 B` (`UNCOMPRESSED`, SHA-256 `872a33ed…`), `145,861,180 B` (`SNAPPY`, SHA-256 `fe8a032a…`), and `36,508,908 B` (`ZSTD`, SHA-256 `be47edd1…`). DuckDB writes `id`, `amount_cents`, and `distance` as `PLAIN`, and `vendor` (5-bit), `flag` (2-bit), `tip_cents` (13-bit), and `tag` (7-bit) as `PLAIN_DICTIONARY` in 32-group (256-value) bit-packed runs, with `column_orders` = `TYPE_DEFINED_ORDER`. `trips_null_*` adds 500k-row nullable variants (`UNCOMPRESSED`, `SNAPPY`, `ZSTD`, `GZIP`, and `PARQUET_VERSION V2` `SNAPPY`).

## Build & Verify

```sh
export LC_ALL=C BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3
mkdir -p out data
duckdb -f queries/generate.sql
(cd blood && blood --db ../.blood-db load . && blood --db ../.blood-db check . && blood --db ../.blood-db lint .)
(cd blood && blood --db ../.blood-db test tests.blood)
(cd blood && BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood --db ../.blood-db test tests.blood)
(cd blood && blood --db ../.blood-db build --release bparquet.main -o ../out/bparquet-rel)
(cd blood && blood --db ../.blood-db build --release --lto=thin bparquet.main -o ../out/bparquet-thin)
(cd rust && RUSTFLAGS="-C target-cpu=x86-64-v3" cargo build --release)
sh ./verify.sh
```

### Parity & Verification Summary

- `blood check .`: **pass** (0 errors).
- `blood lint .`: **pass** (`0 lint findings`).
- `blood test tests.blood`: **11/11 pass** (both normal and `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`), including **34** malformed-Parquet and allocation-bomb negative controls (`num_rows = 2^40`, `bitset_reset > MAX_RG_ROWS`, Snappy `256 MiB` and `16 MiB` expansion-ratio bombs, RLE `num_values` bombs, `DataPageHeader` `num_values` bomb, `DELTA_BINARY_PACKED` `total_count`/`block_size` bombs, `BYTE_ARRAY` dict reserve bomb, `key_value_metadata` and `path_in_schema` `> 65,536` bombs), unsigned/`column_orders`/`NaN` stats pruning, duplicate dictionary entries + `-0.0`/`+0.0`, `DELTA_BINARY_PACKED` `INT32` 64-bit zigzag decoding, and SWAR `bw = 2, 4, 5`.
- `sh ./verify.sh`: **338/338 PASS** (`fail=0 skip=0`) across all 8 files (`UNCOMPRESSED`, `SNAPPY`, `ZSTD`, `GZIP`, nullable variants, and V2 `SNAPPY`) comparing `bparquet-rel`, `bparquet-thin`, `--mmap`, `rparquet` (including `--io pooled`, `--io bytes`, `--filter-mode row-filter`), and `duckdb`, plus all 6 tracked `queries/*.sql` files, 4 standalone `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1` runs, real DuckDB-generated `NaN != 5.0`, `-0.0 == 0.0`, `UINTEGER` regression checks, and `0 %zmm` checks.
- Metadata-only `info` proof: `strace -e trace=pread64` on `trips_uncompressed.parquet` (`274,356,482 B`) showed exactly **3** `pread64` calls reading `4 + 8 + 6,670 = 6,682 B` (`0.0024%` of the file, zero data pages read).
- V2 `BYTE_STREAM_SPLIT` (`distance` in `trips_null_v2_snappy.parquet`): cleanly rejected with `ParquetError.UnsupportedEncoding { code: 9 }`.
- Static safety: `0` `unsafe` tokens in Blood code (only comments/docs), `#![forbid(unsafe_code)]` in `rparquet`, `0` `@intrinsic("rt_...")`, `0` `dbg(`, `0` `TODO`/`FIXME`.
- `bbench --verify`: **6/6 PASS** (exact full 64-hex BLAKE3 stdout + exit 0 across Blood, Rust `arrow-rs`, Rust glibc-tuned, and DuckDB 1T).

## Binary Sizes

| Binary | Raw Bytes | Stripped Bytes (GNU `strip`) | `.text` Bytes | Shared Libs | `%zmm` | vs `bparquet-thin` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `bparquet-thin` (`--release --lto=thin`) | 504,944 | **504,936** (493.1 KiB) | 403,434 | 1 (`libc.so.6`) | 0 | 1.00x |
| `bparquet-rel` (`--release`) | 515,120 | **515,112** (503.0 KiB) | 411,090 | 1 (`libc.so.6`) | 0 | 1.02x |
| `rparquet` (Rust `parquet 54.3.1`) | 9,530,464 | **8,258,528** (7.88 MiB) | 6,915,495 | 3 | 52 (`crc32fast`) | 16.36x |
| `duckdb` (`v1.5.5` CLI) | 61,936,648 | **50,887,808** (48.53 MiB) | 37,156,192 | 7 | 0 | 100.78x |

## Benchmark Results (10-run ABBA, warmup 3, core 2, warm cache)

Throughput (`Raw MiB/s`) is `uncompressed_column_chunk_bytes / 1,048,576 / median_s`. Ratios are `rival_median / target_median` (`> 1.00x` means faster than the rival). Host 1-minute load was `3.39–3.91` (`--max-load 4.0`, `27/39` rows flagged `NOISY`; see Disclosure 6).

### `sum_uncompressed`

SUM(amount_cents) over 10M rows (UNCOMPRESSED, PLAIN INT64, 1 column pruned). Parity: `PASS` (BLAKE3 `83bbc799ba8eae13…`, exit 0, host 1m load `3.39`, `NOISY`: `2/7`).

| Target | I/O | Median ± MAD | 95% CI | CV | Raw MiB/s | Insns:u | Cycles | IPC | MinFlt | Peak RSS | vs Rust | vs Rust (tuned) | vs DuckDB 1T | NOISY |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `blood-rel` | `read_at` | 26.50 ms ± 370.2 µs | [24.57 ms .. 26.86 ms] | 7.9% | 2879 | 85.54M | 19.22M | 4.45 | 2,048 | 9.68 MiB | 2.61x | 1.59x | 2.80x | no |
| `blood-thin` | `read_at` | 25.63 ms ± 872.5 µs | [23.97 ms .. 26.35 ms] | 6.7% | 2977 | 73.03M | 17.28M | 4.23 | 2,045 | 9.79 MiB | 2.70x | 1.64x | 2.90x | no |
| `blood-rel-mmap` | `mmap_ro_fd` | 19.15 ms ± 387.9 µs | [17.75 ms .. 19.64 ms] | 7.4% | 3985 | 85.53M | 30.08M | 2.84 | 1,322 | 78.81 MiB | 3.62x | 2.20x | 3.88x | no |
| `blood-thin-mmap` | `mmap_ro_fd` | 18.54 ms ± 335.8 µs | [17.56 ms .. 18.82 ms] | 7.7% | 4116 | 73.02M | 27.87M | 2.62 | 1,318 | 78.81 MiB | 3.74x | 2.27x | 4.00x | no |
| `rust-arrow-rs` | `file_read` | 69.28 ms ± 1.74 ms | [63.72 ms .. 71.08 ms] | 8.4% | 1101 | 63.08M | 80.36M | 0.79 | 12,322 | 20.43 MiB | 1.00x | 0.61x | 1.07x | no |
| `rust-arrow-rs-tuned` | `file_read` + glibc | 42.12 ms ± 2.84 ms | [34.63 ms .. 44.06 ms] | 12.1% | 1811 | 63.21M | 48.24M | 1.31 | 4,263 | 20.88 MiB | 1.64x | 1.00x | 1.76x | yes |
| `duckdb-1t` | `file_read` | 74.23 ms ± 6.76 ms | [52.45 ms .. 77.83 ms] | 17.9% | 1028 | 224.91M | 144.28M | 1.56 | 3,456 | 34.59 MiB | 0.93x | 0.57x | 1.00x | yes |

### `sum_snappy`

SUM(amount_cents) over 10M rows (SNAPPY, PLAIN INT64, 1 column pruned). Parity: `PASS` (BLAKE3 `83bbc799ba8eae13…`, exit 0, host 1m load `3.36`, `NOISY`: `6/7`).

| Target | I/O | Median ± MAD | 95% CI | CV | Raw MiB/s | Insns:u | Cycles | IPC | MinFlt | Peak RSS | vs Rust | vs Rust (tuned) | vs DuckDB 1T | NOISY |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `blood-rel` | `read_at` | 81.67 ms ± 7.18 ms | [78.46 ms .. 106.67 ms] | 20.4% | 934 | 1.25B | 225.09M | 5.54 | 4,506 | 19.26 MiB | 1.29x | 1.08x | 1.50x | yes |
| `blood-thin` | `read_at` | 83.40 ms ± 10.34 ms | [77.78 ms .. 116.55 ms] | 21.7% | 915 | 1.23B | 233.26M | 5.29 | 4,503 | 19.31 MiB | 1.26x | 1.06x | 1.47x | yes |
| `blood-rel-mmap` | `mmap_ro_fd` | 70.32 ms ± 4.22 ms | [66.19 ms .. 91.70 ms] | 23.0% | 1085 | 1.25B | 216.96M | 5.75 | 2,823 | 58.13 MiB | 1.50x | 1.25x | 1.74x | yes |
| `blood-thin-mmap` | `mmap_ro_fd` | 100.47 ms ± 10.59 ms | [67.72 ms .. 107.48 ms] | 20.4% | 759 | 1.23B | 285.37M | 4.32 | 2,819 | 58.25 MiB | 1.05x | 0.88x | 1.22x | yes |
| `rust-arrow-rs` | `file_read` | 105.31 ms ± 7.93 ms | [94.33 ms .. 116.27 ms] | 13.4% | 724 | 722.98M | 268.61M | 2.69 | 6,666 | 17.94 MiB | 1.00x | 0.84x | 1.16x | yes |
| `rust-arrow-rs-tuned` | `file_read` + glibc | 88.06 ms ± 2.37 ms | [87.08 ms .. 95.76 ms] | 6.3% | 866 | 723.15M | 254.02M | 2.85 | 3,538 | 18.10 MiB | 1.20x | 1.00x | 1.39x | no |
| `duckdb-1t` | `file_read` | 122.21 ms ± 1.77 ms | [120.18 ms .. 123.33 ms] | 3.0% | 624 | 1.10B | 347.63M | 3.17 | 4,691 | 39.21 MiB | 0.86x | 0.72x | 1.00x | yes |

### `sum_zstd`

SUM(amount_cents) over 10M rows (ZSTD, PLAIN INT64, 1 column pruned). Parity: `PASS` (BLAKE3 `83bbc799ba8eae13…`, exit 0, host 1m load `3.46`, `NOISY`: `6/7`).

| Target | I/O | Median ± MAD | 95% CI | CV | Raw MiB/s | Insns:u | Cycles | IPC | MinFlt | Peak RSS | vs Rust | vs Rust (tuned) | vs DuckDB 1T | NOISY |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `blood-rel` | `read_at` | 84.25 ms ± 1.72 ms | [83.04 ms .. 90.93 ms] | 8.1% | 906 | 1.30B | 272.89M | 4.78 | 2,754 | 12.42 MiB | 1.25x | 1.23x | 1.56x | no |
| `blood-thin` | `read_at` | 83.42 ms ± 1.12 ms | [82.24 ms .. 85.21 ms] | 14.5% | 915 | 1.29B | 271.24M | 4.75 | 2,751 | 12.55 MiB | 1.26x | 1.24x | 1.58x | yes |
| `blood-rel-mmap` | `mmap_ro_fd` | 81.78 ms ± 1.68 ms | [80.31 ms .. 84.74 ms] | 14.1% | 933 | 1.30B | 275.84M | 4.73 | 2,297 | 23.68 MiB | 1.29x | 1.26x | 1.61x | yes |
| `blood-thin-mmap` | `mmap_ro_fd` | 83.61 ms ± 3.61 ms | [81.33 ms .. 100.09 ms] | 14.7% | 913 | 1.29B | 279.89M | 4.61 | 2,294 | 23.87 MiB | 1.26x | 1.24x | 1.58x | yes |
| `rust-arrow-rs` | `file_read` | 105.32 ms ± 7.35 ms | [100.08 ms .. 148.46 ms] | 29.6% | 724 | 1.29B | 323.79M | 3.99 | 6,186 | 17.45 MiB | 1.00x | 0.98x | 1.25x | yes |
| `rust-arrow-rs-tuned` | `file_read` + glibc | 103.27 ms ± 11.78 ms | [94.31 ms .. 135.03 ms] | 20.0% | 739 | 1.29B | 331.60M | 3.89 | 3,326 | 17.45 MiB | 1.02x | 1.00x | 1.28x | yes |
| `duckdb-1t` | `file_read` | 131.74 ms ± 16.12 ms | [119.35 ms .. 163.18 ms] | 20.5% | 579 | 1.48B | 409.87M | 3.62 | 3,817 | 35.70 MiB | 0.80x | 0.78x | 1.00x | yes |

### `filter_agg_snappy`

WHERE vendor = 3 AND flag = 1 -> COUNT(*), SUM(amount_cents), SUM(tip_cents) (SNAPPY, 4 columns). Parity: `PASS` (BLAKE3 `c79930ab9cdaf46b…`, exit 0, host 1m load `3.63`, `NOISY`: `4/7`).

| Target | I/O | Median ± MAD | 95% CI | CV | Raw MiB/s | Insns:u | Cycles | IPC | MinFlt | Peak RSS | vs Rust | vs Rust (tuned) | vs DuckDB 1T | NOISY |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `blood-rel` | `read_at` | 103.49 ms ± 3.03 ms | [100.63 ms .. 108.85 ms] | 12.4% | 972 | 1.65B | 310.32M | 5.33 | 3,470 | 15.33 MiB | 1.40x | 1.27x | 1.71x | yes |
| `blood-thin` | `read_at` | 99.23 ms ± 1.66 ms | [98.12 ms .. 107.49 ms] | 14.0% | 1014 | 1.57B | 299.15M | 5.26 | 3,468 | 15.22 MiB | 1.46x | 1.32x | 1.78x | yes |
| `blood-rel-mmap` | `mmap_ro_fd` | 101.10 ms ± 8.88 ms | [92.28 ms .. 117.00 ms] | 15.1% | 995 | 1.65B | 324.95M | 5.09 | 3,088 | 63.67 MiB | 1.43x | 1.30x | 1.75x | yes |
| `blood-thin-mmap` | `mmap_ro_fd` | 97.38 ms ± 4.03 ms | [95.31 ms .. 136.84 ms] | 20.2% | 1033 | 1.57B | 316.34M | 4.98 | 3,085 | 64.00 MiB | 1.49x | 1.35x | 1.81x | yes |
| `rust-arrow-rs` | `file_read` | 144.80 ms ± 6.07 ms | [134.05 ms .. 147.78 ms] | 6.8% | 695 | 1.08B | 390.39M | 2.77 | 11,852 | 25.54 MiB | 1.00x | 0.90x | 1.22x | no |
| `rust-arrow-rs-tuned` | `file_read` + glibc | 131.01 ms ± 6.52 ms | [126.66 ms .. 147.04 ms] | 8.5% | 768 | 1.08B | 383.42M | 2.82 | 5,010 | 24.48 MiB | 1.11x | 1.00x | 1.35x | no |
| `duckdb-1t` | `file_read` | 176.54 ms ± 15.07 ms | [161.01 ms .. 189.15 ms] | 8.3% | 570 | 1.44B | 484.43M | 2.98 | 8,173 | 53.54 MiB | 0.82x | 0.74x | 1.00x | no |

### `filter_agg_zstd`

WHERE vendor = 3 AND flag = 1 -> COUNT(*), SUM(amount_cents), SUM(tip_cents) (ZSTD, 4 columns). Parity: `PASS` (BLAKE3 `c79930ab9cdaf46b…`, exit 0, host 1m load `3.79`, `NOISY`: `5/7`).

| Target | I/O | Median ± MAD | 95% CI | CV | Raw MiB/s | Insns:u | Cycles | IPC | MinFlt | Peak RSS | vs Rust | vs Rust (tuned) | vs DuckDB 1T | NOISY |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `blood-rel` | `read_at` | 106.95 ms ± 3.66 ms | [104.13 ms .. 126.15 ms] | 13.5% | 940 | 1.65B | 360.84M | 4.58 | 2,589 | 11.83 MiB | 1.33x | 1.22x | 1.51x | yes |
| `blood-thin` | `read_at` | 104.53 ms ± 4.92 ms | [102.29 ms .. 136.78 ms] | 15.3% | 962 | 1.57B | 351.43M | 4.48 | 2,585 | 11.91 MiB | 1.37x | 1.25x | 1.55x | yes |
| `blood-rel-mmap` | `mmap_ro_fd` | 107.36 ms ± 2.55 ms | [105.22 ms .. 123.19 ms] | 11.7% | 937 | 1.65B | 365.84M | 4.52 | 2,473 | 25.19 MiB | 1.33x | 1.22x | 1.51x | yes |
| `blood-thin-mmap` | `mmap_ro_fd` | 104.06 ms ± 3.39 ms | [102.08 ms .. 122.99 ms] | 12.5% | 967 | 1.57B | 357.50M | 4.40 | 2,472 | 25.36 MiB | 1.37x | 1.26x | 1.56x | yes |
| `rust-arrow-rs` | `file_read` | 142.73 ms ± 9.99 ms | [133.66 ms .. 156.56 ms] | 15.1% | 705 | 1.64B | 449.81M | 3.64 | 7,408 | 21.57 MiB | 1.00x | 0.92x | 1.13x | yes |
| `rust-arrow-rs-tuned` | `file_read` + glibc | 130.98 ms ± 5.96 ms | [126.40 ms .. 143.29 ms] | 8.7% | 768 | 1.64B | 421.56M | 3.88 | 5,113 | 24.94 MiB | 1.09x | 1.00x | 1.24x | no |
| `duckdb-1t` | `file_read` | 161.95 ms ± 7.12 ms | [154.97 ms .. 180.79 ms] | 9.6% | 621 | 1.81B | 520.26M | 3.48 | 4,612 | 39.60 MiB | 0.88x | 0.81x | 1.00x | no |

### `info`

Metadata-only footer read on 145.86 MB SNAPPY Parquet file (0 data pages read). Parity: `PASS` (BLAKE3 `b41c30d67a1d64c4…`, exit 0, host 1m load `3.91`, `NOISY`: `4/4`).

| Target | I/O | Median ± MAD | 95% CI | CV | Insns:u | Cycles | IPC | Peak RSS | vs Rust | vs DuckDB 1T | NOISY |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :--- |
| `blood-rel` | `read_at` | 1.009 ms ± 78.7 µs | [950.5 µs .. 1.167 ms] | 12.9% | 503.6K | 515.1K | 0.98 | 2.11 MiB | 1.62x | 23.72x | yes |
| `blood-thin` | `read_at` | 983.6 µs ± 69.5 µs | [931.1 µs .. 1.090 ms] | 10.6% | 493.8K | 518.0K | 0.95 | 2.05 MiB | 1.66x | 24.34x | yes |
| `rust-arrow-rs` | `file_read` | 1.633 ms ± 117.8 µs | [1.490 ms .. 1.819 ms] | 12.5% | 990.1K | 1.29M | 0.77 | 4.23 MiB | 1.00x | 14.66x | yes |
| `duckdb-1t` | `file_read` | 23.94 ms ± 2.35 ms | [21.17 ms .. 25.82 ms] | 12.0% | 58.75M | 52.08M | 1.13 | 28.21 MiB | 0.07x | 1.00x | yes |

### DuckDB CLI Startup-Adjusted Control (`duckdb-1t − 23.94 ms`)

Subtracting DuckDB's `info` baseline (`23.94 ms`, `58.75M` instructions) as an upper-bound CLI startup estimate:

| Workload | `blood-thin` (`read_at`) | `blood-thin-mmap` | `duckdb-1t` raw | `duckdb-1t` − 23.94 ms | Read vs adj. DuckDB | Mmap vs adj. DuckDB |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `sum_uncompressed` | 25.63 ms | 18.54 ms | 74.23 ms | 50.28 ms | 1.96x | 2.71x |
| `sum_snappy` | 83.40 ms | 100.47 ms* (rel: 70.32 ms) | 122.21 ms | 98.27 ms | 1.18x | 0.98x |
| `sum_zstd` | 83.42 ms | 83.61 ms | 131.74 ms | 107.80 ms | 1.29x | 1.29x |
| `filter_agg_snappy` | 99.23 ms | 97.38 ms | 176.54 ms | 152.60 ms | 1.54x | 1.57x |
| `filter_agg_zstd` | 104.53 ms | 104.06 ms | 161.95 ms | 138.00 ms | 1.32x | 1.33x |

*On `sum_snappy`, `blood-thin-mmap` experienced bimodal scheduling (`95% CI [67.72 .. 107.48 ms]`, `20.4%` CV); `blood-rel-mmap` was `70.32 ms` (`1.40x` vs adjusted DuckDB).

### Rival Strategy & I/O Controls (5-run ABBA, warmup 2, core 2, load 3.28–3.47)

| Control | Median ± MAD | CV | Insns:u | MinFlt | Peak RSS |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `blood-thin` | 28.44 ms ± 5.04 ms | 24.4% | 73.03M | 2,044 | 9.80 MiB |
| `blood-thin-tuned` | 24.39 ms ± 0.79 ms | 16.0% | 73.19M | 2,103 | 9.72 MiB |
| `rust-bytes` | 238.71 ms ± 12.30 ms | 10.6% | 66.32M | 71,450 | 275.12 MiB |
| `rust-pooled` | 73.80 ms ± 3.54 ms | 7.3% | 63.08M | 12,287 | 20.38 MiB |
| `rust-snappy-pf` | 165.81 ms ± 14.04 ms | 9.1% | 1.08B | 11,853 | 25.67 MiB |
| `rust-snappy-rf` | 263.34 ms ± 3.31 ms | 2.8% | 2.04B | 14,866 | 42.47 MiB |
| `rust-zstd-pf` | 148.91 ms ± 7.50 ms | 14.8% | 1.64B | 7,408 | 21.61 MiB |
| `rust-zstd-rf` | 260.48 ms ± 5.80 ms | 3.9% | 2.60B | 14,610 | 41.82 MiB |

Key takeaways:
- `GLIBC_TUNABLES` has negligible effect on `blood-thin`'s faults (`2,044` vs `2,103`, `p = 0.32`) because `bparquet` already reuses a single 8 MiB buffer, whereas it cuts `rparquet` minor faults from `12,322` to `4,263` on `sum_uncompressed`.
- `rust --io bytes` (`Bytes::from(std::fs::read(..))`) reads all 274 MB of `trips_uncompressed.parquet` (instead of the 80 MB projected column) and still hits `SerializedPageReaderState::Values` without an `OffsetIndex`, taking `238.71 ms` (`71,450` minor faults).
- `rust --filter-mode proj-filter` beats `row-filter` by `1.59x` on `filter_agg_snappy` (`1.08B` vs `2.04B` insns) and `1.75x` on `filter_agg_zstd` (`1.64B` vs `2.60B` insns), so `proj-filter` is the default in the main tables.

## Wave-0 Scope & Remaining Gaps

- Read-only (no Parquet writer).
- Flat `REQUIRED` and `OPTIONAL` schemas only (no nested group columns or `REPEATED` fields with repetition levels `> 0`).
- No `BYTE_STREAM_SPLIT`, `DELTA_LENGTH_BYTE_ARRAY`, `DELTA_BYTE_ARRAY`, or `RLE` boolean value pages (rejected cleanly with `ParquetError.UnsupportedEncoding`).
- No `INT96`, `DECIMAL`, or `FIXED_LEN_BYTE_ARRAY` decoding, and no `FLOAT`/`BOOLEAN` aggregation paths.
- No `LZO`, `BROTLI`, `LZ4`, or `LZ4_RAW` compression codecs (rejected cleanly with `ParquetError.UnsupportedCodec`).
- No Bloom filters, page-index (`ColumnIndex`/`OffsetIndex`) skipping, page CRC verification, external column chunks (`file_path`), or Parquet modular encryption.
- Single-threaded execution only (no parallel row-group decoding via `PoolTasks`).
