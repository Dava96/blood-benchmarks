#!/usr/bin/env bash
# Validate the checked-in trial plan and generated report without downloading the inputs.
set -euo pipefail
export LC_ALL=C
cd "$(dirname "$0")"
for script in *.sh; do bash -n "$script"; done
plan=$(python3 -c 'import json,sys,tomllib; json.dump(tomllib.load(sys.stdin.buffer),sys.stdout)' <bench.toml)
seed=$(jq -er .blood.seed <<<"$plan")
receipt="../../results/$seed/lossless.json"
hash=$(sha256sum run.sh build.sh rivals.sh compare.sh bench.toml blood/*.blood c/* | sha256sum)
jq -e --argjson plan "$plan" --arg sha "${hash%% *}" \
    '.plan == $plan and .harness_sha256 == $sha' "$receipt" >/dev/null ||
    { printf 'The receipt does not match the manifest and drivers\n' >&2; exit 1; }
jq -er -f report.jq "$receipt" | diff -u RESULTS.md -
