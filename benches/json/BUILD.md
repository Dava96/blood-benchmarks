# json — Blood `std.json` vs `yyjson`, `simdjson`, and Go `encoding/json`

Pure-Blood (`0.0.13`, zero `unsafe`, zero custom C FFI) `std.json` benchmarked across **three strictly separated tiers** on the four canonical `simdjson-data` JSON corpora against `yyjson` 0.13.0 (C), `simdjson` v5.4.1 (C++17), and Go 1.27.4 `encoding/json`.

Latest receipt: [`results/v0.0.17/json.json`](../../results/v0.0.17/json.json) (marked **`exploratory`** — shared 8-vCPU KVM VM; earlier captures are under `results/v0.0.{13..16}/json.json`). Note: `benches/json/blood/package.blood` depends on `jsonbench` from `anomalyco/blood/bench/jsonbench/`; run via `BLOOD_SRC=/path/to/blood sh benches/json/run.sh`.

## Tiers (never mixed)

1. **`dom` (DOM parse + full structural checksum walk):**
   - `blood-doc-rel` / `blood-doc-thin`: `std.json.Doc.parse_bytes` (flat-arena zero-copy 16-byte `TapeNode` DOM, lazy `unesc` slab, shaped objects, strict UTF-8 validation, `O(1)` drop).
   - `blood-value-rel`: `std.json.decode_bytes<std.json.Value>` (owned heap-tree enum DOM, stores numbers as text strings decoded via `std.json.decode<f64>` during walk).
   - `yyjson-notrim`: `yyjson_read_opts(..., 0, NULL, &err)` + `yyjson_doc_free` with glibc `mallopt(M_TRIM_THRESHOLD, -1)` and `M_MMAP_THRESHOLD = 64 MiB` (**fair warm-heap baseline**; see allocator confounder below).
   - `yyjson-pool`: reused `yyjson_alc_pool_init` buffer (`yyjson_read_max_memory_usage(len, 0)`).
   - `yyjson-default`: unmodified glibc 2.39 `malloc`/`free` (retains default 128 KiB `M_TRIM_THRESHOLD`).
   - `simdjson-dom` / `simdjson-dom-reuse`: fresh vs reused `simdjson::dom::parser` over pre-loaded `simdjson::padded_string`.
   - `go-json`: `json.Unmarshal(data, &v)` (`v any`, `GOMAXPROCS=1`).
2. **`stream` (single-pass zero-DOM traversal + exact same checksum):**
   - `blood-pull-rel` / `blood-pull-thin`: `std.json.Pull.new(data)` (zero-DOM pull parser; scans `raw` via `std.bytes.find_byte(raw, '\\')` and unescapes via `std.json.key_str` only when a backslash is present).
   - `simdjson-od` / `simdjson-od-reuse`: fresh vs reused `simdjson::ondemand::parser`, consuming every key (`unescaped_key`), string (`get_string`), number (`get_double`), bool, and null, plus `doc.at_end()`.
   - `go-decoder`: `json.NewDecoder(bytes.NewReader(data))` + `dec.Token()` (`GOMAXPROCS=1`).
3. **`typed` (typed struct decode, `serde-rs/json-benchmark` schemas):**
   - `blood-typed-rel` / `blood-typed-thin`: `@derive(std.Json)` decoding `Canada`, `CitmCatalog`, and `Twitter`, reusing `bench/jsonbench/{schema.blood,codecs.blood}` verbatim from `anomalyco/blood@d55636d4`.
   - `blood-extract-pool-rel` / `blood-extract-pool-thin` (`typed-twitter-extract`): reuses one `std.json.Doc` arena across iterations (`Doc.parse_bytes_into`) and extracts `Twitter` fields in a single `DocFields` pass, borrowing decoded UTF-8 slices without allocating owned structs or copying strings (with duplicate-key, required-field, range, null, quoted-uint, hex-color, and enum validation) — matching `yyjson-extract-pool` 1:1 while keeping `blood-typed-*` strictly on `@derive(std.Json)`.
   - `yyjson-extract-pool` / `yyjson-extract`: parses the DOM and extracts matching typed fields via ordered `yyjson_obj_iter` + `yyjson_obj_iter_getn` (no C `Twitter`/`Status`/`User` structs, hash maps, or string copies allocated, except `float` arrays for `canada.json` rings).
   - `go-typed`: matching Go structs decoded via `json.Unmarshal` (`GOMAXPROCS=1`).

## Parity contract

Every workload is verified upfront by `bbench --verify` (exact BLAKE3 stdout + exit code `0`):

- **DOM & Stream:** prints `iters`, 10 summed structural `u64` counters (`objs`, `arrs`, `keys`, `strs`, `nums`, `trues`, `falses`, `nulls`, decoded UTF-8 `key_bytes`, decoded UTF-8 `str_bytes`), wrapping `u64` sums of per-string FNV-1a-64 hashes over decoded UTF-8 key and string bytes (`key_hash`, `str_hash` — order-independent across Go `map` iteration while hashing every byte of every string/key), and the wrapping `u64` sum of IEEE-754 `f64` bit patterns (`num_bits_sum`) across all iterations. *(Note: `results/v0.0.17/json.json` was captured before `key_hash`/`str_hash` were added and summed lengths only; it will be refreshed in `v0.1.0`.)* All 4 corpora have `0` duplicate keys and `0` negative zeros.
- **Typed:** prints summed counts, enum tags, decoded UTF-8 string byte lengths, integer sums, and `f32` coordinate bit sums (verified `0` double-rounding `f64 -> f32` discrepancies across all 111,126 `canada.json` numbers). **All typed arms match bit-for-bit across all 3 corpora.**
- **`BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`:** **8/8 PASS** on `blood-json-rel` and **8/8 PASS** on `blood-json-thin` (exact stdout match, exit `0`).
- **Static checks:** `blood check` ok, `blood lint` `0` findings, `0` non-comment `unsafe` tokens across harness, `jsonbench`, and `std/*json*`.

## Environment & binaries

- **Host:** AMD EPYC 9554P 64-Core Processor (8 vCPU VM, Linux `x86_64`, Ubuntu 24.04.5 LTS, kernel `6.12.115-linux-vm`, 32 MiB L3, 32 GiB RAM).
- **Blood:** `blood 0.0.13 (#23cf2d4e, store vintage #6d46aeab)`, SHA-256 `a945b9eb93c109ed34b1b42d400f4e12ad163fc620a23a1443b95b2215cd41eb`, `0 %zmm`, source pinned to `anomalyco/blood@d55636d4ce536d48b0efaa3c3886f1fe924b7641`. Env: `LC_ALL=C BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3 BLOOD_STD_STORE=0 BLOOD_OBJ_CACHE=0`.
- **Rivals:** `yyjson 0.13.0` (`64475360`), `simdjson v5.4.1` (`e1aec421`, `clang-23` 23.1.6), Go `1.27.4` (`encoding/json`, `GOAMD64=v3`, `GOMAXPROCS=1`).
- **Pinning & PMU:** `taskset -c 2` applied to `bbench` (inherited by children); `perf_event_paranoid=1` (user-space `instructions`, `cycles`, `branch-misses`, `IPC`).
- **A/A control (`blood-doc-thin` vs self, `twitter.json` × 80):** `50.61 ms` vs `50.86 ms` (CV `9.3%` / `11.6%`), `Inconclusive (Noisy): 0.98x [0.89..1.07]`, Welch `p = 0.76`.

| Binary | Flags / ISA | Raw (B) | Stripped (B) | Stripped (KiB) | `NEEDED` libs | `%zmm` | `%ymm` | `pclmul` |
| --- | --- | ---: | ---: | ---: | --- | ---: | ---: | ---: |
| `blood-json-rel` | `--release` (`x86-64-v3`) | 637,400 | 637,392 | 622.5 | `libc.so.6` | 0 | 2,177 | 0 |
| `blood-json-thin` | `--release --lto=thin` (`x86-64-v3`) | 662,872 | 662,864 | 647.3 | `libc.so.6` | 0 | 4,601 | 0 |
| `yyjson-bench` | `clang-23 -O3 -march=x86-64-v3 -flto=thin` | 178,208 | 174,536 | 170.4 | `libc.so.6` | 0 | 495 | 0 |
| `simdjson-bench` | `clang++-23 -O3 -march=x86-64-v3 -mpclmul -flto=thin -std=c++17` (AVX-512 off) | 213,352 | 199,280 | 194.6 | `libstdc++`, `libm`, `libgcc_s`, `libc` | 0 | 1,800 | 11 |
| `go-json` | `GOAMD64=v3 go build` | 3,978,504 | 2,620,408 | 2,559.0 | static | 485\* | 137 | 0 |

*\*`go-json` has `0 %zmm` inside `encoding/json`; all `485` are runtime-dispatched Go 1.27 runtime/GC assembly (`421` `internal/runtime/gc/scan.expandAVX512_*`, `64` `runtime.asyncPreempt.abi0`). Shared `libc.so.6` (glibc 2.39) contains `654` runtime-dispatched AVX-512 IFUNC instructions shared by Blood, `yyjson`, and `simdjson`; `libstdc++.so.6`, `libm.so.6`, and `libgcc_s.so.1` contain `0 %zmm`.*

## Critical allocator confounder on `yyjson`

Under default glibc 2.39 `malloc`/`free` (`yyjson-default`), `yyjson_doc_free` triggers `M_TRIM_THRESHOLD` (128 KiB) `brk` trimming on every iteration for `twitter` (`18,605` minor faults, `36.0 ms` sys), `citm` (`19,721` faults, `38.1 ms` sys), and `gsoc` (`19,522` faults, `52.3 ms` sys) — cutting throughput by >2x (`635` / `704` / `617 MiB/s`). Because Blood's runtime allocator keeps freed slabs warm (`496` / `839` / `2,156` faults), comparing against `yyjson-default` alone would exaggerate Blood's DOM win. Adding `yyjson-notrim` (`mallopt(M_TRIM_THRESHOLD, -1)`) and `yyjson-pool` (`yyjson_alc_pool_init`) removes the trimming overhead (`481`–`1,841` faults) and is used as the primary fair `yyjson` baseline.

## Results (1T, binary `MiB/s` = `total_bytes / (median_s * 1,048,576)`)

### Tier 1: DOM (`parse + full checksum walk`)

| Corpus (iters, MiB) | `blood-doc-rel` | `blood-doc-thin` | `yyjson-notrim` | `yyjson-pool` | `yyjson-default` | `simdjson-dom` | `simdjson-dom-reuse` | `blood-value-rel` | `go-json` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `twitter.json` (80, 48.18) | 919.8 | 1,009.1 | 1,419.4 | 1,395.1 | 635.4 | 1,452.1 | **1,514.4** | 233.1 | 49.8 |
| `citm_catalog.json` (30, 49.42) | 1,007.8 | 1,190.9 | 1,402.4 | 1,397.9 | 703.5 | 1,511.7 | **1,558.7** | 168.1 | 60.6 |
| `canada.json` (20, 42.94) | 359.0 | 370.8 | **580.0** | 557.1 | 482.0 | 485.3 | 500.8 | 101.3 | 33.7 |
| `gsoc-2018.json` (20, 63.47) | 1,362.9 | 1,513.2 | 1,408.6 | 1,320.8 | 617.2 | 1,793.9 | **1,832.6** | 326.4 | 112.9 |

Deterministic user-space `instructions` (`blood-doc-thin` vs `yyjson-notrim` / `simdjson-dom-reuse`):
- `twitter`: `469.8M` vs `304.9M` (`0.65x`) / `287.7M` (`0.61x`) — `go-json`: `6,117.6M` (`13.0x`)
- `citm`: `457.9M` vs `349.3M` (`0.76x`) / `308.6M` (`0.67x`) — `go-json`: `5,619.8M` (`12.3x`)
- `canada`: `1,197.5M` vs `853.4M` (`0.71x`) / `932.9M` (`0.78x`) — `go-json`: `11,217.7M` (`9.4x`)
- `gsoc`: `281.6M` vs `270.8M` (`0.96x`) / `184.4M` (`0.66x`) — `go-json`: `4,018.1M` (`14.3x`)

### Tier 2: Streaming / Pull / On-Demand

| Corpus (iters, MiB) | `blood-pull-rel` | `blood-pull-thin` | `simdjson-od` | `simdjson-od-reuse` | `go-decoder` |
| --- | ---: | ---: | ---: | ---: | ---: |
| `twitter.json` (80, 48.18) | 742.1 | 780.3 | **1,476.4** | 1,474.1 | 139.6 |
| `citm_catalog.json` (30, 49.42) | 998.9 | 1,038.0 | 1,500.9 | **1,647.4** | 216.9 |
| `canada.json` (20, 42.94) | 371.6 | 446.1 | **551.5** | 495.0 | 113.6 |
| `gsoc-2018.json` (20, 63.47) | 1,241.1 | 1,416.2 | 1,801.3 | **1,912.7** | 189.8 |

*(Note `blood-pull-thin` peak RSS is `2.6–5.3 MiB` vs `simdjson-od-reuse` `4.6–9.8 MiB` and `go-decoder` `7.4–13.0 MiB`.)*

### Tier 3: Typed struct decode

| Corpus (iters, MiB) | `blood-typed-rel` | `blood-typed-thin` | `yyjson-extract-pool` | `yyjson-extract` | `go-typed` |
| --- | ---: | ---: | ---: | ---: | ---: |
| `twitter.json` (80, 48.18) | 871.2 | **891.6** | 812.0 | 494.7 | 146.7 |
| `citm_catalog.json` (30, 49.42) | 1,957.2 | **2,104.8** | 1,701.0 | 821.2 | 225.2 |
| `canada.json` (20, 42.94) | 750.0 | **837.0** | 711.8 | 721.4 | 105.5 |

Deterministic user-space `instructions` (`blood-typed-thin` vs `yyjson-extract-pool` / `go-typed`):
- `twitter`: `362.6M` vs `501.6M` (`1.38x` fewer) / `2,835.0M` (`7.82x` fewer)
- `citm`: `231.2M` vs `317.6M` (`1.37x` fewer) / `2,263.4M` (`9.79x` fewer)
- `canada`: `544.9M` vs `726.0M` (`1.33x` fewer) / `5,097.5M` (`9.36x` fewer)

## Top bottlenecks (for next optimization pass)

1. **`Doc.parse_bytes` per-token instruction count (78–93% of DOM time) & `DocNode` walk checks (6–21%):**
   - Separate phase probe on `blood-json-thin`: `twitter` 79% parse / 20% walk / 0% drop; `citm` 80% / 19% / 0%; `canada` 78% / 21% / 0%; `gsoc` 93% / 6% / 0%.
   - On `canada.json`, `doc_parse_with_replay` classifies `{ "type": ...` as `.Pretty` and reserves only `n / 16 + 16 = 140,706` `TapeNode` slots for `167,187` actual nodes (forcing a 2x grow + copy per parse). Each 2-element `[lat, lon]` array also traverses `doc_parse_value -> doc_parse_array -> doc_try_read_leaf_gen -> doc_try_read_f64 -> std.f64_from_parts`, plus `DocNode.kind/elems/next/as_f64` repeat `idx >= doc.nodes.len()` bounds checks. (By contrast, `blood-typed-thin` executes `544.9M` instructions vs `blood-doc-thin`'s `1,197.5M` on `canada.json`, decoding directly to `f32` `Point` without tape allocation or `DocNode` walk.)
   - On `twitter.json`, non-ASCII UTF-8 bytes exit the `x < 128` AVX2 scan path, and structural dispatch is scalar per token rather than `simdjson`'s 64-byte SIMD stage-1 indexing.
2. **`std.json.Pull` scalar scanning + missing `has_escape` flag:** `Pull.read_str_raw` and `next_field_key` do not surface whether a string contained `\`, requiring a second `std.bytes.find_byte(raw, '\\')` scan per string/key to skip unescaping cleanly.

## Reproduce

```sh
export BLOOD_SRC=/path/to/blood   # checked out at d55636d4ce536d48b0efaa3c3886f1fe924b7641
cd benches/json
./run.sh
```