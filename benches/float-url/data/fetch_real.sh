#!/bin/sh
# Fetch Daniel Lemire's real-world float-parsing corpora (canada.txt, mesh.txt)
# from simple_fastfloat_benchmark (verified at commit deba245c2bdbb5010b5e672b36cc9373aecc6c1e)
# and verify pinned SHA-256 digests.
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT_DIR=${1:-"$DIR/generated"}
BASE_URL="https://raw.githubusercontent.com/lemire/simple_fastfloat_benchmark/deba245c2bdbb5010b5e672b36cc9373aecc6c1e/data"

mkdir -p "$OUT_DIR"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

fetch_pinned() {
    name="$1"
    want="$2"
    dest="$OUT_DIR/$name"
    if [ ! -f "$dest" ]; then
        curl -fsSL "$BASE_URL/$name" -o "$dest"
    fi
    got=$(sha256_file "$dest")
    if [ "$got" != "$want" ]; then
        rm -f "$dest"
        echo "error: SHA-256 mismatch for $name (got $got, want $want)" >&2
        exit 1
    fi
    echo "ok $dest ($got)"
}

fetch_pinned "canada.txt" "157834558e841b454a507d76f1744136afb192db4006a532205bb5defcbe93a0"
fetch_pinned "mesh.txt"   "8d2adfc655583b7259c18de73f9b0833cdec9fa60b369208e4e0fd034797d341"
