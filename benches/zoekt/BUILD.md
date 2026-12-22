# bzoekt — Zoekt-Compatible Trigram Code Search Engine (Core v1)

Self-contained, **zero-`unsafe`**, **zero-FFI** (`deps: []`, pure `std.sys.Host` + `std.simd`) Blood `0.0.12` implementation of the core Sourcegraph Zoekt trigram indexing, query parsing, linear-time regex, and search engine under `blood/`.

## Package layout

| File | Role |
|---|---|
| `blood/package.blood` | Standalone package manifest (`name: "bzoekt"`, `deps: []`, no `ffi`) |
| `blood/shard.blood` | `.bzoekt` v1 binary shard format, LEB128 delta-varint codec, header + endpoint validation on open with lazy lookup-time bounds/monotonicity checks (`--full-validate` / `info --verify` validates every prefix bucket, key, and posting offset upfront), O(1) 65,536-entry 2-byte prefix trigram lookup directory, FNV-1a/SplitMix64 checksum helpers, and extension-based language table |
| `blood/index.blood` | Iterative repository walker (skipping `.git`, `.hg`, `.svn`), symlink target indexing, SIMD full-content NUL binary detection, configurable `--file-limit` / `--shard-limit` (clamped at 2 GiB so 32-bit name/posting offsets stay safely below 4 GiB, plus checked `u32` serialization) / `--max-trigram-count`, deterministic basename disambiguation (`x/foo` vs `y/foo` -> `foo`, `foo_2`), open-addressing trigram builder (`(tri << 32) \| (last_doc + 1)` single-cache-line probe), O(U + 65,536) 16-bit prefix bucket sort, and deterministic `.bzoekt` shard writer |
| `blood/regex.blood` | Linear-time, backtrack-free Thompson NFA regex engine (`.`, `*`, `+`, `?`, lazy qualifiers, `{m,n}`, `\|`, `(...)`, `(?:...)`, `(?i)`/`(?-i)`/`(?m)`, `[...]`, `[^...]`, `\d`/`\D`/`\w`/`\W`/`\s`/`\S`, `^`, `$`, `\b`, `\B`, `\A`, `\z`, escapes), AST node/depth & quantifier-chaining guards, 8,192-instruction NFA cap applied before budgeted Russ Cox-style trigram expression extraction (`TRI_ANY` fallback), single-pass SIMD prefix jump when the active thread set is empty (never restarting active threads), AVX2 32-byte paired-byte case-insensitive search (`0 %zmm`), and SIMD newline counting |
| `blood/query.blood` | Zoekt-compatible query lexer, depth-capped recursive-descent parser (rejecting `()`, dangling `or`/`AND`, and negated `case:`), AST, global `case:yes`/`no`/`auto` (smart-case) resolution, `ExpandFileContent` (`pat` -> `file:pat OR content:pat`), implicit `AND`, `OR`/`or`, `-` negation, `(...)`, quoted phrases, `file:`/`f:`, `repo:`/`r:`, `content:`/`c:`, `lang:`, `regex:`/`re:`, `/<regex>/`, pure-literal lowering, and whole-shard repo filter extraction |
| `blood/search.blood` | Shortest-first posting-list intersection with streaming varint decode + galloping advance, sorted union, cached per-atom first-hit verification, incremental SIMD line-number extraction, Zoekt-style ranking (atom, filename, word-boundary, exact-case, match-count bonuses, deterministic filename tie-break), and batch checksum evaluation |
| `blood/main.blood` | CLI subcommands: `index`, `search`, `batch`, `info` |
| `blood/tests.blood` | Unit tests covering varint round-trip boundaries, upfront & lazy malformed-shard negative controls (including bad interior buckets, out-of-range/inverted posting offsets, and unsorted keys), query/search semantics and syntax rejections, binary/small-file skip behavior, regex anchors/word boundaries, unsupported RE2 syntax rejections, ReDoS & 64 KiB pathological prefix-hit linearity, quantifier bombs & trigram-budget fallback, multiline attribution, shard-limit clamping, and repo basename disambiguation |
| `go/batch.go` | Tiny in-memory batch search harness calling upstream `github.com/sourcegraph/zoekt` (`search.NewDirectorySearcher` + `query.Parse`/`ExpandFileContent`/`Simplify`) with identical FNV-1a + SplitMix64 match checksums |
| `data/queries.txt` | 28 diverse queries covering rare/medium/common literals, smart-case, `case:yes`/`no`, `AND`, `or`, `-negation`, `file:`, `-file:`, `repo:`, `c:`, `lang:`, quoted phrases, anchored/alternation regexes, short 2-char queries, zero-match, filename match, parenthesized boolean, and binary filename match |
| `data/verify.py` | Head-to-head parity verifier comparing `bzoekt` against upstream `zoekt` on `queries_sha256`, file sets, `(file, line)` sets, and fatal 64-bit match checksums (reporting missing query IDs as `DIFF`) |

## Reproducible corpus (100% public)

Shallow-clone the 7 pinned public repositories into `data/generated/corpus/` (total excluding `.git`: **2,760 regular files + 2 symlinks = 2,762 entries**, **32,197,351 raw bytes / 30.71 MiB**):

```sh
mkdir -p data/generated/corpus out
cd data/generated/corpus
git clone --depth 1 https://github.com/sourcegraph/zoekt.git zoekt             # 273b279f1963225e474de2225f1867f2d3d45393
git clone --depth 1 https://github.com/BurntSushi/ripgrep.git ripgrep          # 3e85c6c148fdce38a99ceeb9d2780dc7b03b4a4f
git clone --depth 1 https://github.com/tree-sitter/tree-sitter.git tree-sitter # dd909459af39a0dabdbbf3762626f5bbd10bd7bb
git clone --depth 1 https://github.com/jqlang/jq.git jq                        # dd3604ae37f8c0790590aa6c61feefb447ee15a5
git clone --depth 1 https://github.com/caddyserver/caddy.git caddy             # e3716ae16d2b12a0a797f2d40e5e0d1b2411dc9f
git clone --depth 1 https://github.com/sharkdp/fd.git fd                       # d5e53849ce96ee1dd8a9a8daa50942bc820d7811
git clone --depth 1 https://github.com/BurntSushi/regex.git regex              # c9f1a22754552e5c22f505c15fb9d2f3ee464015
```

(To check out an exact historical commit if `HEAD` has moved, run `git fetch --depth 1 origin <sha> && git checkout <sha>` inside each clone.)

With `--file-limit 1048576 --max-trigram-count 1000000`, **2,730 / 2,762** entries are content-indexed (**24,399,135 bytes / 23.27 MiB**), and 32 are skipped as filename-only metadata documents (3 > 1 MiB, 22 containing a NUL byte, 7 < 3 bytes).

## Build, check, test, and verify

Run from `benches/zoekt/`:

```sh
# 1. Upstream Zoekt binaries (matched x86-64-v3 target)
(cd data/generated/corpus/zoekt && \
  GOAMD64=v3 go build -o ../../../../out/zoekt-index ./cmd/zoekt-index && \
  GOAMD64=v3 go build -o ../../../../out/zoekt ./cmd/zoekt && \
  GOAMD64=v3 go build -o ../../../../out/zoekt-batch ../../../../go/batch.go)

# 2. Blood check, lint, unit tests (under allocator scrub + nocache), and release builds
export BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3
(cd blood && \
  blood --db .blood-db load . && \
  blood --db .blood-db check . && \
  blood --db .blood-db lint . && \
  BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 blood --db .blood-db test . && \
  blood --db .blood-db build --release bzoekt.main -o ../out/bzoekt-rel && \
  blood --db .blood-db build --release --lto=thin bzoekt.main -o ../out/bzoekt-thin)

# Verify 0 AVX-512 %zmm instructions
objdump -d out/bzoekt-rel  | grep -c '%zmm' || true
objdump -d out/bzoekt-thin | grep -c '%zmm' || true

# 3. Index corpus with matched limits
REPOS="data/generated/corpus/zoekt data/generated/corpus/ripgrep data/generated/corpus/tree-sitter data/generated/corpus/jq data/generated/corpus/caddy data/generated/corpus/fd data/generated/corpus/regex"
./out/bzoekt-thin index -o data/generated/idx-blood --file-limit 1048576 --max-trigram-count 1000000 $REPOS
./out/zoekt-index -disable_ctags -file_limit 1048576 -max_trigram_count 1000000 -parallelism 1 -index data/generated/idx-go $REPOS

# 4. Verify shards and 28-query parity against upstream zoekt
./out/bzoekt-thin info --verify data/generated/idx-blood
python3 data/verify.py \
  --bzoekt ./out/bzoekt-thin \
  --zoekt-batch ./out/zoekt-batch \
  --bzoekt-idx data/generated/idx-blood \
  --zoekt-idx data/generated/idx-go \
  --queries data/queries.txt
```

## Summary of results (`blood 0.0.12`, `x86-64-v3`, Linux x86_64)

All `bbench` runs used `--hw --max-load 2.0 --lock --runs 10 --order abba` with `kernel.perf_event_paranoid=1`. Full sanitized receipts live in `../../results/v0.0.12/zoekt.json`.

> **Noise, verdict, and load caveat:** The recorded receipts were captured on an 8-vCPU VM with 1-minute host load `0.62–1.80` (elevated at `1.07` during `search_regex` and `1.80` during `batch_1400`, permitted by `--max-load 2.0`). Consequently, `bbench` flagged `index`, `search_rare`, and `search_common` comparisons against `zoekt` as **`Inconclusive (Bimodal)`**, and `bzoekt-thin` vs `bzoekt-rel` as **`Inconclusive` (`OverlappingCi`, `Bimodal`, or `Noisy`)**. Only `search_regex` and `batch_1400` vs `zoekt` produced a non-inconclusive `bbench` verdict (`Slower`). User-space instruction counts and Welch `p`-values are shown alongside medians, 95% CIs, and CVs in `../../results/v0.0.12/zoekt.json`.

| Workload (host `load_1m`) | `bzoekt` (`--release`) median [95% CI] (CV) | `bzoekt` (`--lto=thin`) median [95% CI] (CV) | Upstream `zoekt` (1T) median [95% CI] (CV) | Upstream `zoekt` (MT) median [95% CI] (CV) | `bbench` verdict (vs `bzoekt-rel`) | Parity |
|---|---:|---:|---:|---:|---|---|
| `index` (0.73) | 325.8 ms [259.3–404.5] (23.5%, 1.19B insn, 34.4 MiB) | 336.5 ms [262.1–405.2] (23.8%, 1.25B insn, 34.3 MiB) | 1,975 ms [1,906–2,224] (12.9%, 16.83B insn, 246.0 MiB) | 1,929 ms [1,744–2,035] (9.4%, 4T, 16.54B insn, 227.7 MiB) | thin: `Inconclusive (OverlappingCi)`; 1T & 4T: `Inconclusive (Bimodal)` | 2,762/2,762 entries |
| `search_rare` (0.62) | 7.34 ms [7.04–9.26] (14.9%, 1.23M insn, 9.1 MiB) | 7.29 ms [6.95–8.94] (16.2%, 1.22M insn, 9.1 MiB) | — | 44.79 ms [43.90–48.07] (5.6%, 223.85M insn, 64.0 MiB) | thin: `Inconclusive (Bimodal)`; zoekt: `Inconclusive (Bimodal)` | Exact sorted BLAKE3 (93 lines) |
| `search_common` (0.62) | 20.32 ms [19.60–24.00] (13.7%, 87.20M insn, 12.7 MiB) | 20.98 ms [20.34–22.52] (13.8%, 86.73M insn, 12.7 MiB) | — | 73.93 ms [68.21–81.98] (17.6%, 523.82M insn, 106.8 MiB) | thin: `Inconclusive (OverlappingCi)`; zoekt: `Inconclusive (Bimodal)` | Exact sorted BLAKE3 (21,312 lines) |
| `search_regex` (1.07) | 9.28 ms [8.78–9.80] (6.2%, 16.56M insn, 9.1 MiB) | 9.87 ms [8.99–11.09] (11.5%, 16.55M insn, 9.1 MiB) | — | 112.46 ms [107.99–130.66] (17.0%, 1.81B insn, 90.8 MiB) | thin: `Inconclusive (Bimodal)`; zoekt: `Slower` | Exact sorted BLAKE3 (45 lines) |
| `batch_1400` (1.80) | 668.3 ms [653.5–697.6] (5.1%, 6.91B insn, 33.4 MiB) | 664.4 ms [638.1–701.8] (8.4%, 6.80B insn, 33.3 MiB) | 11,805 ms [11,197–12,034] (4.4%, 166.61B insn, 133.5 MiB) | 6,193 ms [6,122–6,386] (2.3%, 8T, 166.95B insn, 132.9 MiB) | thin: `Inconclusive (Noisy)`; 1T & 8T: `Slower` | Exact BLAKE3 (28/28 queries) |

- **NOISY/outlier warnings in receipt:** `index` (`bzoekt-rel` 23.5% CV, `bzoekt-thin` 23.8% CV, `zoekt-index-1t` 12.9% CV + 1 slow outlier), `search_rare` (`bzoekt-rel` 14.9% CV, `bzoekt-thin` 16.2% CV), `search_common` (`bzoekt-rel` 13.7% CV + 2 slow outliers, `bzoekt-thin` 13.8% CV + 2 slow outliers / 1 extreme, `zoekt` 17.6% CV + 1 slow outlier), `search_regex` (`bzoekt-thin` 11.5% CV, `zoekt` 17.0% CV + 1 slow outlier), `batch_1400` (`bzoekt-rel` 1 slow outlier, `bzoekt-thin` 1 slow + 1 fast outlier).
- **`batch_1400` work asymmetry (important):** In `batch_1400`, `bzoekt`'s `MODE_BATCH` hashes `(repo/file:line_number)` directly from matching 1-based line numbers without copying `LineMatch.Line` byte slices or constructing match-fragment structs. By contrast, `go/batch.go` calls upstream Go `search.DirectorySearcher.Search`, which allocates and copies full `LineMatch.Line` bytes and match fragments for all 21,312+ matching lines on every repeat (even though `go/batch.go` only hashes `LineNumber`). The CLI `search_*` workloads (`search_rare`, `search_common`, `search_regex`) do materialize and emit matching line text in both tools and compare exact sorted stdout BLAKE3.
- **On-disk shard size:** `bzoekt` **32,842,532 B (31.32 MiB, 1.35× raw indexed)** vs `zoekt` **73,948,683 B (70.52 MiB, 3.03× raw indexed)** — **2.25× smaller**.
- **Stripped binary size (from receipt):** `bzoekt` `--lto=thin` **446,168 B (435.7 KiB)** (`--release` **453,136 B / 442.5 KiB**) vs `zoekt` **22,559,312 B** + `zoekt-index` **21,974,448 B** = **44,533,760 B (42.47 MiB)** — **99.8× smaller** (and `zoekt-batch` is **22,328,560 B / 21.29 MiB**).
- **Important comparison note:** `zoekt` and `zoekt-index` are full production Go binaries that also embed HTTP/gRPC servers, Prometheus metrics, protobuf, `go-enry`, and richer `.zoekt` v16 shard indexes (global byte-offset postings, newline tables, case/symbol sections, BM25 metadata). `bzoekt` is an idiomatic-safe core v1 trigram search engine using per-document delta-varint postings plus SIMD verification.
- **Note on default shard validation:** `search` and `batch` validate the 128-byte header, section bounds, monotonic document name/content offsets, and trigram prefix-directory/posting-offset endpoints upfront, then bounds-check and monotonicity-check interior prefix buckets, visited trigram keys, and posting spans lazily on lookup. Pass `--full-validate` (or run `bzoekt info --verify`) to scan every bucket, key, and posting offset upfront.

## Documented semantic differences & v1 gaps

### Regex syntax & RE2 differences
- **Rejected unsupported RE2 constructs (return `RegexError.Syntax`):**
  - Unknown ASCII alphanumeric escapes outside `[...]` (e.g. `\x`, `\p`, `\P`, `\0`–`\9`, `\Q`, `\E`, `\u`, `\U`, `\a`, `\c`, `\C`, `\G`, `\Z`).
  - Unknown ASCII alphanumeric escapes inside `[...]`, including `\b` and `\B`.
  - POSIX character classes, collating elements, and equivalence classes (`[[:alpha:]]`, `[.ch.]`, `[=a=]`).
  - Chained quantifiers without parentheses (e.g. `a++`, `a**`, `a*+`, `a{6}{6}`, `a???`).
  - Unsupported inline group flags `(?s)`, `(?U)`, `(?-m)`, and named captures `(?P<name>...)` (`(?m)` is accepted because multiline `^`/`$` is always enabled).
- **Remaining differences vs RE2:**
  - `(?i)` / `(?-i)` inline flags reset at `|` alternation branches (e.g. in `(?i)a|b`, `b` reverts to the enclosing case sensitivity; wrap as `(?i)(a|b)` or `(?i:a|b)` for both branches).
  - Case folding and `\d`, `\w`, `\s`, `\b` are ASCII-only (no Unicode properties or Unicode case folding).
  - Capturing groups `(...)` behave identically to non-capturing `(?:...)` (no submatch extraction or backreferences).
  - Lazy qualifiers (`*?`, `+?`, `??`, `{m,n}?`) are parsed as valid syntax; because the engine reports boolean/line existence rather than shortest match spans, they behave identically to their greedy forms.
  - Complexity limits: AST max 16,384 nodes, parenthesis nesting max 64, single repeat bound `{m,n}` max 100, compiled NFA max 8,192 instructions (and 16,384 compile steps), and trigram analysis node budget 1,024 (falling back cleanly to `TRI_ANY`).

### Multiline regex line attribution
- **Single-line regexes (`!can_match_nl`):** Every 1-based line containing at least one match is emitted once.
- **Multiline regexes (`can_match_nl`, including `\s` which contains `\n`):** Both prefix-prefiltered and general paths execute the same single-pass `O(N * M)` Thompson NFA, tracking the earliest un-emitted starting line per active NFA state (re-sorting active threads only if out of order). Completing a later-starting match does **not** drop earlier-starting active threads — for example, `a[\s\S]*z|b` on `"a\nb\nz"` and `ab([\s\S]*z|c)` on `"ab\nabc\nz"` both emit `[1, 2]` (sorted ascending). When two un-emitted threads starting on different lines coalesce onto the exact same NFA state before either matches (e.g. `a[\s\S]*z` on `"a\na\nz"`), only the earlier starting line is retained so runtime remains strictly `O(N * M)` (`[1]`). This differs slightly from upstream Zoekt's RE2 `FindAllIndex` leftmost-first, non-overlapping attribution on overlapping/alternating multiline matches.

### Minor upstream parity differences
1. **Skipped small-file placeholder:** Upstream `zoekt` replaces files shorter than 3 bytes with the literal string `NOT-INDEXED: contains too few trigrams` and indexes that placeholder text, so searching `trigram` matches `jq/build/.gitignore` (which contains only `*`). `bzoekt` stores skipped files with empty content and indexes only their filename (and checks full-file NUL bytes via SIMD `find_byte`, matching upstream `zoekt`'s `bytes.IndexByte(content, 0)` — including `ripgrep/tests/data/sherlock-nul.txt` whose first NUL is at byte 77,041).
2. **`OR` vs `or`:** Upstream `zoekt` treats only lowercase `or` as boolean disjunction (uppercase `OR` is parsed as a case-sensitive literal substring). `bzoekt` accepts both `or` and `OR`. `data/queries.txt` uses lowercase `or` for strict cross-tool parity; unit tests verify uppercase `OR`.
3. **Slash-delimited regexes:** `bzoekt` supports both `regex:<pat>` and `/<pat>/` (as well as Zoekt's implicit regex syntax on bare words and `file:`/`repo:`). Upstream `zoekt` treats `/.../` as literal slashes, so `data/queries.txt` uses `regex:<pat>` and unit tests verify `/<pat>/`.
4. **Language detection (`lang:`):** `bzoekt` uses a deterministic extension/basename lookup table rather than `go-enry` content/ML detection. On the 7-repo corpus: `lang:go` **692/692**, `lang:rust` **331/331**, `lang:markdown` **137/137** (exact); `lang:c` 204 vs 201, `lang:toml` 44 vs 50, `lang:json` 42 vs 44, `lang:python` 17 vs 21.

### Explicit v1 scope gaps
- No HTTP webserver, gRPC API, OpenTelemetry/Prometheus telemetry, or Sourcegraph `indexserver` orchestration.
- No `universal-ctags` symbol indexing (`sym:`), no `branch:`/`rev:` multi-branch indexing, and no `.sourcegraph/ignore` or `.gitignore` processing beyond skipping `.git`/`.hg`/`.svn`.
- No Bloom filters, compound shard merging, roaring bitmaps, or `go-enry` ML language detection.
- No BM25 corpus-wide ranking, context lines (`-C`), JSONL output, or Unicode case folding (ASCII case folding only).
- Single-threaded execution: `-j` / `--jobs` is accepted for CLI compatibility, and all indexing/searching runs on 1 thread (without `mmap` FFI, reading shards via pure `std.sys.Fs.read_into`).