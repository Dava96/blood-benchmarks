# markdown — `pkg/md` vs `md4c`, `pulldown-cmark`, and `comrak`

Thin pinned wrapper around pure-Blood `pkg/md` (from `anomalyco/blood` commit `d55636d4ce536d48b0efaa3c3886f1fe924b7641`; 10,589 non-test lines + `pkg/ansi` 1,582 lines; **0 `unsafe`**, **0 FFI**, **120/120** unit tests passing under `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`), benchmarked end-to-end against C `md4c` `v0.6.0`, Rust `pulldown-cmark` `0.13.6` (both default `html` and `html,simd`), and Rust `comrak` `1.4.0`.

## Suite layout

| Path | Role |
|---|---|
| `blood/package.blood`, `blood/main.blood` | Minimal `md_bench` driver (reads file once via `Fs.read_into`, validates UTF-8 via `std.bytes.is_valid_utf8`, renders via `md.Renderer` into pre-sized `md.Out`, writes raw bytes via `Stdio.write_out`). Does not vendor `std/` or `pkg/`. |
| `c/main.c` | Minimal C driver for `md4c` `v0.6.0` (`open`/`fstat`/`read`, pre-sized `malloc` buffer, `md_html`, `write_all`). |
| `rust-pulldown/` | Rust harness for `pulldown-cmark = 0.13.6` (`default-features = false, features = ["html"]`) + pinned `Cargo.lock`. |
| `rust-pulldown-simd/` | Rust harness for `pulldown-cmark = 0.13.6` (`default-features = false, features = ["html", "simd"]`) + pinned `Cargo.lock`. |
| `rust-comrak/` | Rust harness for `comrak = 1.4.0` (`default-features = false`, `Arena` + `format_html` into pre-sized `String`) + pinned `Cargo.lock`. |
| `data/verify.py` | Parity & conformance checker (652 CommonMark 0.31.2 spec examples, full-corpus SHA-256, normalized HTML SHA-256, and `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`). |
| `run.sh` | Fetches pinned immutable-tag corpora, builds all 10 binaries on `x86-64-v3`, checks `%zmm` and parity, and runs `bbench`. |
| `bench.toml` | Pinned commits, corpus URLs/SHA-256s, build commands, binary hashes, and workload definitions. |

## Dialect & feature parity matrix

| Engine | CommonMark 0.31.2 | GFM | UTF-8 check | Tagfilter | Notes |
|---|---|---|---|---|---|
| Blood `pkg/md` | `flavor: .CommonMark, unsafe_html: true, heading_ids: false` | `flavor: .Gfm, unsafe_html: true, heading_ids: false` (tables, strike, tasklists, autolinks, tagfilter) | Yes (`<1%` insns) | Yes (GFM 9 tags) | 0 `unsafe`, default overflow checks (`@overflow(wrap)` on SIMD scanners) |
| C `md4c` `v0.6.0` | `MD_DIALECT_COMMONMARK` + `XHTML \| SKIP_UTF8_BOM` | `PERMISSIVEAUTOLINKS \| TABLES \| STRIKETHROUGH \| TASKLISTS` + `XHTML \| SKIP_UTF8_BOM` | **No** (raw bytes) | **No** | Excludes `MD_FLAG_ADMONITIONS` & `MD_FLAG_FOOTNOTES` added to `MD_DIALECT_GITHUB` in v0.6.0 |
| Rust `pulldown-cmark` `0.13.6` | `Options::empty()` | `ENABLE_TABLES \| ENABLE_STRIKETHROUGH \| ENABLE_TASKLISTS` | Yes (`read_to_string`) | **No** | Excludes `ENABLE_GFM` (blockquote alerts) & `ENABLE_FOOTNOTES`; lacks extended autolink literals |
| Rust `comrak` `1.4.0` | `Options::default()`, `render.r#unsafe = true` | `table`, `strikethrough`, `tasklist`, `autolink`, `render.r#unsafe = true` | Yes (`read_to_string`) | **No** | AST-based (`typed-arena`); tagfilter removed upstream in 0.56.0; footnotes & alerts off |

## Corpora (all immutable tag-pinned, valid UTF-8, 0 CR, 0 NUL)

Never committed to the repo; fetched into gitignored `data/generated/` by `run.sh` and SHA-256 verified.

| File | Bytes | MiB | Lines | SHA-256 (prefix) | Composition |
|---|---:|---:|---:|---|---|
| `cm_spec_20x.md` | 4,100,519 | 3.911 | 195,139 | `7f1b024db2d77202` | `commonmark/commonmark-spec@0.31.2/spec.txt` × 20 (LF-joined) |
| `gfm_spec_16x.md` | 3,466,895 | 3.306 | 163,407 | `c1361ce948a546ef` | `github/cmark-gfm@0.29.0.gfm.14/test/spec.txt` × 16 (LF-joined) |
| `real_docs.md` | 3,513,590 | 3.351 | 73,255 | `20e1813ecf646923` | 15 distinct real public Markdown files (zero repetition; see `bench.toml`) |

Note on GFM construct density: `cm_spec_20x.md` and `gfm_spec_16x.md` embed spec examples inside fenced code blocks (0 rendered `<table>`/`<del>`/checkboxes, though GFM mode activates GFM inline/autolink scanning across every line). `real_docs.md` renders 14 `<table>` (3 GFM pipe tables + 11 raw HTML), 1 `<del>`, 0 tasklists, 20,424 `<a href=>` (+14 GFM autolinks vs 20,410 in CommonMark), 1,885 `<pre>`, 25,445 `<code>`, 16,708 `<li>`, and 3,498 link reference definitions.

## Output parity & CommonMark 0.31.2 conformance

- **Official CommonMark 0.31.2 `spec.json` (652 examples):**
  - Blood `pkg/md`: **652/652 byte-exact** (652/652 normalized)
  - Rust `comrak` `1.4.0`: **652/652 byte-exact** (652/652 normalized)
  - Rust `pulldown-cmark` `0.13.6`: **630/652 byte-exact** (22 diffs: literal `"` vs `&quot;` in text), **652/652 normalized**
  - C `md4c` `v0.6.0`: **598/652 byte-exact** (54 diffs: `&#x27;` vs `'`, omitted newline in `<li><p>` / before nested lists), **652/652 normalized**
- **Blood vs `comrak` on full corpora:** **100% byte-for-byte identical** across all 4 workloads (`bbench --verify` BLAKE3 `PASS` on all 4 pairwise runs!).
- **Blood `--release` vs `--release --lto=thin` & `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`:** 100% byte-identical across all 7 checks (including `plain` and `ansi`).
- **Expected diffs vs `pulldown-cmark` and `md4c`:**

| Workload | Blood bytes | `comrak` | `pulldown-cmark` | `md4c` |
|---|---:|---|---|---|
| `cm_spec_20x` (`commonmark`) | 4,568,920 | **BYTE-EXACT** | 4,487,820 B (−81,100 B, **NORM-EXACT**: `"` vs `&quot;`) | 4,578,560 B (+9,640 B, **NORM-EXACT**: `&#x27;` & `<li><p>` newlines) |
| `real_docs` (`commonmark`) | 4,230,056 | **BYTE-EXACT** | 4,216,621 B (−13,435 B, **NORM-EXACT**) | 4,255,814 B (+25,758 B, 9 norm hunks / +74 B: 6× `%27` for `'` in `href`, 3× tab→4-space expansion in fenced code) |
| `gfm_spec_16x` (`gfm`) | 3,881,648 | **BYTE-EXACT** | 3,810,848 B (−70,800 B, **NORM-EXACT**) | 3,889,920 B (+8,272 B, **NORM-EXACT**) |
| `real_docs` (`gfm`) | 4,230,711 | **BYTE-EXACT** | 4,216,440 B (−14,271 B, 12 norm hunks / −734 B: all 14 missing GFM autolink literals) | 4,256,417 B (+25,706 B, 10 norm hunks / +22 B: same 9 + 1 unlinked `https://docs.rs/regex/*/regex/#syntax`) |

## Build & verify

```sh
export BLOOD_REPO=/path/to/blood   # pinned to d55636d4ce536d48b0efaa3c3886f1fe924b7641
export BLOOD_BIN=blood-0.0.13
./run.sh
```

### Binary sizes & ISA (`objdump -d`)

`blood-0.0.13` itself contains **0 `%zmm`**. All Blood, `md4c`, and `pulldown-cmark` binaries contain **0 `%zmm`**. `comrak` `1.4.0` contains **923 `%zmm`** — every single one inside runtime-dispatched `memchr_n::vector::*::__FearlessDispatch::call::entry::<fearless_simd::generated::avx512::Avx512, ...>` from transitive deps `memchr-n 0.1.10` / `fearless_simd 1.3.0` (0 outside), which execute on this AVX-512-capable EPYC 9554P host despite `RUSTFLAGS="-C target-cpu=x86-64-v3"`. Shared system libs: `libc.so.6` (654 `%zmm` glibc IFUNCs), `ld-linux-x86-64.so.2` (20 `%zmm`), `libgcc_s.so.1` (0 `%zmm`).

| Variant | `strip --strip-all` | `.text` | `%zmm` | `DT_NEEDED` |
|---|---:|---:|---:|---|
| `blood-rel` | 455.9 KiB (466,824 B) | 315.7 KiB | 0 | libc.so.6 |
| `blood-thin` | 464.2 KiB (475,376 B) | 329.1 KiB | 0 | libc.so.6 |
| `md4c-rel` | 214.5 KiB (219,624 B) | 78.8 KiB | 0 | libc.so.6 |
| `md4c-thin` | 209.5 KiB (214,520 B) | 79.4 KiB | 0 | libc.so.6 |
| `pulldown-rel` | 763.0 KiB (781,312 B) | 415.9 KiB | 0 | libgcc_s.so.1, libc.so.6, ld-linux-x86-64.so.2 |
| `pulldown-thin` | 750.5 KiB (768,464 B) | 427.1 KiB | 0 | libgcc_s.so.1, libc.so.6 |
| `pulldown-simd-rel` | 774.9 KiB (793,520 B) | 425.7 KiB | 0 | libgcc_s.so.1, libc.so.6, ld-linux-x86-64.so.2 |
| `pulldown-simd-thin` | 752.6 KiB (770,616 B) | 428.9 KiB | 0 | libgcc_s.so.1, libc.so.6 |
| `comrak-rel` | 1135.0 KiB (1,162,280 B) | 665.9 KiB | 923 | libgcc_s.so.1, libc.so.6, ld-linux-x86-64.so.2 |
| `comrak-thin` | 1085.8 KiB (1,111,840 B) | 649.7 KiB | 923 | libgcc_s.so.1, libc.so.6 |

## Benchmark results (`results/v0.0.13/markdown.json`)

Measured on an AMD EPYC 9554P 64-Core Processor (8 vCPU Linux VM, kernel normalized to `6.12-linux-vm`, `perf_event_paranoid=1`, `LC_ALL=C`, `taskset -c 2`). Throughput is binary `MiB/s` (`input_bytes / 1,048,576 / median_s`; `median(rate)` is also stored in `markdown.json`).

**VM noise & load-guard notice:** Shared KVM VM runs at 22–55 ms exhibit substantial wall-clock jitter (`CV > 10%` on most rows). The A/A control (`blood-thin-a` vs `blood-thin-b` on `real_docs_cm`) measured **31.32 vs 32.20 ms** (CV 31.4% / 29.5%, paired CI `[0.79..1.13]`, Inconclusive) while `instructions:u` was identical (`116,987,679` vs `116,987,679`). Consequently, tables **lead with deterministic `instructions:u` and `cycles:u`** alongside wall-clock medians, paired 95% CIs, and exact `bbench` verdicts. 11/16 runs passed `--max-load 0.5` (load `0.271–0.479`); 5/16 trailing runs hit `--max-load 2.0` (`0.502–0.559`).

### A/A null-band control (`real_docs.md`, CommonMark)

*(load_1m = 0.271, gate `--max-load 0.5`, `--order ABBA`, 10 runs / 3 warmup, `verify=true`)*

| Variant | `instructions:u` (vs thin) | `cycles:u` | Median ± MAD | MiB/s | CV | usr / sys (ms) | Peak RSS | Minor faults | Relative vs baseline |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `blood-thin-a` | 116.99M (1.00×) | 64.16M | 31.32 ± 3.65 ms | 107.0 | 31.4% | 18.0 / 15.5 | 21.81 MiB | 5170 | 1.00× (baseline) |
| `blood-thin-b` | 116.99M (1.00×) | 63.08M | 32.20 ± 7.33 ms | 104.1 | 29.5% | 17.1 / 15.7 | 21.84 MiB | 5170 | 1.07× [0.79..1.13] · Inconclusive (Bimodal) |

### 2-arm pairwise ABBA (zero middle-slot order bias; baseline = `blood-thin`)

| Run | Rival | Blood `insns` | Rival `insns` (ratio) | Blood wall (MiB/s) | Rival wall (MiB/s) | Paired ratio (rival vs blood) | Welch p | Gate |
|---|---|---:|---:|---:|---:|---|---:|---|
| `pair_cm_spec_blood_vs_comrak` | `comrak-thin` | 112.55M | 417.39M (3.71×) | 25.03 ms (156.2) | 101.77 ms (38.4) | 0.25× [0.22..0.27] · Slower | < 0.0001 | 0.5 (0.36) |
| `pair_real_cm_blood_vs_comrak` | `comrak-thin` | 116.99M | 413.02M (3.53×) | 33.41 ms (100.3) | 144.35 ms (23.2) | 0.24× [0.22..0.25] · Slower | < 0.0001 | 0.5 (0.41) |
| `pair_gfm_spec_blood_vs_comrak` | `comrak-thin` | 98.98M | 365.36M (3.69×) | 23.47 ms (140.8) | 82.88 ms (39.9) | 0.28× [0.27..0.30] · Slower | < 0.0001 | 0.5 (0.46) |
| `pair_real_gfm_blood_vs_comrak` | `comrak-thin` | 130.41M | 435.08M (3.34×) | 35.74 ms (93.8) | 139.05 ms (24.1) | 0.24× [0.23..0.27] · Slower | < 0.0001 | 0.5 (0.41) |
| `pair_cm_spec_blood_vs_pulldown` | `pulldown-simd-thin` | 112.55M | 169.67M (1.51×) | 31.98 ms (122.3) | 40.99 ms (95.4) | 0.78× [0.67..0.91] · Inconclusive (Bimodal) | 0.0054 | 2 (0.50) |
| `pair_real_cm_blood_vs_pulldown` | `pulldown-simd-thin` | 116.99M | 228.92M (1.96×) | 33.75 ms (99.3) | 51.79 ms (64.7) | 0.65× [0.62..0.70] · Slower | < 0.0001 | 0.5 (0.46) |
| `pair_real_gfm_blood_vs_pulldown` | `pulldown-simd-thin` | 130.41M | 229.93M (1.76×) | 38.41 ms (87.2) | 55.96 ms (59.9) | 0.67× [0.61..0.70] · Slower | < 0.0001 | 2 (0.50) |
| `pair_cm_spec_blood_vs_md4c` | `md4c-thin` | 112.55M | 224.03M (1.99×) | 28.17 ms (138.8) | 33.27 ms (117.5) | 0.83× [0.74..0.95] · Inconclusive (Noisy) | 0.1558 | 2 (0.50) |
| `pair_real_cm_blood_vs_md4c` | `md4c-thin` | 116.99M | 265.53M (2.27×) | 34.76 ms (96.4) | 40.61 ms (82.5) | 0.84× [0.80..0.97] · Inconclusive (Bimodal) | 0.1094 | 0.5 (0.46) |
| `pair_real_gfm_blood_vs_md4c` | `md4c-thin` | 130.41M | 286.31M (2.20×) | 33.37 ms (100.4) | 39.00 ms (85.9) | 0.85× [0.77..0.94] · Inconclusive (Bimodal) | 0.2981 | 2 (0.50) |

*(All 4 `comrak-thin` pairs ran with `bbench --verify` enabled and passed BLAKE3 stdout parity.)*

### Primary 10-arm ABBA: `cm_spec_20x` (CommonMark 0.31.2, 3.911 MiB)

*(load_1m = 0.271, gate `--max-load 0.5`, `--order ABBA`, 10 runs / 3 warmup, `verify=false`)*

| Variant | `instructions:u` (vs thin) | `cycles:u` | Median ± MAD | MiB/s | CV | usr / sys (ms) | Peak RSS | Minor faults | Relative vs baseline |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `blood-rel` | 115.36M (1.02×) | 55.53M | 26.50 ± 2.73 ms | 147.6 | 12.6% | 18.9 / 7.6 | 17.21 MiB | 3987 | 1.00× (baseline) |
| `blood-thin` | 112.55M (1.00×) | 54.32M | 25.55 ± 1.09 ms | 153.0 | 13.9% | 15.7 / 10.0 | 17.18 MiB | 3984 | 1.01× [0.94..1.06] · Inconclusive (Noisy) |
| `md4c-rel` | 224.60M (2.00×) | 95.31M | 35.83 ± 5.06 ms | 109.1 | 127.0% | 25.3 / 11.9 | 11.71 MiB | 2652 | 0.80× [0.66..0.82] · Slower |
| `md4c-thin` | 224.03M (1.99×) | 87.43M | 32.50 ± 2.49 ms | 120.3 | 31.9% | 23.0 / 9.9 | 11.68 MiB | 2653 | 0.81× [0.74..0.87] · Slower |
| `pulldown-rel` | 202.30M (1.80×) | 95.64M | 44.24 ± 5.51 ms | 88.4 | 17.0% | 29.6 / 11.3 | 20.36 MiB | 4696 | 0.64× [0.57..0.73] · Slower |
| `pulldown-thin` | 192.29M (1.71×) | 95.52M | 41.52 ± 7.13 ms | 94.2 | 19.9% | 24.7 / 17.7 | 20.30 MiB | 4696 | 0.70× [0.61..0.78] · Slower |
| `pulldown-simd-rel` | 187.36M (1.66×) | 92.34M | 40.31 ± 3.79 ms | 97.0 | 28.8% | 27.3 / 12.4 | 20.35 MiB | 4696 | 0.69× [0.58..0.74] · Slower |
| `pulldown-simd-thin` | 169.67M (1.51×) | 79.81M | 39.35 ± 5.63 ms | 99.4 | 15.3% | 25.9 / 14.9 | 20.33 MiB | 4695 | 0.77× [0.61..0.81] · Inconclusive (Bimodal) |
| `comrak-rel` | 429.84M (3.82×) | 353.62M | 130.59 ± 8.51 ms | 29.9 | 15.2% | 97.6 / 31.9 | 40.15 MiB | 9903 | 0.20× [0.19..0.24] · Inconclusive (Bimodal) |
| `comrak-thin` | 417.39M (3.71×) | 326.26M | 133.82 ± 7.35 ms | 29.2 | 15.1% | 99.2 / 30.3 | 40.09 MiB | 9899 | 0.19× [0.17..0.23] · Slower |

### Primary 10-arm ABBA: `real_docs_cm` (CommonMark 0.31.2, 3.351 MiB)

*(load_1m = 0.383, gate `--max-load 0.5`, `--order ABBA`, 10 runs / 3 warmup, `verify=false`)*

| Variant | `instructions:u` (vs thin) | `cycles:u` | Median ± MAD | MiB/s | CV | usr / sys (ms) | Peak RSS | Minor faults | Relative vs baseline |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `blood-rel` | 120.48M (1.03×) | 67.74M | 31.92 ± 2.26 ms | 105.0 | 10.9% | 15.7 / 14.0 | 21.80 MiB | 5172 | 1.00× (baseline) |
| `blood-thin` | 116.99M (1.00×) | 67.25M | 32.86 ± 1.47 ms | 102.0 | 9.7% | 17.1 / 12.4 | 21.83 MiB | 5170 | 1.00× [0.94..1.04] · Inconclusive (OverlappingCi) |
| `md4c-rel` | 266.32M (2.28×) | 112.20M | 39.37 ± 4.63 ms | 85.1 | 13.2% | 31.2 / 7.9 | 10.31 MiB | 2308 | 0.80× [0.75..0.82] · Slower |
| `md4c-thin` | 265.53M (2.27×) | 110.03M | 39.81 ± 7.26 ms | 84.2 | 18.3% | 29.5 / 7.7 | 10.31 MiB | 2309 | 0.77× [0.71..0.86] · Slower |
| `pulldown-rel` | 258.79M (2.21×) | 121.04M | 51.60 ± 5.36 ms | 64.9 | 11.0% | 34.6 / 14.1 | 26.73 MiB | 6543 | 0.59× [0.58..0.61] · Slower |
| `pulldown-thin` | 242.01M (2.07×) | 117.37M | 50.60 ± 3.93 ms | 66.2 | 11.9% | 31.9 / 16.5 | 26.70 MiB | 6543 | 0.63× [0.57..0.68] · Slower |
| `pulldown-simd-rel` | 251.29M (2.15×) | 128.58M | 54.82 ± 4.45 ms | 61.1 | 14.3% | 33.3 / 23.5 | 26.68 MiB | 6543 | 0.54× [0.50..0.60] · Slower |
| `pulldown-simd-thin` | 228.92M (1.96×) | 119.26M | 51.34 ± 4.44 ms | 65.3 | 18.6% | 34.3 / 18.2 | 26.71 MiB | 6542 | 0.56× [0.53..0.65] · Inconclusive (Bimodal) |
| `comrak-rel` | 428.83M (3.67×) | 331.57M | 130.61 ± 9.33 ms | 25.7 | 12.2% | 98.9 / 28.6 | 50.85 MiB | 12712 | 0.23× [0.21..0.26] · Slower |
| `comrak-thin` | 413.02M (3.53×) | 308.01M | 122.42 ± 13.72 ms | 27.4 | 14.9% | 94.8 / 30.8 | 50.81 MiB | 12708 | 0.25× [0.21..0.30] · Slower |

### Primary 10-arm ABBA: `gfm_spec_16x` (GFM, 3.306 MiB)

*(load_1m = 0.433, gate `--max-load 0.5`, `--order ABBA`, 10 runs / 3 warmup, `verify=false`)*

| Variant | `instructions:u` (vs thin) | `cycles:u` | Median ± MAD | MiB/s | CV | usr / sys (ms) | Peak RSS | Minor faults | Relative vs baseline |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `blood-rel` | 101.56M (1.03×) | 56.26M | 25.74 ± 3.07 ms | 128.4 | 23.0% | 14.7 / 10.0 | 15.45 MiB | 3550 | 1.00× (baseline) |
| `blood-thin` | 98.98M (1.00×) | 48.73M | 22.49 ± 2.24 ms | 147.0 | 14.0% | 13.7 / 10.3 | 15.42 MiB | 3546 | 1.11× [1.03..1.29] · Inconclusive (Noisy) |
| `md4c-rel` | 195.44M (1.97×) | 77.66M | 28.48 ± 2.30 ms | 116.1 | 14.9% | 21.5 / 8.0 | 10.21 MiB | 2260 | 0.84× [0.79..0.97] · Inconclusive (Bimodal) |
| `md4c-thin` | 194.89M (1.97×) | 88.80M | 32.50 ± 3.46 ms | 101.8 | 17.9% | 20.6 / 7.9 | 10.20 MiB | 2260 | 0.84× [0.75..0.91] · Slower |
| `pulldown-rel` | 173.09M (1.75×) | 86.99M | 36.59 ± 3.28 ms | 90.4 | 14.4% | 25.4 / 11.9 | 17.71 MiB | 4051 | 0.77× [0.65..0.84] · Slower |
| `pulldown-thin` | 164.40M (1.66×) | 67.91M | 30.03 ± 2.32 ms | 110.1 | 11.9% | 22.1 / 8.0 | 17.74 MiB | 4052 | 0.82× [0.77..0.95] · Inconclusive (Noisy) |
| `pulldown-simd-rel` | 160.65M (1.62×) | 83.29M | 35.71 ± 2.76 ms | 92.6 | 13.0% | 23.7 / 8.0 | 17.78 MiB | 4051 | 0.77× [0.68..0.90] · Slower |
| `pulldown-simd-thin` | 145.48M (1.47×) | 70.10M | 30.31 ± 2.48 ms | 109.1 | 12.1% | 17.5 / 12.4 | 17.71 MiB | 4048 | 0.89× [0.76..1.05] · Inconclusive (Bimodal) |
| `comrak-rel` | 381.69M (3.86×) | 252.45M | 89.91 ± 7.76 ms | 36.8 | 16.1% | 68.7 / 20.3 | 34.86 MiB | 8515 | 0.27× [0.25..0.33] · Inconclusive (Bimodal) |
| `comrak-thin` | 365.36M (3.69×) | 235.19M | 86.91 ± 6.64 ms | 38.0 | 15.2% | 65.3 / 21.7 | 34.75 MiB | 8510 | 0.27× [0.25..0.33] · Inconclusive (Bimodal) |

### Primary 10-arm ABBA: `real_docs_gfm` (GFM, 3.351 MiB)

*(load_1m = 0.478, gate `--max-load 0.5`, `--order ABBA`, 10 runs / 3 warmup, `verify=false`)*

| Variant | `instructions:u` (vs thin) | `cycles:u` | Median ± MAD | MiB/s | CV | usr / sys (ms) | Peak RSS | Minor faults | Relative vs baseline |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `blood-rel` | 135.05M (1.04×) | 63.49M | 30.61 ± 2.35 ms | 109.5 | 13.4% | 17.1 / 16.4 | 21.84 MiB | 5171 | 1.00× (baseline) |
| `blood-thin` | 130.41M (1.00×) | 60.83M | 30.31 ± 3.19 ms | 110.6 | 15.6% | 21.1 / 14.0 | 21.82 MiB | 5170 | 1.01× [0.99..1.07] · Inconclusive (OverlappingCi) |
| `md4c-rel` | 287.38M (2.20×) | 110.47M | 37.52 ± 5.65 ms | 89.3 | 21.0% | 32.8 / 4.0 | 10.35 MiB | 2310 | 0.86× [0.80..0.89] · Slower |
| `md4c-thin` | 286.31M (2.20×) | 104.11M | 35.26 ± 4.22 ms | 95.0 | 48.5% | 30.5 / 9.8 | 10.28 MiB | 2309 | 0.82× [0.75..0.90] · Inconclusive (Bimodal) |
| `pulldown-rel` | 259.82M (1.99×) | 110.34M | 50.83 ± 7.67 ms | 65.9 | 26.6% | 37.2 / 16.4 | 26.70 MiB | 6545 | 0.63× [0.49..0.69] · Inconclusive (Bimodal) |
| `pulldown-thin` | 242.89M (1.86×) | 117.01M | 60.49 ± 11.93 ms | 55.4 | 28.3% | 40.9 / 18.2 | 26.74 MiB | 6545 | 0.53× [0.43..0.67] · Inconclusive (Bimodal) |
| `pulldown-simd-rel` | 252.43M (1.94×) | 118.63M | 53.00 ± 6.96 ms | 63.2 | 18.4% | 35.2 / 18.3 | 26.74 MiB | 6544 | 0.62× [0.54..0.68] · Slower |
| `pulldown-simd-thin` | 229.93M (1.76×) | 109.60M | 52.82 ± 7.31 ms | 63.4 | 22.4% | 36.9 / 17.3 | 26.69 MiB | 6541 | 0.62× [0.52..0.69] · Slower |
| `comrak-rel` | 456.12M (3.50×) | 430.38M | 172.53 ± 15.25 ms | 19.4 | 20.1% | 129.7 / 42.6 | 50.83 MiB | 12716 | 0.18× [0.17..0.22] · Slower |
| `comrak-thin` | 435.08M (3.34×) | 409.23M | 165.46 ± 18.72 ms | 20.3 | 16.7% | 117.5 / 37.0 | 50.77 MiB | 12712 | 0.22× [0.18..0.25] · Inconclusive (Bimodal) |

### Blood-only modes on `real_docs.md` (3.351 MiB)

*(load_1m = 0.559, gate `--max-load 2`, `--order ABBA`, 10 runs / 3 warmup, `verify=false`)*

| Variant | `instructions:u` (vs thin) | `cycles:u` | Median ± MAD | MiB/s | CV | usr / sys (ms) | Peak RSS | Minor faults | Relative vs baseline |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `blood-rel-cm` | 120.48M (1.03×) | 68.36M | 34.92 ± 1.34 ms | 96.0 | 20.0% | 18.8 / 15.1 | 21.78 MiB | 5172 | 1.00× (baseline) |
| `blood-thin-cm` | 116.99M (1.00×) | 69.96M | 33.08 ± 3.29 ms | 101.3 | 17.5% | 18.2 / 12.6 | 21.84 MiB | 5169 | 1.01× [0.94..1.04] · Inconclusive (OverlappingCi) |
| `blood-rel-gfm` | 135.05M (1.15×) | 78.66M | 36.45 ± 2.69 ms | 91.9 | 29.4% | 21.6 / 14.3 | 21.78 MiB | 5171 | 0.92× [0.78..0.98] · Inconclusive (Noisy) |
| `blood-thin-gfm` | 130.41M (1.11×) | 76.73M | 36.43 ± 2.76 ms | 92.0 | 27.9% | 21.2 / 15.8 | 21.80 MiB | 5169 | 0.90× [0.77..0.97] · Inconclusive (Noisy) |
| `blood-rel-plain` | 125.61M (1.07×) | 73.01M | 39.52 ± 5.12 ms | 84.8 | 35.9% | 21.0 / 19.3 | 21.92 MiB | 5203 | 0.84× [0.78..0.96] · Inconclusive (Noisy) |
| `blood-thin-plain` | 121.68M (1.04×) | 72.45M | 36.74 ± 1.88 ms | 91.2 | 14.6% | 21.4 / 16.8 | 21.93 MiB | 5201 | 0.92× [0.81..0.98] · Inconclusive (Noisy) |
| `blood-rel-ansi` | 240.76M (2.06×) | 111.74M | 47.11 ± 6.50 ms | 71.1 | 16.5% | 32.5 / 15.5 | 21.66 MiB | 5153 | 0.67× [0.59..0.88] · Inconclusive (Bimodal) |
| `blood-thin-ansi` | 227.08M (1.94×) | 100.82M | 43.48 ± 5.53 ms | 77.1 | 13.8% | 32.0 / 15.4 | 21.69 MiB | 5151 | 0.72× [0.65..0.86] · Slower |

## Honest losses & top bottleneck

- **Losses (secondary metrics vs C `md4c`):** Blood uses **1.5–2.1× higher peak RSS** than `md4c` (15.4–21.8 MiB vs 10.2–11.7 MiB) and produces a **2.2× larger stripped binary** (455.8–464.2 KiB vs 209.5–214.5 KiB), while beating both Rust rivals (`pulldown-cmark`: 17.7–26.7 MiB RSS, 750.4–774.9 KiB; `comrak`: 34.8–50.9 MiB RSS, 1.06–1.11 MiB).
- **#1 end-to-end bottleneck (kernel `sys` time / minor faults):** On `real_docs.md`, `blood-thin` spends **12.4–16.8 ms in `sys` time (~40–50% of 30–35 ms wall clock)** with **5,169 minor page faults** (23.21 MiB `brk` growth: 3.35 MiB input + 5.03 MiB eagerly zero-filled `md.Out.new` + 13.63 MiB progressive doubling from `Deferred` block/event/reference buffering triggered at byte 106, holding 3,498 ref defs). By comparison, `md4c-thin` takes 2,309 minor faults (10.31 MiB RSS, 7.7–8.0 ms `sys`). This extra fault cost compresses Blood's **2.27× user-space instruction lead** (116.99M vs 265.53M; 17.1 vs 29.5 ms user CPU) into a **1.17–1.30× wall-clock lead**.
- **Top user-space functions (`perf record -e instructions:u -F 4000`, separate `--symbols` build, 20× loop on `real_docs.md`):**
  - `commonmark`: `htm_inline_with_bare` (14.61%), `scan_line` (10.64%), `inl_parse_rest` (8.96%), `close_bracket` (6.96%), `htm_code_span` (5.62%), `inline_special_at` (4.98%), `escape_frontier` (4.89%).
  - `gfm` (+13.42M / +11.5% vs CM): `auto_probe` (5.21%) + `auto_domain` (2.70%) = **7.91%** (~10.3M insns, ~77% of the entire CM→GFM delta), plus `rh_escape_xhtml_slow` (2.24%).
  - `ansi` (+110.09M / +94.1% vs CM): `ans_wrap` (15.22%), `ans_inline_b` (6.95%), `ans_push_clean` (5.39%), `std.bytes.find_non_ascii` (5.38%), `std.rt.buf_alloc_zeroed_buf_aligned` (3.26%) + `buf_free_sized` (1.31%).
