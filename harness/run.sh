#!/usr/bin/env sh
# Thin wrapper around bbench enforcing pinned methodology flags.
# Usage: harness/run.sh <out.json> [bbench args...]
# Override the bbench path with BBENCH=/path/to/bbench.
set -eu

if [ "$#" -eq 0 ] || [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
    echo "Usage: harness/run.sh <out.json> [bbench args...]" >&2
    echo "Runs bbench with --hw --max-load 0.5 --lock --json." >&2
    echo "Override the binary with BBENCH=/path/to/bbench." >&2
    exit 2
fi

BBENCH=${BBENCH:-bbench}
if ! command -v "$BBENCH" >/dev/null 2>&1; then
    echo "error: '$BBENCH' not found on PATH." >&2
    echo "hint: install bbench from the anomalyco/blood release tarball (public starting at v0.1.0)," >&2
    echo "      build apps/bbench from anomalyco/blood, or pass BBENCH=/path/to/bbench." >&2
    exit 127
fi

exec "$BBENCH" --hw --max-load 0.5 --lock --json "$@"
