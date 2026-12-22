#!/bin/sh
# Reproducible POSIX sh wrapper for suite: cli-suite (pinned to anomalyco/blood).
# Invokes `blood-dev bench-cli-suite` across up to 10 zero-unsafe Blood CLI tools
# (bgrep, bfd, bjq, bawk, bdiff, bwc, bsed, bsort, bdu, bhash) vs system rivals,
# building `blood-dev` from `apps/bdev` if absent.
#
# Environment knobs:
#   BLOOD_SRC=/path/to/blood   (optional local checkout; otherwise clones BLOOD_REPO)
#   BLOOD=blood                        (path to Blood 0.0.16 compiler binary)
#   BLOOD_DEV=blood-dev                (path to blood-dev binary; built from apps/bdev if absent)
#   BLOOD_CPU=x86-64-v3                (target CPU for Blood builds)
#   BLOOD_JOBS=3                       (parallel Blood compiler jobs)
#   PIN_CPU=2                          (CPU list for --pin-core via taskset; empty disables)
#   RUNS=10                            (timed ABBA runs per workload; bbench needs >= 6)
#   TOOL=all                           (tool lane or 'all')
#   OUT=benches/cli-suite/out/cli-suite.json  (output JSON path, or '-' for stdout)
#
# Methodology notes (when running supplemental bbench commands directly):
#   - Pass `--output pipe` instead of redirecting stdout to /dev/null when timing
#     GNU `grep -c` (it short-circuits scanning when stdout is /dev/null); pin the
#     child with `taskset` and leave `bbench` unpinned so pipe draining does not contend.
#   - `rg --sort path` disables ripgrep's parallel directory walk; for matched
#     concurrency compare `-j1` vs `-j1` (1T) or omit `--sort path` with `--verify-sort` (MT).
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CALL_PWD=$(pwd)

BLOOD_REPO="${BLOOD_REPO:-https://github.com/anomalyco/blood.git}"
BLOOD_COMMIT="bcacd7b04e26af0800db9f49193a6f3a68c6b8b5"

BLOOD=${BLOOD:-blood}
BLOOD_DEV=${BLOOD_DEV:-blood-dev}
PIN_CPU=${PIN_CPU-2}
RUNS=${RUNS:-10}
TOOL=${TOOL:-all}
OUT=${OUT:-"$DIR/out/cli-suite.json"}

export LC_ALL=C
export BLOOD_CPU=${BLOOD_CPU:-x86-64-v3}
export BLOOD_JOBS=${BLOOD_JOBS:-3}
export BLOOD_STD_STORE=${BLOOD_STD_STORE:-0}

OUT_DIR=${OUT_DIR:-"$DIR/out"}
BIN_DIR="$OUT_DIR/bin"
GEN_DIR=${GEN_DIR:-"$DIR/data/generated"}
DB_DIR=${DB_DIR:-"$DIR/.blood-db-cli-suite"}

abs_path() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *) printf '%s/%s\n' "$CALL_PWD" "$1" ;;
    esac
}

resolve_cmd() {
    case "$1" in
        */*)
            p=$(abs_path "$1")
            if [ -x "$p" ] && [ ! -d "$p" ]; then
                printf '%s\n' "$p"
                return 0
            fi
            return 1
            ;;
        *)
            command -v "$1" 2>/dev/null || return 1
            ;;
    esac
}

BLOOD_BIN=$(resolve_cmd "$BLOOD") || {
    echo "error: Blood compiler not found or not executable: $BLOOD" >&2
    exit 2
}

if [ "$OUT" = "-" ]; then
    OUT_ABS="-"
else
    OUT_ABS=$(abs_path "$OUT")
    mkdir -p "$(dirname -- "$OUT_ABS")"
fi

mkdir -p "$BIN_DIR" "$GEN_DIR"

echo "==> [1/3] Locating $BLOOD_REPO @ $BLOOD_COMMIT" >&2
CLONED=0
if [ -n "${BLOOD_SRC:-}" ]; then
    SRC_ROOT=$(abs_path "$BLOOD_SRC")
    if [ ! -d "$SRC_ROOT" ]; then
        echo "error: BLOOD_SRC does not exist: $SRC_ROOT" >&2
        exit 2
    fi
    if [ "${ALLOW_UNPINNED_SRC:-0}" != "1" ]; then
        if [ -d "$SRC_ROOT/.git" ] || [ -f "$SRC_ROOT/.git" ]; then
            ACTUAL_COMMIT=$(git -C "$SRC_ROOT" rev-parse HEAD 2>/dev/null || true)
            if [ "$ACTUAL_COMMIT" != "$BLOOD_COMMIT" ]; then
                echo "error: BLOOD_SRC HEAD ($ACTUAL_COMMIT) != pinned $BLOOD_COMMIT (set ALLOW_UNPINNED_SRC=1 to override)" >&2
                exit 2
            fi
            if [ -n "$(git -C "$SRC_ROOT" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
                echo "error: BLOOD_SRC has uncommitted tracked changes (set ALLOW_UNPINNED_SRC=1 to override)" >&2
                exit 2
            fi
        else
            echo "error: BLOOD_SRC is not a git checkout; cannot verify pinned $BLOOD_COMMIT (set ALLOW_UNPINNED_SRC=1 to override)" >&2
            exit 2
        fi
    fi
else
    SRC_ROOT="$GEN_DIR/blood"
    CLONED=1
    if [ ! -d "$SRC_ROOT/.git" ]; then
        git clone --filter=blob:none --no-checkout "$BLOOD_REPO" "$SRC_ROOT" >&2
    fi
    git -C "$SRC_ROOT" fetch --depth 1 origin "$BLOOD_COMMIT" >/dev/null 2>&1 || true
    git -C "$SRC_ROOT" checkout --detach "$BLOOD_COMMIT" >&2
fi
SRC_ROOT=$(CDPATH= cd -- "$SRC_ROOT" && pwd)

echo "==> [2/3] Ensuring blood-dev binary" >&2
if BLOOD_DEV_BIN=$(resolve_cmd "$BLOOD_DEV"); then
    echo "    using existing blood-dev: $BLOOD_DEV_BIN" >&2
else
    BLOOD_DEV_BIN="$BIN_DIR/blood-dev"
    if [ ! -x "$BLOOD_DEV_BIN" ]; then
        BDEV_WS="$GEN_DIR/bdev-ws"
        BDEV_DB="${DB_DIR}-bdev"
        rm -rf "$BDEV_WS" "$BDEV_DB"
        mkdir -p "$BDEV_WS/pkg" "$BDEV_WS/apps"
        cp -R "$SRC_ROOT/std" "$BDEV_WS/std"
        cp -R "$SRC_ROOT/pkg/binfmt" "$BDEV_WS/pkg/binfmt"
        cp -R "$SRC_ROOT/pkg/tar" "$BDEV_WS/pkg/tar"
        cp -R "$SRC_ROOT/pkg/verify" "$BDEV_WS/pkg/verify"
        cp -R "$SRC_ROOT/apps/bdev" "$BDEV_WS/apps/bdev"
        printf 'Workspace {\n    members: ["std", "pkg/binfmt", "pkg/tar", "pkg/verify", "apps/bdev"]\n}\n' > "$BDEV_WS/workspace.blood"
        echo "    building apps/bdev -> $BLOOD_DEV_BIN" >&2
        (
            cd "$BDEV_WS"
            "$BLOOD_BIN" --db "$BDEV_DB" load --stage-only . >&2
            "$BLOOD_BIN" --db "$BDEV_DB" build bdev.main -o "$BLOOD_DEV_BIN" >&2
        )
        chmod +x "$BLOOD_DEV_BIN"
    else
        echo "    using cached blood-dev: $BLOOD_DEV_BIN" >&2
    fi
fi

# On a fresh clone with no .blood store yet, stage the workspace once so
# bench-cli-suite can build apps/bbench and the requested CLI tools without
# checking unrelated repository files.
if [ "$CLONED" -eq 1 ] && [ ! -d "$SRC_ROOT/.blood" ]; then
    echo "    staging fresh checkout store" >&2
    (cd "$SRC_ROOT" && "$BLOOD_BIN" load --stage-only . >&2)
fi

echo "==> [3/3] Running blood-dev bench-cli-suite (tool=$TOOL, runs=$RUNS, out=$OUT_ABS)" >&2
if [ -n "$PIN_CPU" ]; then
    if command -v taskset >/dev/null 2>&1; then
        set -- --tool "$TOOL" --runs "$RUNS" --out "$OUT_ABS" --pin-core "$PIN_CPU" "$@"
    else
        echo "warning: taskset not found; running without --pin-core $PIN_CPU (set PIN_CPU='' to silence)" >&2
        set -- --tool "$TOOL" --runs "$RUNS" --out "$OUT_ABS" "$@"
    fi
else
    set -- --tool "$TOOL" --runs "$RUNS" --out "$OUT_ABS" "$@"
fi

cd "$SRC_ROOT"
exec env BLOOD="$BLOOD_BIN" "$BLOOD_DEV_BIN" bench-cli-suite "$@"
