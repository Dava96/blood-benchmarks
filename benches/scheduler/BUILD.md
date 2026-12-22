# Scheduler: build and run

From `benches/scheduler/`, use Blood **0.0.14** with its adjacent `std-store`, a C11
compiler with pthreads, Go 1.24+, Rust 1.85+ with Cargo, `jq` 1.6+ and `timeout` (or
`gtimeout` on macOS). Cargo uses the checked-in lockfile. The local suite needs
no private checkout. Use a fresh external build directory for each configuration.

```sh
export BIN_DIR=$(mktemp -d "${TMPDIR:-/tmp}/sched-bench.XXXXXXXX")
export BLOOD=blood CC=cc GO=go CARGO=cargo
"$BLOOD" --version
sh run.sh --build-only
RUNS=1 WARMUPS=0 ONLY=s1,s2,r3 sh run.sh --skip-build
THREADS=8 RUNS=6 WARMUPS=1 OUT="$BIN_DIR/scheduler.jsonl" sh run.sh --skip-build
```

`sh run.sh` builds and measures in one command. `--skip-build` trusts the existing
binaries. The default `BIN_DIR` is `${TMPDIR:-/tmp}/sched-bench-$(id -u)`. `OUT`
is replaced at the start of measurement. `ONLY` defaults to the eleven local
workloads; supply `id=arg` for a variant. `THREADS` accepts positive widths,
`auto` or `0`. Both selectors accept comma or space separators.

```sh
ONLY='s2=unbal:24,s2=fan4:8,s4=pipe:4' THREADS=4,8 sh run.sh --skip-build
ONLY='s1=16,s1=64,s1=128,s1=256,s1=512' THREADS=auto sh run.sh --skip-build
ulimit -Sn 32768
ONLY='r1=1024:4,r1=4096:2,r1=10000:1' sh run.sh --skip-build
```

## Individual builds

These are the Linux x86-64-v3 commands. Use an absolute path or a command on
`PATH` for each compiler. `BLOOD_WRAP` is an optional whitespace-separated
command prefix. `BLOOD_DB` selects a dedicated store; otherwise the build uses
a disposable store in the staging directory.

```sh
export LC_ALL=C GOAMD64=v3 GODEBUG=cpu.avx512=off
stage=$(mktemp -d "$BIN_DIR/run.XXXXXXXX")
mkdir "$stage/blood"
cp blood/*.blood "$stage/blood/"
(
  cd "$stage/blood"
  export BLOOD_CPU=x86-64-v3 BLOOD_DB=${BLOOD_DB:-$stage/db}
  set -f
  set -- ${BLOOD_WRAP:-} "$BLOOD"
  "$@" build --release bench.sched.main -o "$BIN_DIR/sched-bench-blood"
)
rm -rf "$stage"

"$CC" -std=c11 -D_GNU_SOURCE -O3 -march=x86-64-v3 -pthread \
  c/common.c c/main.c c/workloads_r.c c/workloads_s.c -o "$BIN_DIR/sched-bench-c"
"$CC" -std=c11 -D_GNU_SOURCE -O2 -fPIC -shared c/thread_count.c \
  -o "$BIN_DIR/thread_count.so" -ldl -pthread

(cd go && "$GO" build -trimpath -buildvcs=false -o "$BIN_DIR/sched-bench-go" .)
(
  cd rust
  unset CARGO_ENCODED_RUSTFLAGS
  export CARGO_TARGET_DIR="$BIN_DIR/target" RUSTFLAGS="-C target-cpu=x86-64-v3"
  "$CARGO" build --release --locked
  cp "$CARGO_TARGET_DIR/release/scheduler-bench" "$BIN_DIR/sched-bench-rust"
)
```

On Apple Silicon the runner sets `BLOOD_CPU=native`, `-mcpu=native` for C and
`-C target-cpu=native` for Rust, leaves Go at its architecture default and skips
the Linux interposer. Use a clean environment without extra profile, allocator
or compiler overrides. Keep architecture-specific results separate.

```sh
BLOOD_THREADS=8 "$BIN_DIR/sched-bench-blood" s2 8 bal:24
"$BIN_DIR/sched-bench-c" s2 8 bal:24
GOMAXPROCS=8 "$BIN_DIR/sched-bench-go" s2 8 bal:24
"$BIN_DIR/sched-bench-rust" s2 8 bal:24
# Linux, untimed. The interposer writes THREADS to stderr.
LD_PRELOAD="$BIN_DIR/thread_count.so" "$BIN_DIR/sched-bench-c" s2 8 bal:24
```

The runner verifies all four drivers, runs the deterministic Blood rows again
with `BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1`, then rotates the first driver by
one each round, including warmups. Every timed invocation writes one JSONL
record with `round`, `slot`, `requested`, `pthreads`, `windows` and the
`RESULT` fields. A digest or operation-count mismatch exits 1. A timeout or
unavailable row exits 3; partial files are incomplete. The summary shows
medians of elapsed time, per-run throughput and per-run p99. See
[WORKLOADS.md](WORKLOADS.md) for units and comparison limits.

## Linux cgroup v2

Build first. Use Bash 4+, GNU `timeout`, a running systemd user manager and
delegated `cpu`, `cpuset`, `pids` and `memory` controllers for the selected
tests. `t6` needs `memory.peak`. Run as the same user who owns the manager.

```sh
OUT="$BIN_DIR/cgroup.jsonl" bash run-cgroup-matrix.sh
ONLY=t1,t3 QUICK=1 RUNTIMES=blood,go OUT="$BIN_DIR/quick.jsonl" bash run-cgroup-matrix.sh
ONLY=t7 RUNTIMES=blood OUT="$BIN_DIR/d3.jsonl" bash run-cgroup-matrix.sh
ONLY=r1 OUT="$BIN_DIR/readiness.jsonl" bash run-cgroup-matrix.sh
```

Defaults are `ONLY=t1,t2,t3,t4,t5,t6`, `RUNTIMES=blood,c,go,rust` and
`OUT=$BIN_DIR/cgroup.jsonl`. `t4` always needs the C executable. `QUICK=1`
shortens `t1` and the changing-quota part of `t3`. `t7` runs its own controls.
`ONLY=r1` raises the soft file limit to 32768 and runs the larger readiness
rows in fresh scopes. Exit 1 flags a failed row or gate, 2 a setup problem,
and 3 an incomplete gate.

## Optional pinned evaluation (`w1..w16`)

Requires access to [anomalyco/blood](https://github.com/anomalyco/blood/tree/21cb22747dc430b7e3b1e6e494995be96a04a7bf/bench/scheduler-eval).
Use a clean checkout at this exact revision. The upstream runner finds `go`,
`rustc` and `cargo` on `PATH`.

```sh
pin=21cb22747dc430b7e3b1e6e494995be96a04a7bf
export BLOOD_SRC="$BIN_DIR/blood"
git clone --filter=blob:none --no-checkout https://github.com/anomalyco/blood.git "$BLOOD_SRC"
git -C "$BLOOD_SRC" checkout --detach "$pin"
sh run.sh --skip-build --eval-wrapper
```

`--eval-wrapper` adds the evaluation after the local rows. The pinned runner
owns `w1..w8`; its `--only` stops at `w8`. It can return 3 for a partial run.
The wrapper then runs `w9..w16` once each via the built binaries, with a
30-second watchdog per process, and compares completed digests. The upstream
tables and direct `RESULT` lines stay separate from the local JSONL.

To invoke the upstream build and matrix independently:

```sh
eval_bin="$BIN_DIR/eval"
sh "$BLOOD_SRC/bench/scheduler-eval/run.sh" --bin-dir "$eval_bin" \
  --runs "${RUNS:-6}" --warmups "${WARMUPS:-1}" --rust rt
# Example direct row; substitute any ID from w9 through w16.
BLOOD_THREADS=8 "$eval_bin/se-blood" w15 pool 8 bitrev
"$eval_bin/se-c" w15 8 bitrev
"$eval_bin/se-go" w15 8 bitrev
"$eval_bin/se-rust" w15 rt 8 bitrev
```
