# `regex` — Blood `pkg/regex` vs Rust `regex` 1.13.2 & C PCRE2 10.50 JIT

- **Tier:** `idiomatic-safe` (zero `unsafe`, zero FFI in `pkg/regex` and harness; pure Blood `std.sys.Fs`/`Env`/`Stdio`).
- **Measurement tier:** `exploratory` (host 1-minute load stayed above `0.5` due to concurrent jobs on other cores of the 8-vCPU VM; all 44 recorded pairs passed `--max-load 2.0`, observed load `1.6455..1.9829`, pinned to core 2 via `taskset -c 2`).
- **Blood source:** `anomalyco/blood` commit `d55636d4ce536d48b0efaa3c3886f1fe924b7641` (`pkg/regex`: 41 non-test `.blood` files, 23,808 lines, 0 non-comment `unsafe` tokens, pinned UCD 16.0.0). Source is **not** vendored here.
- **Compiler:** `blood 0.0.13 (#23cf2d4e, store vintage #6d46aeab)` (`BLOOD_CPU=x86-64-v3`, `BLOOD_JOBS=3`, `LC_ALL=C`, `0 %zmm`).
- **Receipt:** `results/v0.0.13/regex.json` (44/44 `bbench` pairwise ABBA runs, 44/44 exact BLAKE3 stdout + exit-code `PASS`).

## Quick Reproduce

```sh
BLOOD_SRC=/path/to/blood \
  BLOOD_BIN=blood BBENCH_BIN=bbench CC=clang-23 \
  ./run.sh
```

`run.sh` downloads the two pinned `BurntSushi/rebar@463d00f31887e84c38467805b9e3122c314b9521` haystacks, builds PCRE2 10.50 statically from source with `clang-23 -O3 -march=x86-64-v3 --enable-jit`, builds Rust `regex 1.13.2` with `RUSTFLAGS='-C target-cpu=x86-64-v3'` (`--release` and `--profile release-thin`), builds Blood `regex_bench` (`--release` and `--release --lto=thin`) in a hardlinked workspace without modifying `BLOOD_SRC`, verifies `0 %zmm`, runs `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`, and runs `bbench --hw --lock --order abba --runs 10 --warmup 3`.

## Binary Sizes & ISA (`x86-64-v3`)

| Binary | Flags | Raw (bytes) | Stripped (bytes) | `.text` (bytes) | `%zmm` | Needed libs |
|---|---|---:|---:|---:|---:|---|
| `blood-rel` | `--release` | 708,736 | 708,728 | 501,386 | 0 | `libc.so.6` |
| `blood-thin` | `--release --lto=thin` | 764,056 | 764,048 | 566,914 | 0 | `libc.so.6` |
| `rust-rel` | `opt-level=3, lto=false, target-cpu=x86-64-v3` | 2,797,424 | 2,105,400 | 1,097,819 | 0 | `libgcc_s.so.1, libc.so.6` |
| `rust-thin` | `opt-level=3, lto=thin, target-cpu=x86-64-v3` | 2,794,360 | 2,110,624 | 1,131,773 | 0 | `libgcc_s.so.1, libc.so.6` |
| `pcre2-rel` | `clang-23 -O3 -march=x86-64-v3, static libpcre2-8.a (--enable-jit)` | 840,736 | 822,032 | 615,728 | 0 | `libc.so.6` |
| `go-rel` (a25 ref) | `GOAMD64=v3 go build (static)` | 2,900,462 | 1,909,656 | 813,457 | 485 | `static` |

- Shared `libc.so.6` (`glibc 2.39-0ubuntu8.9`) contains 654 runtime IFUNC-dispatched `%zmm` instructions (636 `__nss_database_lookup`, 18 `memcpy`), linked identically by Blood, Rust, and PCRE2.
- `go-rel` contains 485 runtime-dispatched `%zmm` instructions strictly inside Go 1.27 runtime/GC helpers (`64` `runtime.asyncPreempt.abi0`, `421` `internal/runtime/gc/scan.*AVX512*`), 0 in `regexp`.
- `pcre2-rel` embeds static `libpcre2-8.a` (10.50, 2026-12-14). Note that PCRE2 10.50 `src/pcre2_jit_simd_inc.h` disables SLJIT AVX2, so JIT fast-forward scans use 128-bit SSE2.

## Core 8 Unicode Workloads (`find_all`, pairwise ABBA, 10 runs + 3 warmup)

Every invocation reads the file once, validates UTF-8 once, compiles the regex once, runs `iters` iterations, and prints `<total_count> <total_sum_lo> <total_sum_hi>` (wrapping `u64` sums of half-open UTF-8 byte offsets). Ratios `> 1.0x` favor Blood.

### `blood-thin` vs `rust-rel` & `pcre2-jit`

| Workload | Pattern | Corpus (iters) | `blood-thin` vs `rust-rel` (wall) | `blood-thin` vs `rust-rel` (insn) | `bbench` verdict (vs `rust-rel`) | `blood-thin` vs `pcre2-jit` (wall) | `blood-thin` vs `pcre2-jit` (insn) | `bbench` verdict (vs `pcre2-jit`) |
|---|---|---|---:|---:|---|---:|---:|---|
| `literal_sherlock` | `Sherlock` | `en-sampled.txt` (×1000) | **2.16x** (53.2→24.7 ms) | 2.34x (492.7→210.1M) | Inconclusive (Bimodal): 2.20x [1.81..2.36] | **2.30x** (54.7→23.8 ms) | 3.82x (802.8→210.1M) | Inconclusive (Bimodal): 2.41x [2.30..3.15] |
| `alt7_names` | `Sherlock\|Holmes\|Watson\|Irene\|Adler\|Inspector\|Lestrade` | `en-sampled.txt` (×300) | **1.26x** (42.7→33.9 ms) | 1.08x (406.8→378.0M) | Faster: 1.26x [1.26..1.31] | **10.50x** (358.2→34.1 ms) | 12.22x (4620.2→378.0M) | Faster: 10.69x [9.55..11.06] |
| `ci_sherlock` | `(?i)sherlock` | `en-sampled.txt` (×200) | **0.27x** (35.1→129.7 ms) | 0.28x (307.5→1092.8M) | Inconclusive (Bimodal): 0.28x [0.22..0.33] | **1.20x** (169.4→141.3 ms) | 0.76x (826.6→1092.8M) | Inconclusive (Noisy): 1.16x [1.02..1.39] |
| `word_ing` | `\w+ing\b` | `en-sampled.txt` (×40) | **4.95x** (250.7→50.6 ms) | 5.69x (1938.9→341.0M) | Faster: 4.99x [4.78..5.66] | **4.08x** (242.0→59.4 ms) | 3.82x (1303.1→341.0M) | Faster: 4.24x [3.85..4.74] |
| `email_src` | `[\w.+-]+@[\w-]+\.[\w.-]+` | `rust-src-tools.txt` (×10) | **1.35x** (13.7→10.1 ms) | 2.29x (22.4→9.8M) | Faster: 1.30x [1.24..1.48] | **43.24x** (413.7→9.6 ms) | 273.15x (2676.6→9.8M) | Inconclusive (Bimodal): 42.35x [35.24..48.29] |
| `date_iso` | `[0-9]{4}-[0-9]{2}-[0-9]{2}` | `rust-src-tools.txt` (×25) | **3.24x** (69.7→21.5 ms) | 4.09x (334.8→81.8M) | Faster: 3.25x [2.95..3.54] | **1.64x** (34.7→21.2 ms) | 2.08x (170.2→81.8M) | Inconclusive (Bimodal): 1.65x [1.59..2.08] |
| `bounded_dot` | `Sherlock.{0,20}Holmes` | `en-sampled.txt` (×250) | **1.12x** (33.7→30.1 ms) | 0.87x (237.2→273.6M) | Faster: 1.12x [1.11..1.13] | **0.75x** (23.4→31.3 ms) | 0.84x (229.4→273.6M) | Inconclusive (Bimodal): 0.75x [0.62..0.85] |
| `quoted_str` | `"[^"]{0,30}"` | `rust-src-tools.txt` (×15) | **0.97x** (59.4→61.4 ms) | 0.76x (288.0→377.7M) | Inconclusive (Noisy): 0.93x [0.87..1.02] | **0.73x** (42.0→57.3 ms) | 0.61x (230.0→377.7M) | Slower: 0.72x [0.68..0.75] |

### `blood-rel` vs `rust-rel` & `blood-thin` vs `rust-thin` (matched LTO)

| Workload | `blood-rel` vs `rust-rel` (wall) | `blood-rel` vs `rust-rel` (insn) | `bbench` verdict | `blood-thin` vs `rust-thin` (wall) | `blood-thin` vs `rust-thin` (insn) | `bbench` verdict |
|---|---:|---:|---|---:|---:|---|
| `literal_sherlock` | 2.20x (56.8→25.8 ms) | 2.09x (492.7→235.4M) | Faster: 2.08x [1.87..2.19] | 1.83x (46.7→25.5 ms) | 2.34x (492.7→210.1M) | Faster: 1.79x [1.62..1.93] |
| `alt7_names` | 1.33x (44.6→33.5 ms) | 1.05x (406.8→388.2M) | Faster: 1.29x [1.16..1.43] | 1.24x (46.3→37.3 ms) | 1.08x (407.2→378.0M) | Inconclusive (Bimodal): 1.27x [0.97..1.94] |
| `ci_sherlock` | 0.27x (37.9→142.9 ms) | 0.29x (307.5→1062.5M) | Inconclusive (Bimodal): 0.23x [0.22..0.33] | 0.25x (31.1→122.5 ms) | 0.28x (307.6→1092.8M) | Slower: 0.25x [0.23..0.28] |
| `word_ing` | 5.15x (274.0→53.2 ms) | 4.91x (1938.9→395.3M) | Inconclusive (Bimodal): 5.28x [4.81..6.94] | 5.32x (313.9→59.1 ms) | 5.68x (1938.3→341.0M) | Faster: 5.24x [4.76..5.99] |
| `email_src` | 1.32x (12.5→9.5 ms) | 2.15x (22.4→10.5M) | Faster: 1.33x [1.30..1.41] | 1.28x (12.3→9.6 ms) | 2.27x (22.3→9.8M) | Faster: 1.27x [1.20..1.31] |
| `date_iso` | 3.32x (60.1→18.1 ms) | 4.22x (334.8→79.4M) | Faster: 3.34x [3.19..3.50] | 3.35x (67.3→20.1 ms) | 4.11x (335.9→81.8M) | Inconclusive (Bimodal): 3.45x [3.23..4.29] |
| `bounded_dot` | 1.03x (32.6→31.6 ms) | 0.81x (237.2→293.6M) | Inconclusive (OverlappingCi): 1.04x [0.95..1.07] | 1.05x (30.5→29.1 ms) | 0.87x (237.2→273.6M) | Inconclusive (BelowThreshold): 1.05x [1.01..1.06] |
| `quoted_str` | 1.02x (69.7→68.3 ms) | 0.68x (288.0→422.5M) | Inconclusive (Noisy): 1.02x [0.91..1.17] | 0.92x (63.0→68.6 ms) | 0.76x (288.0→377.7M) | Inconclusive (Noisy): 0.97x [0.86..1.05] |

### A/A Control & Diagnostic ASCII Case-Fold

- **A/A control** (`blood-thin-a` vs `blood-thin-b`, `literal_sherlock` ×1000): `20.06 ms` vs `20.21 ms`, `Inconclusive (OverlappingCi): 1.00x [0.96..1.02]`, `Welch p = 0.99`, `210.14M` vs `210.14M` insn (`1.00x`).
- **`diag_ci_ascii`** (`(?i)sherlock`, ASCII/bytes mode, `en-sampled.txt` ×1000):
  - `blood-rel` vs `rust-rel`: **4.06x** wall (170.23→41.91 ms), **3.69x** insn (1522.77M→412.82M), Faster: 3.99x [3.72..4.27]
  - `blood-thin` vs `rust-rel`: **4.22x** wall (168.30→39.87 ms), **3.95x** insn (1522.77M→385.56M), Inconclusive (Bimodal): 4.41x [3.53..5.80]
  - `blood-thin` vs `pcre2-jit`: **2.44x** wall (95.19→38.94 ms), **2.81x** insn (1082.88M→385.56M), Inconclusive (Bimodal): 2.37x [2.19..2.79]

## Pathological Backtracking (`a?^n a^n` on `a^n`)

- `n = 25` (`×200,000`): `blood-thin` `29.89 ms` vs `rust-rel` `29.63 ms` (`0.99x` wall, `0.68x` insn, `~149 ns`/match); `blood-rel` `46.59 ms` vs `rust-rel` `45.09 ms` (`0.97x` wall, `0.59x` insn).
- `n = 25` (`×20,000`): `blood-thin` `6.24 ms` vs `go-rel` `213.20 ms` (**34.14x** wall, **56.63x** insn).
- `PCRE2 10.50` (JIT & interpreter, single run `×1`, default `match_limit = 10,000,000`): `n=18` OK (3.96 ms), `n=20` OK (22.55 ms), `n=22` OK (16.72 ms), **`n=23` & `n=25` abort with `PCRE2_ERROR_MATCHLIMIT` (`-47`)**.

### Scaling (`×100,000`, 5 runs + 1 warmup)

| `n` | `rust-rel` ms (insn) | `blood-thin` ms (insn) | Wall ratio | Insn ratio |
|---:|---:|---:|---:|---:|
| 20 | 17.51 ms (123.90M) | 17.93 ms (159.87M) | 0.98x | 0.78x |
| 25 | 22.66 ms (121.40M) | 20.48 ms (177.15M) | 1.11x | 0.69x |
| 30 | 17.79 ms (133.95M) | 23.91 ms (194.49M) | 0.74x | 0.69x |
| 50 | 34.59 ms (216.20M) | 32.68 ms (289.78M) | 1.06x | 0.75x |
| 100 | 56.89 ms (356.75M) | 6.52 ms (55.10M) | 8.73x | 6.47x |

At `n >= 64`, `pkg/regex/engine/run.blood:84` (`CountedRun`) activates and drops Blood's `n=100` instructions from `289.78M` (`n=50`) to `55.10M` (`8.73x` faster wall than Rust). Edge-case parity on `a^100`, `a^99`, `a^99b`, and `ba^100b` matches Rust identically.

## Root-Cause Notes & Honest Losses

1. **`ci_sherlock` (`(?i)sherlock`, Unicode) — 0.27x vs `rust-rel` (3.70x slower wall, 3.55x more insns, 40.6x more branch misses):**
   - Unicode case folding expands `s` → `{s, S, U+017F ('ſ')}` and `k` → `{k, K, U+212A ('K')}` (verified on a probe string where Blood, Rust, PCRE2, and Go all returned `4 55 90`).
   - `extract_lead` (`pkg/regex/regex_prefilter.blood:741`) cannot produce `LeadSkip.Fold` and returns `LeadSkip.Byte3`; `prefer_inner` chooses `InnerSkip.Pair` over the ASCII interior `herloc`.
   - Unlike `lead_fold_next` (`pkg/regex/regex_prefilter.blood:803-867`), which scans 128 bytes/iter (4× unrolled `std.simd.u8x32`) checking both folded bytes simultaneously, `inner_find_hit` (`pkg/regex/regex_prefilter.blood:1003-1034`) scans only **one** byte via `pf_scan_byte`, drops out of SIMD on every single `c`/`C` or `h`/`H` (~1 hit per 30 bytes), and runs scalar neighbor checks — causing **5.99M branch misses** (29,960/iter) vs Rust's 147.7K (739/iter) and Blood's own ASCII `lead_fold_next` at **45.1K** over 1,000 iters (45.1/iter, **664× fewer** per iter!).
   - **Fix:** port `lead_fold_next`'s 4×-unrolled dual-probe `u8x32` loop into `inner_find_hit`'s `InnerSkip.Pair` arm.
2. **`quoted_str` (`"[^"]{0,30}"`) — 0.73x vs `pcre2-jit` (`Slower [0.68..0.75]`), 0.97x vs `rust-rel` (`0.76x` insn):**
   - Single-byte literal prefix `"` with `!can_full` misses `extract_lead`'s `exact >= 2` check, and `find_all_bytes_into_scratch` materializes 19,262 `Span{lo, hi}` entries (308 KiB) into `buf<Span>` per iteration instead of streaming.
3. **`bounded_dot` (`Sherlock.{0,20}Holmes`) — 0.75x vs `pcre2-jit` (`Inconclusive Bimodal [0.62..0.85]`), 1.12x vs `rust-rel` (`0.87x` insn):**
   - `flat_dfa=false`: uses `LeadSkip.Exact` (`Sherlock`) followed by forward-only DFA verification (no unanchored flat DFA table).

## Semantic Parity & Safety Checks

- `blood check regex_bench/`: `ok: check`; `blood lint regex_bench/`: `ok: 0 lint findings`.
- `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`: passed on all 8 core workloads, `diag_ci_ascii`, and `pathological_a25`.
- Unicode probe `"SHERLOCK sherlock \u017fherlock sherloc\u212a\n"` with `(?i)sherlock`: Blood/Rust/PCRE2/Go all returned `4 55 90` (Unicode); Blood/Rust/PCRE2 all returned `2 9 25` (bytes/ASCII mode).
- Unicode probe `"caf\u00e9ing \u00fcbering walking 123ing _ing\n"` with `\w+ing\b`: Blood/Rust/PCRE2 all returned `5 86 119`; Go returned `4 88 111` (ASCII-only `\w`), which is why Go is excluded from the core Unicode table.
