#!/bin/sh
# Thin POSIX wrapper for suite: compile-scale.
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
export BLOOD_CPU=${BLOOD_CPU:-x86-64-v3}
exec python3 "$DIR/run_matrix.py" "$@"
