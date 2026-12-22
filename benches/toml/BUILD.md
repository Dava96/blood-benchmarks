# toml (`pkg/toml` — Blood 0.0.13)

Benchmarks Blood's pure-Blood, zero-`unsafe`, zero-FFI `pkg/toml` library (pinned to `anomalyco/blood@d55636d4ce536d48b0efaa3c3886f1fe924b7641`) against five Rust crates and Go's `BurntSushi/toml` across two separate tiers:

1. **DOM parse tier** (`parse` / `parse-batch`): validate UTF-8 + TOML grammar, construct each library's native DOM/table, and recursively walk every node to emit exact counts, UTF-8 byte-length sums, wrapping `int_sum`, canonicalized IEEE-754 `float_bits`, and an order-independent `splitmix64(fnv1a(bytes) ^ depth_mix)` content hash.
2. **Format-preserving CST edit tier** (`edit`): apply surgical in-place `set` operations preserving all comments, whitespace, indentation, and untouched lines, verified byte-for-byte identical between Blood `toml.edit_bytes_with` and Rust `toml_edit::DocumentMut`.

## Layout

- `blood/package.blood`, `blood/main.blood` — thin zero-`unsafe` Blood harness depending on `pkg/toml` (`blood_repo_dep = true`; `pkg/toml` is NOT copied into this repository — `run.sh` stages a copy from `$BLOOD_REPO/pkg/toml` into `.work/ws/` because `blood load` requires real directories rather than symlinks).
- `rust/` — Cargo workspace (`common`, `rtoml08`, `rtoml12`, `rtoml12-detable`, `rtoml-edit`, `rbasic-toml`, `rtaplo`), all `#![forbid(unsafe_code)]`, with pinned `Cargo.lock`.
- `go/` — Go module (`github.com/BurntSushi/toml v1.6.0`) with pinned `go.sum`.
- `gen_corpus.py` — deterministic generator for `rich-config.toml` (3,741,889 B), `edit-config.toml` (445,624 B), and the 4 `.ops` files.
- `corpus.sha256` — pinned SHA-256 digests for all 10 real `Cargo.lock` files, 15 real `Cargo.toml` manifests, generated configs/ops, and `toml-test-1.6.0.tar.gz`.
- `run.sh` — fetches & verifies the corpus (and prepares `toml-test` v1.6.0 file lists), builds all binaries (`x86-64-v3`), checks `%zmm`, runs parity + `BLOOD_RT_SCRUB=1`, and executes `bbench` (A/A control, direct 2-arm ABBA pairs vs `rtoml12-detable`, and the full multi-arm matrix).

## Reproducing

```sh
export BLOOD_REPO=/path/to/blood   # checked out at d55636d4ce536d48b0efaa3c3886f1fe924b7641
export BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3 LC_ALL=C
cd benches/toml
./run.sh
```

Set `BLOOD_BIN` if the compiler binary is not named `blood-0.0.13` on `PATH`, and `SKIP_BENCH=1` to only fetch, build, and verify parity.

## Headline Results (`results/v0.0.13/toml.json`)

Measured on AMD EPYC 9554P (8-vCPU Linux 6.12.115 x86_64 VM), pinned to core 2 (`taskset -c 2`), `bbench 0.1.0 --hw --lock --order abba --runs 10 --warmup 3`. All 8 main workloads + 2 controls passed exact 64-hex BLAKE3 stdout parity and exit code 0.

### DOM parse tier (median wall time / median `instructions:u` / peak RSS)

| Workload | Blood 0.0.13 thin-LTO | Blood 0.0.13 rel | Rust `toml` 1.2.3 thin | Rust `toml` 0.8.23 | Rust `toml_edit` 0.25.22 | Rust `basic-toml` 0.1.10 | Go `BurntSushi/toml` v1.6.0 | Rust `taplo` 0.14.0 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `parse_zed_lock_10x` (5.14 MB) | **33.58 ms** (172.4M, 7.9 MiB) | 34.76 ms (206.0M) | 107.45 ms (614.7M) — 3.20x | 201.38 ms (837.4M) — 6.00x | 195.45 ms (937.0M) — 5.82x | 239.87 ms (1.65B, 5.7 MiB) — 7.14x | 294.80 ms (2.44B) — 8.78x | 817.73 ms (3.29B) — 24.35x |
| `parse_locks_batch_5x` (9.36 MB) | **51.61 ms** (309.6M, 7.8 MiB) | 58.30 ms (368.8M) | 204.27 ms (1.11B) — 3.96x | 338.69 ms (1.53B) — 6.56x | 345.36 ms (1.69B) — 6.69x | 380.76 ms (2.72B, 6.9 MiB) — 7.38x | 618.59 ms (4.28B) — 11.99x | 1.342 s (5.34B) — 26.01x |
| `parse_manifests_batch_20x` (3.30 MB) | **21.90 ms** (136.0M, 2.8 MiB) | 25.26 ms (160.9M) | 81.42 ms (560.6M) — 3.72x | 129.91 ms (758.3M) — 5.93x | 121.71 ms (808.5M) — 5.56x | 145.05 ms (924.3M, 3.0 MiB) — 6.62x | 396.62 ms (2.57B) — 18.11x | 494.02 ms (2.67B) — 22.56x |
| `parse_rich_config_1x` (3.74 MB) | **97.56 ms** (249.0M, 50.5 MiB) | 101.78 ms (289.6M) | 231.30 ms (764.4M) — 2.37x | 344.15 ms (1.28B) — 3.53x | 366.93 ms (1.14B) — 3.76x | *(excluded: no datetimes)* | 782.27 ms (3.42B) — 8.02x | 3.445 s (7.30B) — 35.31x |

### Format-preserving CST edit tier (byte-for-byte identical output, comments preserved)

| Workload | Blood 0.0.13 thin-LTO | Blood 0.0.13 rel | Rust `toml_edit` 0.25.22 thin | Rust `toml_edit` 0.25.22 rel | Blood thin vs `toml_edit` thin |
| --- | --- | --- | --- | --- | --- |
| `edit_config_1op_5x` (445 KB, 1 op × 5) | **58.06 ms** (283.0M, 14.8 MiB) | 65.14 ms (321.1M) | 145.28 ms (769.7M, 26.8 MiB) | 171.07 ms (798.1M) | **2.50x faster** (2.72x fewer insn) |
| `edit_zed_lock_1op_5x` (514 KB, 1 op × 5) | **35.61 ms** (114.0M, 11.9 MiB) | 37.85 ms (129.9M) | 112.47 ms (519.2M, 17.8 MiB) | 119.58 ms (537.0M) | **3.16x faster** (4.55x fewer insn) |
| `edit_config_10op_3x` (445 KB, 10 ops × 3) | 217.19 ms (1.273B, 14.9 MiB) | 201.69 ms (1.416B) | **104.72 ms** (461.5M, 23.6 MiB) | 103.39 ms (478.6M) | **0.48x (2.07x slower, 2.76x more insn)** |
| `edit_zed_lock_10op_3x` (514 KB, 10 ops × 3) | 104.12 ms (558.8M, 12.1 MiB) | 121.46 ms (611.4M) | **68.72 ms** (311.5M, 17.7 MiB) | 71.66 ms (322.3M) | **0.66x (1.52x slower, 1.79x more insn)** |

## Fairness Disclosures & Bottleneck Analysis

- **`toml-test` v1.6.0 conformance (185 valid, 371 invalid TOML 1.0):**
  - Blood `Spec.V1_0` and Rust `toml` 0.8.23: **185/185 valid, 371/371 invalid rejected**.
  - Blood `Spec.V1_1`, Rust `toml` 1.2.3, and Rust `toml_edit` 0.25.22: **185/185 valid, 362/371 invalid rejected** (the 9 accepted are all TOML 1.1 relaxations: omitted seconds, multiline inline tables, trailing comma in inline table, `\xHH` escapes).
  - Rust `taplo` 0.14.0: 181/185 valid, 368/371 invalid rejected.
  - Go `BurntSushi/toml` v1.6.0: 185/185 valid, 349/371 invalid rejected (9 TOML 1.1 relaxations + 13 TOML 1.0 invalid cases).
  - Rust `basic-toml` 0.1.10: 164/185 valid, 367/371 invalid rejected. Uses a direct zero-backtracking `serde::de::Visitor` (not `#[serde(untagged)]`).
  - Per-file stdout checksum parity: **0 / 185 diffs** across Blood, `toml` 0.8.23, `toml` 1.2.3, `toml_edit` 0.25.22, and `BurntSushi/toml` v1.6.0.
- **Why Blood loses 10-op CST edits:** In `pkg/toml/edit.blood:1238-1250`, `edit_bytes_with` calls `check_bytes_with_cr` up front and once after every `EditOp` (`K+1` full-document validations), while `apply_set` (`:1050-1075`) rebuilds the full CST via `parse_cst_bytes_validated`, linearly scans `doc.sections`, and copies the entire buffer with `splice_one` on every op (`O(K*N)`). Rust `toml_edit::DocumentMut` parses once and serializes once (`O(N+K)`). Batching non-overlapping `ByteRange` splices from a single CST parse plus one final validation eliminates `K-1` CST rebuilds, `K` validations, and `K-1` full-buffer copies.
- **DOM parse hotspots:** On `rich-config.toml`, `perf record -e instructions:u` shows `toml.materialize_node_str` (9.30%), `toml.parser_key_value` (8.83%), shared `tomlbench.walk` (8.39%), `toml.parser_inline_table_exact` (6.00%), and duplicate-key checks (`key_same` + `field_lookup_raw` + `index_or_grow_field` = 9.86%). Blood's `check_bytes_with` validate-only path uses 118.2M insn/parse and 19.7 MiB RSS vs 249.0M insn/parse and 50.5 MiB RSS for full DOM parse + walk.
- **AVX-512 (`%zmm`) audit:** 0 `%zmm` in `blood-0.0.13`, both Blood binaries, and all Rust binaries. Go `gtoml` contains 485 `%zmm` instructions, all inside Go 1.27's standard runtime (`runtime.asyncPreempt.abi0` and runtime-dispatched `internal/runtime/gc/scan.expandAVX512_*`); 0 in `BurntSushi/toml`.
- **Host load caveat:** Unrelated processes ran on other vCPUs of the 8-vCPU VM during the timed run (host 1-minute load 1.10..2.12), so `--max-load 0.5` fell back to `2.0` (4 workloads) and `4.0` (6 workloads). Core 2 itself had no co-scheduling (1 voluntary, 1–2 involuntary context switches for Blood and Rust; wall time matches `usr + sys`). Deterministic `instructions:u` matched an earlier contended pass to 5 significant digits.
- **DOM representation:** `pkg/toml` stores `TomlValue.Table` as `Vec<Entry>` (document order, hash-checked for duplicates during parse) with 24B zero-RC `str` handles (inline small strings / `str_slice_v2`). Rust `toml` 0.8/1.2 uses `BTreeMap<String, Value>` with owned `String`s (`preserve_order` / `IndexMap` was probed on `toml` 1.2 and measured slightly slower than `BTreeMap`). Go uses `map[string]any` (GC-managed).

## `v0.1.0`+ Driver Prep & Parity Notes

- **Borrowed `DeTable` arm & direct 2-arm ABBA pairing:** `rust/rtoml12-detable/` (added in commit `8f0a111`, `#![forbid(unsafe_code)]`, parsing via `toml::de::DeTable::parse` with borrowed `Cow<str>` keys/strings and `BTreeMap` backing) remains in `rust/Cargo.toml` and `rust/Cargo.lock` (it was omitted from the `results/v0.0.15/toml.json` capture). `run.sh` builds `rtoml12-detable`, `rtoml12-detable-thin`, and `rtoml12-detable-ovf`, and runs both an A/A control (`aa_control_parse_zed_lock_10x`) and direct 2-arm ABBA pairs (`pair_parse_*_thin` and `pair_parse_*_rel`, with explicit `--bin` flags) against Blood on all four parse workloads before the full multi-arm matrix.
- **Current DOM parse parity & known gaps (deferred to a synchronized Linux-verified pass):** All drivers (`blood/main.blood`, `rust/common/src/lib.rs`, and `go/main.go`) currently emit counts (`tables`, `arrays`, `strings`, `ints`, `floats`, `bools`, `true`, `datetimes`), `key_bytes`, `str_bytes`, wrapping `int_sum`, wrapping canonicalized `float_bits` (`NaN -> 0x7ff8000000000000`, `±0.0 -> 0`), and an order-independent additive `hash` over `splitmix64(fnv1a(bytes) ^ depth_mix)` for keys and strings only. Updating this requires compiling and verifying `blood/main.blood`, all Rust binaries, and `go/main.go` together on Linux; the current gaps to close are:
  - **Key-value binding & scalar context:** keys are not bound to their values, and `ints`/`floats`/`bools` are accumulated globally without mixing depth or enclosing path (swapping two values at the same depth or two ints/floats/bools anywhere leaves stdout unchanged, and `-0.0` is collapsed into `+0.0`).
  - **Key order vs. array order:** table key order is intentionally order-independent because `pkg/toml` uses `Vec<Entry>`, Rust `toml`/`DeTable` use `BTreeMap`, and Go uses randomized `map[string]any`. However, array element order is not hashed either (no index mixing).
  - **Datetime contents:** every driver currently increments `datetimes += 1` without hashing date/time/offset fields or distinguishing offset-datetime, local-datetime, local-date, and local-time (note `go/main.go` decodes all four into `time.Time`, so a canonical representation must account for Go's `time.Time` loss of TOML datetime kind).
  - **Pre-bench coverage:** `rbasic-toml` is excluded from the pre-bench parity loop (no datetime support; checked by `bbench --verify` on the three non-datetime workloads), and `run.sh` writes `data/toml-test-{valid,invalid}.list` without yet executing the full `toml-test` v1.6.0 conformance sweep automatically.