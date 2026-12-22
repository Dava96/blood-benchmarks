#!/bin/sh
# Reproducible POSIX sh wrapper for suite: blood-test (pinned to anomalyco/blood).
# Delegates to `bench/blood-test/run.sh` in anomalyco/blood without vendoring
# upstream .blood sources or the runner script.
#
# Environment knobs:
#   BLOOD_SRC=/path/to/blood   (optional local checkout; otherwise clones BLOOD_REPO)
#   BLOOD=blood                        (path to Blood 0.0.16 compiler binary)
#   ALLOW_UNPINNED_SRC=0               (set 1 to skip HEAD/clean-tree/SHA-256 verification)
#   RIVALS=0                           (set 1 to pass --rivals)
#   PROFILE=                           (optional: quick | default | full)
#   RUNS=                              (optional: timed repeats per case; upstream default 3)
#   OUT=benches/blood-test/out/blood-test.json  (output JSON path, or '-' for stdout)
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CALL_PWD=$(pwd)

BLOOD_REPO="${BLOOD_REPO:-https://github.com/anomalyco/blood.git}"
BLOOD_COMMIT="bcacd7b04e26af0800db9f49193a6f3a68c6b8b5"
RUNNER_SHA256="b292ee18f27b5e346038bbbcb0a84d0169653ccb37ca6b5e917c2f8f780fae23"

BLOOD=${BLOOD:-blood}
ALLOW_UNPINNED_SRC=${ALLOW_UNPINNED_SRC:-0}
RIVALS=${RIVALS:-0}
PROFILE=${PROFILE:-}
RUNS=${RUNS:-}
OUT=${OUT:-"$DIR/out/blood-test.json"}

GEN_DIR=${GEN_DIR:-"$DIR/data/generated"}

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

file_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        echo "error: neither sha256sum nor shasum found" >&2
        exit 2
    fi
}

case "$RIVALS" in
    0 | 1) ;;
    *)
        echo "error: RIVALS must be 0 or 1 (got: $RIVALS)" >&2
        exit 2
        ;;
esac

INFO_ONLY=0
for arg in "$@"; do
    case "$arg" in
        -h | --help | --list) INFO_ONLY=1 ;;
    esac
done

echo "==> [1/2] Locating $BLOOD_REPO @ $BLOOD_COMMIT" >&2
if [ -n "${BLOOD_SRC:-}" ]; then
    SRC_ROOT=$(abs_path "$BLOOD_SRC")
    if [ ! -d "$SRC_ROOT" ]; then
        echo "error: BLOOD_SRC does not exist: $SRC_ROOT" >&2
        exit 2
    fi
    if [ "$ALLOW_UNPINNED_SRC" != "1" ]; then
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
    mkdir -p "$GEN_DIR"
    SRC_ROOT="$GEN_DIR/blood"
    if [ ! -d "$SRC_ROOT/.git" ]; then
        git clone --filter=blob:none --no-checkout "$BLOOD_REPO" "$SRC_ROOT" >&2
    fi
    git -C "$SRC_ROOT" fetch --depth 1 origin "$BLOOD_COMMIT" >/dev/null 2>&1 || true
    git -C "$SRC_ROOT" checkout --detach "$BLOOD_COMMIT" >&2
fi
SRC_ROOT=$(CDPATH= cd -- "$SRC_ROOT" && pwd)

RUNNER="$SRC_ROOT/bench/blood-test/run.sh"
if [ ! -f "$RUNNER" ]; then
    echo "error: missing upstream runner: $RUNNER" >&2
    exit 2
fi

if [ "$ALLOW_UNPINNED_SRC" != "1" ]; then
    got_sha=$(file_sha256 "$RUNNER")
    if [ "$got_sha" != "$RUNNER_SHA256" ]; then
        echo "error: bench/blood-test/run.sh SHA-256 mismatch: got $got_sha, expected $RUNNER_SHA256" >&2
        exit 1
    fi
fi

# Note: do not force LC_ALL=C globally; upstream preserves UTF-8 LC_CTYPE for
# UTF-8 tests (such as apps/bwc -m) and scopes LC_ALL=C to awk/sort calls.
if [ "$INFO_ONLY" -eq 0 ]; then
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

    # Prepend env-derived flags so explicit CLI arguments passed in "$@" take precedence.
    set -- --out "$OUT_ABS" "$@"
    if [ "$RIVALS" -eq 1 ]; then
        set -- --rivals "$@"
    fi
    if [ -n "$RUNS" ]; then
        set -- --runs "$RUNS" "$@"
    fi
    if [ -n "$PROFILE" ]; then
        set -- --profile "$PROFILE" "$@"
    fi
    set -- --blood "$BLOOD_BIN" "$@"
fi

echo "==> [2/2] Running $RUNNER" >&2
exec sh "$RUNNER" "$@"