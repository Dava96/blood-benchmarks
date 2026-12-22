# CLI Suite — Blood CLI tools vs system rivals

Pinned thin wrapper for `blood-dev bench-cli-suite` (`bench/cli-suite/` and `apps/bdev/bench/cli/`) in `anomalyco/blood` at `bcacd7b04e26af0800db9f49193a6f3a68c6b8b5` (`v0.0.16`).

> **Source note:** Source, `std`, `apps/*`, and `apps/bdev` are not vendored here; pass `BLOOD_SRC=/path/to/blood` to `./run.sh`.

> **Status:** Pending its first locked receipt under `results/`. Zero performance numbers are published here.

## Quick start

```sh
# All 10 tools, 10 timed ABBA runs each, pinned to core 2 (Linux)
BLOOD_SRC=/path/to/blood ./run.sh

# Single tool lane
BLOOD_SRC=/path/to/blood TOOL=bwc RUNS=10 PIN_CPU=2 ./run.sh

# Print schema-1 JSON directly to stdout
BLOOD_SRC=/path/to/blood TOOL=bhash OUT=- ./run.sh
```

If `BLOOD_SRC` is unset, `run.sh` clones `anomalyco/blood` at the pinned commit `bcacd7b04e26af0800db9f49193a6f3a68c6b8b5` into `data/generated/blood`. If `BLOOD_DEV` is absent, `run.sh` builds `bdev.main` (`apps/bdev`) into `out/bin/blood-dev` from an isolated staged workspace (`std`, `pkg/binfmt`, `pkg/tar`, `apps/bdev`).

## Environment variables

| Variable | Default | Purpose |
| --- | --- | --- |
| `BLOOD_SRC` | *(unset; clones pinned commit)* | Existing checkout of `anomalyco/blood` |
| `BLOOD` | `blood` | Blood compiler binary (`0.0.16`) |
| `BLOOD_DEV` | `blood-dev` | Prebuilt `blood-dev` binary (built from `apps/bdev` if absent) |
| `BLOOD_CPU` | `x86-64-v3` | Target CPU passed through to `blood build` |
| `PIN_CPU` | `2` | CPU core list passed to `--pin-core` (`taskset -c SPEC`; set empty to skip) |
| `RUNS` | `10` | Timed runs per command (`--runs`; `bbench` needs `>= 6` for a verdict) |
| `TOOL` | `all` | Lane selector: `bgrep\|bfd\|bjq\|bawk\|bdiff\|bwc\|bsed\|bsort\|bdu\|bhash\|all` |
| `OUT` | `out/cli-suite.json` | Output schema-1 JSON path (`-` for stdout) |

Upstream `blood-dev bench-cli-suite` also respects `BENCH_CORPUS`, `BENCH_BIN`, `BENCH_REBUILD=1`, `BENCH_WARMUP` (default `3`), `BENCH_LIBCNT` / `--collect-counters` (Linux `libcnt.so` 1-shot untimed counters), `BENCH_KEEP=1`, and `BLOOD_CC` (defaults to `clang-23` when present). Extra arguments passed to `./run.sh` are forwarded to `blood-dev bench-cli-suite`.

## Direct build & run (inside `blood`)

```sh
# Build blood-dev once (if not shipped beside blood)
blood build bdev.main -o target/blood-dev

# Run all 10 tools with 10 timed runs pinned to core 2
BLOOD_CPU=x86-64-v3 ./target/blood-dev bench-cli-suite \
  --tool all --runs 10 --pin-core 2 --out out/cli-suite.json
```

`bench-cli-suite` builds `apps/bbench` and each requested Blood tool (`apps/<tool>`) into a private per-run directory using `BLOOD` (unless `BENCH_BIN` is set explicitly). It never rebuilds the compiler.

## The 10 tools and rivals

| Blood tool | Rivals | Workloads | Notes / parity |
| --- | --- | --- | --- |
| `bgrep` | `rg` | `log_count`, `tree_count` | `tree_count` uses `--verify-sort`. Asymmetric threads: `--sort path` disables `rg` parallelism and `log_count` is a single file (1T in `rg`), while `bgrep` uses parallel workers; see notes below for 1T (`-j1`) and unsorted MT pairings. |
| `bfd` | `fd` | `tree_ext`, `tree_match` | Both workloads sort stdout under `LC_ALL=C` (`--verify-sort`). |
| `bjq` | `jq` (`jaq` optional) | `ndjson_levels`, `ndjson_select`, `ndjson_levels_jaq`, `json_array_select` | Exact stdout SHA-256 parity. |
| `bawk` | `mawk`, `gawk` | `tsv_sum`, `csv_errors` | Runs whichever of `mawk`/`gawk` are installed (at least one required). |
| `bdiff` | `diff` | `unified50k` | Both exit `1`; runs `bbench --ignore-failure`, hashes unified diff verbatim (never sorted). |
| `bwc` | `wc` (GNU coreutils) | `log_lines`, `log_chars`, `tsv_words` | Asymmetric: `bwc -l` stripes files `>= 8 MiB` across up to 4 workers; `bwc -m` uses `fstat` under `LC_ALL=C`. |
| `bsed` | `sed` (GNU) | `log_sub`, `log_delete`, `log_filter`, `log_ere_multi` | Exact stdout SHA-256 parity under `LC_ALL=C`. |
| `bsort` | `sort` (GNU) | `lex_1t`, `numeric_1t`, `unique_1t`, `reverse_1t` | Strictly 1T-vs-1T (`--parallel=1`) under `LC_ALL=C`. |
| `bdu` | `du` (GNU `>= 9.2`) | `tree_sb_1t`, `tree_sk_1t`, `tree_b_1t` | Strictly 1T-vs-1T (`bdu -j 1`); `tree_b_1t` uses `--verify-sort`. |
| `bhash` | `sha256sum` (`b3sum` optional) | `sha256_log50m`, `sha256_batch`, `blake3_log50m` | Strictly 1T-vs-1T (`b3sum --num-threads 1`). |

## Deterministic corpus (`cli-suite-corpus-v3`)

Generated automatically on first use into `$BENCH_CORPUS` (default `$XDG_CACHE_HOME/blood/bench-corpus`, `$HOME/.cache/blood/bench-corpus`, or `$TMPDIR/blood-bench-corpus-u<uid>`):

- `log50m.txt` — 500,000 log lines (~50 MB, ~5% `ERROR`, `NEEDLE_A` every 997th line)
- `events.ndjson` — 100,000 JSON records (~15 MB)
- `array15m.json` — the same 100,000 records as one JSON array (~15 MB)
- `rows500k.tsv` / `rows500k.csv` — 500,000 tab- and comma-separated rows
- `tree/` — 100 directories × 100 files (`.log`, `.txt`, `.blood`, `.json`)
- `old50k.txt` / `new50k.txt` — 50,000-line pair with edits, deletions, and insertions
- `nums500k.txt` — 500,000 unsorted integers in `-50000..50000` with duplicates

## Parity gate & exit codes

Every workload must pass **two independent parity gates** before any winner is published:

1. **Upfront SHA-256 gate:** runs every candidate once, captures stdout and exit code, sorts only on lanes marked `--verify-sort`, and compares SHA-256 digests. A mismatch skips `bbench` timing, marks `status: "parity_failed"`, and exits `1`.
2. **`bbench` parity gate:** runs ABBA-interleaved timed samples (default 3 warmup + 10 timed) with mandatory BLAKE3 + exit-code verification on every candidate. `speedup.ratio` is `median(baseline / candidate)` (`< 1` means the rival is slower, i.e. Blood is faster).

Exit codes: `0` parity held, `1` workload parity or timing failure, `2` bad input or failed stage, `3` `--pin-core` passed without `taskset`.

### Output mode & concurrency notes (supplemental `bbench` runs)

- **GNU `grep -c` `/dev/null` short-circuit (use `--output pipe`):** GNU `grep -c` skips full scanning when stdout is redirected to `/dev/null` (for example, `corpus_log_count_1t`, `corpus_log_regex_1t_count`, and `corpus_log_regex_error_ms_1t` in `results/v0.0.17/cli-suite.json` finish in ~1.30–1.34 ms). When running `bbench` directly against `grep -c` (or any rival that special-cases `/dev/null`), pass `--output pipe` (64 KiB chunk draining) — pinning only the benchmarked child with `taskset` and leaving `bbench` unpinned so pipe draining never contends on the same core.
- **`--sort path` and 1T `rg` comparisons:** Passing `--sort path` disables `rg`'s multi-threaded directory traversal, so `corpus_tree_count_sorted_mt` pits multi-threaded `bgrep` against single-threaded `rg` (and `log_count` searches a single file, which `rg` scans single-threaded). For matched-concurrency comparisons, run `bgrep -j1` against `rg -j1` for 1T (e.g. `corpus_tree_count_1t`, `corpus_log_count_1t_pipe`), or omit `--sort path` and verify parity via `bbench --verify-sort` for MT (e.g. `corpus_tree_count_mt_nosort`).

> **Privacy note:** Raw `cli-suite.json` records absolute binary and corpus paths. Strip or sanitize host-specific paths before committing any receipt under `results/`.
