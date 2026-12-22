# bpdf — PDF 1.4–1.7 Toolkit (Wave-0)

Self-contained, **zero-`unsafe`**, **zero-FFI** (`deps: []`, pure `std.sys.Host` + `std.compress.deflate`) Blood `0.0.12` PDF toolkit under `blood/`, benchmarked head-to-head against C++ `qpdf` (`11.9.0`) and `poppler-utils` `pdftotext` (`24.02.0`).

## Package layout

| File | Role |
|---|---|
| `blood/package.blood` | Standalone package manifest (`name: "bpdf"`, `deps: []`, no `ffi`) |
| `blood/obj.blood` | Typed `PdfError` enum, upfront safety limits (`MAX_FILE_SIZE` = 512 MiB, `MAX_XREF_SIZE`, `MAX_DEPTH`, `MAX_PAGES`, `MAX_STREAM_DECODE` = 128 MiB, `MAX_DOC_TEXT_DECODE` = 256 MiB, `MAX_DOC_TEXT_OUTPUT` = 256 MiB, `MAX_PREALLOC` = 16 MiB), `SpanSrc`/`ByteSpan`, and compact `Copy` `PdfObj` arena with checkpoint/restore |
| `blood/lexer.blood` | Zero-copy PDF tokenizer using 256-byte `CHAR_CLASS` and `HEX_VAL` lookup tables: integers, reals, literal strings (nested parens, octal and backslash escapes, CR normalization), hex strings (odd-digit padding), names with `#XX` escapes, arrays, dicts, keywords, comments, and fast `try_read_ref_tail` (`<gen> R`) lookahead |
| `blood/parse.blood` | Header `%PDF-M.m`, backward `startxref`/`%%EOF` scan, classic `xref` tables (fast 20-byte row path + fallback), cross-reference streams (`/Type /XRef` with `/W` and `/Index`), `/Prev` incremental update chains with cycle guard, hybrid `/XRefStm`, indirect objects, cached `/Type /ObjStm` compressed object streams, `FlateDecode` via `std.compress.deflate.inflate_zlib` (mapping `OutputTooLarge`/`BlockLimit` to `PdfError.LimitExceeded`), TIFF predictor 2, all 5 PNG predictors (None, Sub, Up, Average, Paeth), `ASCIIHexDecode`, and `check_doc` verification |
| `blood/pages.blood` | Fast `/Pages /Count` query (`quick_page_count`), recursive `/Pages` tree walk with visited-bitmap cycle guard, interior `/Pages` node tracking (`doc.tree_nodes`), inherited `/MediaBox`/`/CropBox`/`/Resources`/`/Rotate` tracking, optional strict `/Count` matching, and 1-based page range parser (`1,3-5,9-z`, `5-`) |
| `blood/text.blood` | Budgeted content-stream text extractor (`BT`/`ET`, `Tj`, `TJ` with `-180` kerning word-space heuristic, `'`, `"`, `Td`, `TD`, `T*`, `Tm`, literal/hex strings, inline image `BI ... ID ... EI` skipping, `\n` line breaks and `\x0c` page terminators matching `pdftotext -raw` for 7-bit ASCII). Enforces cumulative `MAX_DOC_TEXT_DECODE` (256 MiB) and `MAX_DOC_TEXT_OUTPUT` (256 MiB) with 1-entry decoded-stream caching, per-object decoded-length memoization, and `/Contents` array multiplicity budgeting to reject repeated Flate bombs with `PdfError.LimitExceeded` |
| `blood/write.blood` | Single-pass PDF 1.7 writer for `merge` and `split`: raw-span token rewriter copying verbatim object/stream bytes, dense indirect reference (`N G R`) renumbering, pre-marking unselected `/Type /Page`, interior `/Pages`, and `/Catalog` objects to emit `null` (plus single-pass rollback for orphan page/tree dicts), unpacking referenced `/Type /ObjStm` entries, rewriting page `/Parent` to `2 0 R`, materializing inherited page attributes, duplicating repeated page selections cleanly, and fixed 20-byte classic `xref` emission |
| `blood/main.blood` | CLI entrypoint: `info [--show-npages]`, `show-npages`, `check [-q]`, `merge -o <out> <in...>`, `split --pages <spec> -o <out> <in>`, `text [-o <out>] <in>`. Checks `MAX_FILE_SIZE` via `stat_fd` before allocating/reading (following symlinks, rejecting directories, enforcing bounded reads and `MAX_PREALLOC` output caps) |
| `blood/tests.blood` | 13 unit tests covering tokenization/escapes, page range parsing, minimal PDF round-trip, `split` reference rewriting and inheritance, multi-PDF `merge` round-trip, `split` cross-page Link `/Dest` pruning, shared Flate bomb cumulative decode budget and output caps, indirect `/Length` and duplicate-page splits, text operators, all 5 PNG predictors, and exact typed `PdfError` variants on malformed PDFs |
| `data/gen_pdfs.py` | Deterministic stdlib-only PDF corpus generator (no timestamps or external deps) |
| `data/verify.py` | Head-to-head parity verifier (`bpdf` vs `qpdf` and `pdftotext -raw`) plus 27 malformed/DoS negative controls; hard-fails on missing corpus files (exit 1) or missing `qpdf`/`pdftotext` binaries (exit 2) |

## Reproducible corpus

Generate `data/generated/` (gitignored) from `benches/pdf-toolkit/`:

```sh
python3 data/gen_pdfs.py data/generated
```

| File | Description | Bytes | SHA-256 (prefix) |
|---|---|---:|---|
| `book_200.pdf` | 200 pages, FlateDecode text + vector paths, fanout-16 `/Pages` tree, PDF 1.4 | 172,600 | `32ce33b469b1adfd` |
| `book_2000.pdf` | 2,000 pages (18 lines/page), FlateDecode text + vector paths, depth-3 `/Pages` tree, PDF 1.4 | 1,815,713 | `f00f4ae2bb9e47ad` |
| `book_2000.expected.txt` | Verbatim expected extracted text (2,000 pages, `\x0c`-terminated) | 2,728,544 | `eb2f7d74c811946e` |
| `merge_20/part_01..20.pdf` | 20 × 50-page PDFs (1,000 pages total; alternating inherited/explicit page dicts) | 840,809 | — |
| `book_200_inc.pdf` | `book_200.pdf` with a `/Prev` incremental update replacing `/Info` | 172,821 | `261416557e698ea2` |
| `book_200_objstm.pdf` | `book_200.pdf` repacked via `qpdf --deterministic-id --object-streams=generate` (PDF 1.5, `/Type /XRef` + `/Type /ObjStm`) | 150,750 | `9d27f2cb558f9641` |

## Build, check, test, and verify

Run on a Linux `x86-64` host from `benches/pdf-toolkit/`:

```sh
export LC_ALL=C BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3
mkdir -p out
(cd blood && \
  blood --db ../.blood-db-pdf load . && \
  blood --db ../.blood-db-pdf check . && \
  blood --db ../.blood-db-pdf lint . && \
  blood --db ../.blood-db-pdf lint --dead --entry bpdf.main . && \
  BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood --db ../.blood-db-pdf test . && \
  blood --db ../.blood-db-pdf build --release bpdf.main -o ../out/bpdf-rel && \
  blood --db ../.blood-db-pdf build --release --lto=thin bpdf.main -o ../out/bpdf-thin && \
  BLOOD_CPU=x86-64 blood --db ../.blood-db-pdf-v1 load . && \
  BLOOD_CPU=x86-64 blood --db ../.blood-db-pdf-v1 build --release --lto=thin bpdf.main -o ../out/bpdf-thin-v1)

python3 data/verify.py out/bpdf-rel data/generated
BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 python3 data/verify.py out/bpdf-thin data/generated
python3 data/verify.py out/bpdf-thin-v1 data/generated
```

### Verification results (`blood 0.0.12`, `#c289a641`)

- `blood load .` / `blood check .`: **pass**
- `blood lint .`: **0 findings**; `blood lint --dead --entry bpdf.main .`: **0 dead definitions** (0 findings)
- `blood test .` (`BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`): **13/13 passed**
- `data/verify.py` (all three binaries: `--release`, `--release --lto=thin` under scrub/nocache, and baseline `x86-64` `--release --lto=thin`):
  - **4/4** `info` / `show-npages` exact matches vs `qpdf --show-npages` (including `book_200_inc.pdf` `updates: 2` and `book_200_objstm.pdf` `xref: stream`)
  - **4/4** `text` full SHA-256 matches vs expected generated text and `pdftotext -raw`
  - **6/6** `split` and `merge` outputs pass `qpdf --check` (exit 0), `bpdf check` (exit 0), exact page count, and exact text SHA-256 (`split 1-500`, duplicate `split 1,1`, `split 195-z`, `split` from `book_200_objstm.pdf`, `merge` of 20 parts, plus `split_cross_page_link_prune` confirming cross-page Link `/Dest` to an unselected page does not drag in the unselected page)
  - **27/27** negative controls cleanly rejected with exit 1 and `bpdf: error:` (24 malformed PDFs + oversized sparse file `> 512 MiB` rejected before read + oversized symlink in `merge` + 300× shared 1 MiB Flate bomb in `/Contents` rejected by cumulative decode budget)
  - Hard-failure guard verified: missing corpus file exits 1; missing `pdftotext` exits 2; missing `qpdf` exits 2.
- Output sizes: `bpdf merge` = **851,480 B** vs `qpdf` **867,754 B**; `bpdf split` = **470,343 B** vs `qpdf` **476,404 B**. `--release` and `--lto=thin` outputs are byte-identical.

## Benchmark results (`results/v0.0.12/pdf-toolkit.json`)

Measured with `taskset -c 2 bbench --hw --lock --order abba --runs 10 --warmup 2` on an AMD EPYC 9554P 64-Core Processor (8 vCPU Linux VM, kernel string normalized to `7.0.0-linux-vm`, `perf_event_paranoid=1`, `LC_ALL=C`).

**Load guard & noise notice:** All 8 workloads ran immediately after building the three binaries and running `data/verify.py`, hitting residual 1-minute EWMA `load_1m = 0.70–0.81` and running under the **`--max-load 2.0` fallback** (instead of `0.50`). Because virtualized wall-clock times exhibit `NOISY` warnings (`CV > 10%` or `Q3 + 3×IQR` outliers) on most runs, the table below **leads with deterministic user-space PMU `instructions:u` ratios** alongside `median ± MAD` wall times, and lists every `bbench` `NOISY` warning inline.

### Primary workloads (ThinLTO `x86-64-v3` vs rival)

| Workload | Insn ratio (rival/thin) | Wall ratio (thin) | `bpdf` (`--release`) | `bpdf` (`--lto=thin`) | Rival | Load / flag | `bbench` noise warnings | Parity |
|---|---:|---:|---:|---:|---:|---|---|---|
| `show_npages` (2,000p) | **24.58×** | **7.63×** | 2.731 ± 0.062 ms (1.34M) | 2.953 ± 0.188 ms (1.34M) | 22.541 ± 0.449 ms (32.96M) | 0.70 (`--max-load 2.0`) | NOISY release (28.8% CV, 3×IQR); NOISY thinlto (16.1% CV); NOISY qpdf (11.7% CV) | BLAKE3 exact |
| `info` vs `qpdf --show-npages` | **24.41×** | **8.00×** | 2.018 ± 0.098 ms (1.35M) | 2.148 ± 0.202 ms (1.35M) | 17.182 ± 0.532 ms (32.96M) | 0.70 (`--max-load 2.0`) | NOISY release (13.1% CV, 3×IQR); NOISY thinlto (15.8% CV) | `verify.py` (page count) |
| `check` (2,000p + FlateDecode) | **13.41×** | **10.87×** | 19.741 ± 1.861 ms (141.81M) | 19.814 ± 1.842 ms (134.39M) | 215.366 ± 26.469 ms (1,802.72M) | 0.70 (`--max-load 2.0`) | NOISY release (13.8% CV); NOISY thinlto (12.5% CV); NOISY thinlto-x86-64 (14.9% CV); NOISY qpdf (16.0% CV) | `verify.py` (scope differs; see §5) |
| `merge` (20 × 50p = 1,000p) | **57.75×** | **32.14×** | 4.160 ± 0.052 ms (17.75M) | 4.232 ± 0.131 ms (16.84M) | 135.994 ± 7.904 ms (972.46M) | 0.73 (`--max-load 2.0`) | NOISY release (10.0% CV, 3×IQR) | `verify.py` (`qpdf --check` + SHA-256) |
| `split` (1–500 of 2,000p) | **46.09×** | **25.81×** | 4.605 ± 0.394 ms (16.01M) | 4.552 ± 0.348 ms (15.19M) | 117.498 ± 6.607 ms (699.89M) | 0.73 (`--max-load 2.0`) | none (all CV ≤ 10%) | `verify.py` (`qpdf --check` + SHA-256) |
| `text_raw` vs `pdftotext -raw` | **22.29×** | **14.70×** | 36.764 ± 1.796 ms (233.16M) | 34.112 ± 2.332 ms (218.89M) | 501.437 ± 43.562 ms (4,880.19M) | 0.75 (`--max-load 2.0`) | NOISY thinlto (10.6% CV); NOISY thinlto-x86-64 (15.4% CV); NOISY pdftotext-raw (18.1% CV) | BLAKE3 exact (7-bit ASCII) |

`show_npages` and `text_raw` are verified byte-for-byte inside `bbench` via stdout BLAKE3 (`5e8cc7911384a685...` and `d75cb467b969b4f4...`). Sub-5 ms workloads (`show_npages`, `info`, `merge`, `split`) include non-trivial process spawn/wait4 overhead.

### Baseline `BLOOD_CPU=x86-64` ISA control (isolating `x86-64-v3` vs baseline rivals)

Measured in the same interleaved ABBA `bbench` runs as `check` and `text_raw` above, matching the baseline `x86-64` ISA of the Ubuntu 24.04 `qpdf` and `pdftotext` packages (`0 %zmm`):

| Workload | `bpdf` ThinLTO (`x86-64`) | `bpdf` ThinLTO (`x86-64-v3`) | `v3` vs `x86-64` insn delta | Insn ratio (rival / `x86-64`) | Wall ratio (rival / `x86-64`) |
|---|---:|---:|---:|---:|---:|
| `check` | 19.661 ± 1.721 ms (144.05M) | 19.814 ± 1.842 ms (134.39M) | -6.71% | **12.51×** | **10.95×** |
| `text_raw` | 33.301 ± 3.649 ms (228.61M) | 34.112 ± 2.332 ms (218.89M) | -4.25% | **21.35×** | **15.06×** |

### Non-equivalent reference workloads (informational, parity `NONE`)

These rows are **not** output-equivalent apples-to-apples comparisons and are excluded from the primary parity table:

| Workload | Insn ratio | Wall ratio | `bpdf` (`--lto=thin`) | Rival | Load / flag | `bbench` noise warnings | Parity |
|---|---:|---:|---:|---:|---|---|---|
| `text_default` vs `pdftotext` | **23.94×** | **16.91×** | 37.667 ± 4.211 ms (218.89M) | 636.971 ± 29.476 ms (5,240.28M) | 0.77 (`--max-load 2.0`) | NOISY thinlto (34.4% CV) | **NONE** — not output-equivalent; scope differs (`pdftotext` layout pass) |
| `startup_version` (`--version`) | **48.66×** | **4.60×** | 1.188 ± 0.048 ms (0.15M) | 5.459 ± 0.117 ms (7.07M) | 0.81 (`--max-load 2.0`) | NOISY version (38.5% CV, 3×IQR) | **NONE** — startup/dynamic-link overhead control |

### Binary sizes & ISA (`0 %zmm` everywhere)

`bpdf` stripped sizes are taken verbatim from `bbench`'s `runs[].results[].binary.stripped_bytes` (with raw ELF `file_bytes` and GNU `strip` file sizes shown for reference; GNU `strip` is 64 bytes larger due to ELF section-header accounting).

| Binary / library | `bbench` stripped bytes | Raw / GNU `strip` bytes | `%zmm` | Linkage / notes |
|---|---:|---:|---:|---|
| `bpdf` (`--release`, `x86-64-v3`) | 348,592 | 348,664 / 348,656 | 0 | Dynamic, `libc.so.6` only |
| `bpdf` (`--release --lto=thin`, `x86-64-v3`) | 329,288 | 329,360 / 329,352 | 0 | Dynamic, `libc.so.6` only |
| `bpdf` (`--release --lto=thin`, `x86-64` control) | 325,704 | 325,776 / 325,768 | 0 | Dynamic, `libc.so.6` only |
| `qpdf` + `libqpdf.so.29.9.0` | 2,456,416 | 18,768 + 2,437,648 | 0 | Also links `libstdc++`, `libz`, `libjpeg`, `libgnutls`, etc. (**7.46×** `bpdf` ThinLTO) |
| `pdftotext` + `libpoppler.so.134.0.0` | 3,665,352 | 47,640 + 3,617,712 | 0 | Also links `libstdc++`, `libfreetype`, `libfontconfig`, `libz`, `libcurl`, etc. (**11.13×** `bpdf` ThinLTO) |
| `libz.so.1.3` | 113,000 | 113,000 | 0 | Shared by `qpdf` and `pdftotext` |

`blood 0.0.12` compiler binary also verified `0 %zmm`.

## Honest scope & fairness disclosures (Wave-0)

1. **ISA difference (and baseline control):** Primary `bpdf` binaries target `BLOOD_CPU=x86-64-v3` (`0 %zmm`), while `qpdf` (`11.9.0`) and `pdftotext` (`24.02.0`) are Ubuntu 24.04 prebuilt packages targeting baseline `x86-64` (`0 %zmm`). Neither side uses AVX-512. The baseline `BLOOD_CPU=x86-64` control table above shows `x86-64-v3` accounts for only 6.71% fewer instructions on `check` and 4.25% on `text_raw` (baseline `x86-64` remains 12.51× and 21.35× lower in instructions, respectively).
2. **Startup & dynamic-link overhead (`show_npages` / `info`):** The ~7.6–8.0× wall ratios on `show_npages` and `info` include `qpdf`'s ~33M-instruction total (32.96M `instructions:u`): `qpdf --version` alone executes 7.07M instructions (48.7× `bpdf --version`'s 0.15M) for dynamic linking and runtime constructors (`libqpdf`, `libstdc++`, `libgnutls`, etc.), and `qpdf --show-npages` adds `QPDF` runtime/crypto/xref initialization on top.
3. **Pinning & load guard:** The installed `bbench` binary does not yet expose `--pin`; single-core pinning used `taskset -c 2` around `bbench`. All 8 runs hit residual `load_1m = 0.70–0.81` and used `--max-load 2.0`; every `NOISY` warning is surfaced next to the medians above.
4. **I/O model & upfront bounds:** `bpdf` opens input files via `std.sys.Fs.open(O_RDONLY)`, checks `std.sys.Fs.stat_fd` against `MAX_FILE_SIZE` (512 MiB) before allocating/reading (following symlinks and rejecting directories, including in `merge`), and reads in bounded `read_some` loops. Output buffers cap initial pre-allocation at `MAX_PREALLOC` (16 MiB) and write via `open(O_WRONLY|O_CREAT|O_TRUNC)` + `write_all`. `qpdf` and `pdftotext` use buffered libc `FILE*` I/O. (On a lying `/Pages /Count 999` probe, `qpdf --show-npages` returns `999`, matching `bpdf show-npages`.)
5. **`bpdf check` vs `qpdf --check`:** `qpdf --check` also runs a full `QPDFWriter` decode-all pass to a null sink and tokenizes every page content stream, which `bpdf check` does not do. `bpdf check` validates the header, `startxref`/`%%EOF`, classic xref tables and cross-reference streams, `/Prev` chains, `/Root`, full `/Pages` tree (cycles + `/Count`), every in-use object's `endstream`/`endobj` framing, duplicate offsets, every compressed `/Type /ObjStm` entry, and full `FlateDecode` (RFC 1950/1951 + Adler-32 + PNG/TIFF predictors) and `ASCIIHexDecode` decompression of every stream. It does not parse/validate content-stream graphics operator semantics, linearization tables, encryption, outlines, AcroForms, or unsupported image filters.
6. **`bpdf text` vs `pdftotext`:** `bpdf text` extracts content-stream-order **7-bit ASCII** single-byte text without font loading, FreeType/fontconfig setup, or `ToUnicode` CMap decoding. Raw bytes `>= 0x80` are emitted verbatim (unlike `pdftotext`, which transcodes WinAnsi/encodings to UTF-8), and **Form XObject (`Do`) text is not extracted**. It matches `pdftotext -raw` byte-for-byte on the 7-bit ASCII benchmark corpus. Default `pdftotext` (`text_default`) is **not output-equivalent** (it performs a geometric layout pass and inserts an extra blank line before `\x0c`) and is marked parity `NONE`.
7. **`bpdf merge`/`split` vs `qpdf`:** `bpdf` rewrites only reachable page objects and their transitive dependencies into a clean PDF 1.7 classic `xref` file with a flat `/Pages` root and materialized inherited attributes. References from selected pages (e.g. `/Annots` -> `/Dest`, `/P`, `/B`) to unselected `/Type /Page` objects, interior `/Pages` nodes, or the old `/Catalog` emit `null` rather than pulling in unselected pages or the old page tree. It does not preserve outlines, bookmarks, AcroForms, or linearization, and does not repack output into object streams.
8. **Wave-0 exclusions:** No encryption (AES/RC4 — rejected with `Unsupported`), no JBIG2 / CCITT / JPEG2000 / LZW / DCT / ASCII85 stream decoders, no `ToUnicode` CMap or CID font decoding, no non-ASCII UTF-8 transcoding, no Form XObject (`Do`) text extraction, no linearization, no form flattening, no page rendering.
