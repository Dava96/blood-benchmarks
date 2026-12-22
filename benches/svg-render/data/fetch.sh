#!/bin/sh
set -eu
OUT_DIR="${1:-benches/svg-render/data/generated}"
mkdir -p "$OUT_DIR"

# Ghostscript Tiger SVG (Wikimedia Commons canonical viewBox="0 0 900 900" version,
# originally distributed with Ghostscript; kept out of git and fetched with SHA-256).
TIGER_URL="https://upload.wikimedia.org/wikipedia/commons/f/fd/Ghostscript_Tiger.svg"
TIGER_SHA="5211e169283f43ab8ad7ea7998d917d5fbb3c568ac85c1a0217e86792822684d"
TIGER_OUT="$OUT_DIR/tiger.svg"

if [ ! -f "$TIGER_OUT" ]; then
  curl -fsSL -A "blood-benchmarks-fetch/1.0" -o "$TIGER_OUT" "$TIGER_URL"
fi

if command -v sha256sum >/dev/null 2>&1; then
  printf '%s  %s\n' "$TIGER_SHA" "$TIGER_OUT" | sha256sum -c -
else
  printf '%s  %s\n' "$TIGER_SHA" "$TIGER_OUT" | shasum -a 256 -c -
fi

# W3C SVGWeb Ghostscript Tiger (inline style="..." variant, extra parser/parity check).
W3C_URL="https://dev.w3.org/SVG/tools/svgweb/samples/svg-files/tiger.svg"
W3C_SHA="e14dab6b4811a6a12abf9aefe69b5e4d5e8af43f9e1cc2dc22416eebf87ed0c7"
W3C_OUT="$OUT_DIR/tiger-style.svg"

if [ ! -f "$W3C_OUT" ]; then
  curl -fsSL -A "blood-benchmarks-fetch/1.0" -o "$W3C_OUT" "$W3C_URL"
fi

if command -v sha256sum >/dev/null 2>&1; then
  printf '%s  %s\n' "$W3C_SHA" "$W3C_OUT" | sha256sum -c -
else
  printf '%s  %s\n' "$W3C_SHA" "$W3C_OUT" | shasum -a 256 -c -
fi

echo "fetched tiger.svg and tiger-style.svg into $OUT_DIR"
