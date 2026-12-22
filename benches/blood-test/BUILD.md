# Blood Test Runner — `blood test` latency & rival suite

Pinned thin wrapper for `bench/blood-test/` in `anomalyco/blood` at `bcacd7b04e26af0800db9f49193a6f3a68c6b8b5` (`v0.0.16`).

> **Source note:** Neither `.blood` source files nor upstream `bench/blood-test/run.sh` are vendored here; pass `BLOOD_SRC=/path/to/blood` to `./run.sh`.

> **Status:** Pending its first locked receipt under `results/`. Zero performance numbers are published here.

## Quick start

```sh
# Default profile (toml + bwc + bsed)
BLOOD_SRC=/path/to/blood ./run.sh

# Quick inner-loop profile with 1 timed run
BLOOD_SRC=/path/to/blood PROFILE=quick RUNS=1 ./run.sh

# Append matched 51-test head-to-head rival suite (cargo, go, zig, bun)
BLOOD_SRC=/path/to/blood RIVALS=1 OUT=out/blood-test-rivals.json ./run.sh

# Run against an unpinned or modified local checkout
BLOOD_SRC=/path/to/blood ALLOW_UNPINNED_SRC=1 PROFILE=quick ./run.sh

# List all upstream case IDs or pass extra flags directly to upstream run.sh
BLOOD_SRC=/path/to/blood ./run.sh --list
```

If `BLOOD_SRC` is unset, `run.sh` clones `anomalyco/blood` at the pinned commit `bcacd7b04e26af0800db9f49193a6f3a68c6b8b5` into `data/generated/blood`. When `BLOOD_SRC` is set, `run.sh` verifies that `HEAD` matches the pinned commit, that tracked files are clean, and that `bench/blood-test/run.sh` matches the pinned SHA-256 unless `ALLOW_UNPINNED_SRC=1`.

## Environment variables

| Variable | Default | Purpose |
| --- | --- | --- |
| `BLOOD_SRC` | *(unset; clones pinned commit)* | Existing checkout of `anomalyco/blood` |
| `BLOOD` | `blood` | Blood compiler binary (`0.0.16`) passed via `--blood` |
| `ALLOW_UNPINNED_SRC` | `0` | Set to `1` to skip `BLOOD_SRC` HEAD, clean-tree, and SHA-256 checks |
| `RIVALS` | `0` | Set to `1` to pass `--rivals` (compare against `cargo`, `go`, `zig`, `bun`) |
| `PROFILE` | *(unset; upstream default)* | Optional profile passed via `--profile` (`quick`, `default`, `full`) |
| `RUNS` | *(unset; upstream default `3`)* | Optional timed repeats per case passed via `--runs` |
| `OUT` | `out/blood-test.json` | Output schema-1 JSON path (`-` for stdout) |

Extra positional arguments passed to `./run.sh` are forwarded after environment-derived flags to `"$SRC_ROOT/bench/blood-test/run.sh"` (for example `--cases`, `--cargo-jobs`, `--keep-env`, `--std-store`, `--timeout`, `--no-table`, `--list`, `--help`).

## Prerequisites

- POSIX `sh`, `awk`, `jq`, and `git` (zero Python)
- Sub-second monotonic clock: `perl` with `Time::HiRes` (preferred; also enforces `--timeout` when `timeout`/`gtimeout` is absent) or GNU `date +%s%N`
- `blood` `0.0.16` (and optional `BLOOD_STD_STORE`; otherwise upstream seals `std-store` from `HEAD` `std/`)
- Optional rivals when `RIVALS=1`: `cargo`, `go`, `zig`, `bun` (uninstalled rivals auto-skip)

## What it measures

- **Cold:** `toml-cold-noload`, `toml-cold-load`, `bwc-cold-noload`, `bwc-cold-load`, `bsed-cold`, `bjq-cold`
- **Warm replay:** `toml-warm` (requires `executed == 0`), `bwc-warm-noload`, `bwc-warm-load`, `bsed-warm`, `bjq-warm`
- **1-line edit (`edit-1`):** `toml-edit-1` (requires `executed == 1`), `bwc-edit-1`, `bsed-edit-1`, `bjq-edit-1` — modifies a single filtered test line calling a stable helper with a new input and precomputed constant expected output
- **Whitespace / comment edit (`edit-ws`):** `toml-edit-ws` (requires `executed == 0`) — inserts a comment immediately after `namespace`, shifting all spans
- **Rivals (`--rivals`):** matched 51-test pure LCG fixture asserting precomputed integer constants across cold, warm, and filtered 1-line edit workflows for `blood` (raw and post-load), `cargo`, `go`, `zig`, and `bun`

Profiles:
- `quick`: `toml` (`cold-load`, `warm`, `edit-1`, `edit-ws`) + `bwc` (`cold-noload`, `warm-noload`, `warm-load`, `edit-1`)
- `default`: `quick` + `toml-cold-noload` + `bwc-cold-load` + `bsed` (`cold`, `warm`, `edit-1`)
- `full`: `default` + `bjq` (`cold`, `warm`, `edit-1`) + `rivals`

## Isolation & methodology

- Stages only committed `HEAD` files via `git archive HEAD` into an isolated scratch directory under `TMPDIR` (uncommitted edits in `BLOOD_SRC` are ignored by upstream staging).
- Runs timed invocations without `--self-profile`; peak RSS (`peak_rss_mib`) and per-phase durations (`check`, `emit`, `link`, `test_run`, `select`, `dispatch`) come from a separate untimed run.
- Scrubs `BLOOD_*` and `B2_*` (except `BLOOD_STD_STORE`), `LD_PRELOAD`, and `DYLD_INSERT_LIBRARIES` before timing. Preserves UTF-8 `LC_CTYPE` so UTF-8 tests run accurately (`LC_ALL=C` is scoped to `awk`/`sort`).
- In `--rivals` mode, pre-warms Go's cold `GOCACHE` with `go build std` to match prebuilt `std` in Blood, Rust, and Zig; parses Go warm hits from `go test -json` (`Cached: true`); runs Cargo with `--lib --offline`.
- Verifies strict parity by parsing each runner's actual summary line and checking cache/execution contracts.

> **Privacy note:** Raw JSON output may include local file paths or metadata. Sanitize host-specific paths before committing any receipt under `results/`.