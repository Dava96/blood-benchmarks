#!/usr/bin/env bash
# Build libob_buf_sink.so + liborder_book.so + blood_engine.so in an isolated
# staging directory (never writes inside the source tree).
# Usage: ./build.sh <meb_dir> <out_dir> [extra blood build flags...]
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$DIR/.." && pwd)"
MEB_DIR="$(cd "${1:?usage: $0 <meb_dir> <out_dir> [extra blood build flags...]}" && pwd)"
mkdir -p "${2:?usage: $0 <meb_dir> <out_dir> [extra blood build flags...]}"
OUT_DIR="$(cd "$2" && pwd)"
shift 2

BLOOD="${BLOOD:-blood}"
CC="${CC:-clang}"
CPU="${BLOOD_CPU:-x86-64-v3}"
BLOOD_DB="${BLOOD_DB:-$OUT_DIR/db-order-book}"
case "$BLOOD_DB" in
    /*) ;;
    *) BLOOD_DB="$(pwd)/$BLOOD_DB" ;;
esac
rm -rf "$BLOOD_DB"

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/order-book-build.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/core" "$STAGE/pkg/lib"
cp -R "$ROOT/core/." "$STAGE/core/"
cp -R "$DIR/." "$STAGE/pkg/"
printf 'Workspace {\n    members: ["core", "pkg"]\n}\n' > "$STAGE/workspace.blood"

"$CC" -std=c11 -O3 "-march=$CPU" -fPIC -shared -Wall -Wextra -Werror \
    -I "$ROOT/core" -I "$MEB_DIR/api" \
    "$DIR/src/sink.c" \
    -o "$OUT_DIR/libob_buf_sink.so"
cp "$OUT_DIR/libob_buf_sink.so" "$STAGE/pkg/lib/libob_buf_sink.so"

(
    cd "$STAGE"
    BLOOD_CPU="$CPU" "$BLOOD" --db "$BLOOD_DB" build order_book \
        --cdylib --release "$@" \
        --emit-header "$OUT_DIR/order_book.h" \
        -o "$OUT_DIR/liborder_book.so"
)

"$CC" -std=c11 -O3 "-march=$CPU" -fPIC -shared -Wall -Wextra -Werror \
    -I "$ROOT/core" -I "$MEB_DIR/api" -I "$OUT_DIR" \
    "$DIR/src/adapter.c" \
    -L "$OUT_DIR" -Wl,-rpath,'$ORIGIN' -Wl,--no-as-needed -lob_buf_sink -lorder_book \
    -o "$OUT_DIR/blood_engine.so"

echo "built: $OUT_DIR/blood_engine.so + $OUT_DIR/liborder_book.so + $OUT_DIR/libob_buf_sink.so"
