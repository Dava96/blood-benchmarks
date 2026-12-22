#!/usr/bin/env bash
# Usage: BLOOD_REPO=... BLOOD_BIN=... bash run.sh [receipt.json]
set -euo pipefail
export LC_ALL=C TZ=UTC
export SUITE BLOOD_BIN CC BLOOD_REPO BLOOD_ARCHIVE
SUITE="$(cd "$(dirname "$0")" && pwd)"
export JOBS=${JOBS:-3}
BLOOD_BIN="$(realpath "$(command -v "${BLOOD_BIN:-blood}")")"
if [[ -n ${BLOOD_ARCHIVE:-} ]]; then
    BLOOD_ARCHIVE="$(realpath "$BLOOD_ARCHIVE")"
else
    BLOOD_REPO="$(realpath "${BLOOD_REPO:?set BLOOD_REPO or BLOOD_ARCHIVE}")"
fi
cache=${CACHE:-"$SUITE/out/cache"}
out=${1:-"$SUITE/out/lossless.json"}
mkdir -p "$cache" "$(dirname "$out")"
cache=$(realpath "$cache")
out=$(realpath -m "$out")
if [[ -e $out ]]; then printf 'Refusing to replace %s\n' "$out" >&2; exit 2; fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
python3 -c 'import json,sys,tomllib; json.dump(tomllib.load(sys.stdin.buffer),sys.stdout)' \
    <"$SUITE/bench.toml" >manifest.json
CC="$(jq -er .run.compiler manifest.json)"
command -v "$CC" >/dev/null || { printf 'Missing compiler: %s\n' "$CC" >&2; exit 2; }
cpu=${CPU:-$(jq -er .run.cpu manifest.json)}
[[ $cpu =~ ^(0|[1-9][0-9]*)$ ]] || { printf 'CPU must be a single integer\n' >&2; exit 2; }
unset CFLAGS CXXFLAGS CPPFLAGS ASFLAGS LDFLAGS LDLIBS
unset BLOOD_RT_SCRUB BLOOD_RT_NOCACHE BLOOD_DB BLOOD_DAEMON
taskset -c "$cpu" true
bash "$SUITE/build.sh"

fetch() {
    local url=$1 sha=$2 file=$3 limit=${4:-0}
    local -a range=()
    if (( limit )); then range=(--range "0-$((limit - 1))" --max-filesize "$limit"); fi
    if [[ -e $cache/$sha ]]; then
        cp "$cache/$sha" "$file"
    else
        curl -fsSL --retry 2 --max-time 90 "${range[@]}" "$url" -o "$file"
    fi
    printf '%s  %s\n' "$sha" "$file" | sha256sum --check -
    if [[ ! -e $cache/$sha ]]; then cp "$file" "$cache/$sha"; fi
}

for codec in flac ffv1; do
    fetch "$(jq -er ".$codec.url" manifest.json)" "$(jq -er ".$codec.sha256" manifest.json)" source.tar.xz
    tar xf source.tar.xz
done
bash "$SUITE/rivals.sh" >build.log 2>&1 || { tail -60 build.log >&2; exit 1; }
for binary in toolchain/blood bbench native flac-ref ffv1-ref; do
    objdump -d -M att "$binary" | awk -v bin="$binary" '
        /%zmm/ {n++}
        /^[[:space:]]*[0-9a-f]+:/ {ins++}
        END {print bin, n+0; exit (n > 0 || !ins)}' >>isa ||
        { printf 'AVX-512 register or missing disassembly in %s\n' "$binary" >&2; exit 1; }
done

jq -r '.workload[] | [.name,.codec,.url,.sha256,(.prefix_bytes // 0),.parameters[0:2][]] | @tsv' manifest.json >sources
while read -r name codec url sha count width height; do
    if [[ $codec == flac ]]; then
        fetch "$url" "$sha" "$name.coded"
    else
        fetch "$url" "$sha" "$name.y4m" "$count"
        tail -c "$((width * height * 3 / 2))" "$name.y4m" >"$name.raw"
    fi
done <sources

# Exclude other copies of this suite for the same user during verification and timing.
exec 9>"${XDG_RUNTIME_DIR:-$HOME}/.blood-lossless-$cpu.lock"
flock -n 9 || { printf 'CPU %s is already in use by this suite\n' "$cpu" >&2; exit 1; }
taskset -c "$cpu" bash "$SUITE/compare.sh" check
if [[ ${CHECK_ONLY:-0} == 1 ]]; then exit 0; fi
taskset -c "$cpu" bash "$SUITE/compare.sh" measure
sha256sum native flac-ref ffv1-ref bbench >binaries
driver_sha=$(cd "$SUITE" && sha256sum run.sh build.sh rivals.sh compare.sh bench.toml blood/*.blood c/* | sha256sum)
jq -s --slurpfile plan manifest.json --arg sha "${driver_sha%% *}" \
    --arg cc "$("$CC" --version | sed -n '1p')" --arg libc "$(getconf GNU_LIBC_VERSION)" \
    --argjson cpu "$cpu" --rawfile isa isa --rawfile bins binaries '{
      schema:"lossless.v1", plan:$plan[0], harness_sha256:$sha, cc:$cc, libc:$libc, pinned_cpu:$cpu,
      zmm_references:($isa | split("\n") | map(select(length>0) | split(" ") | {(.[0]):(.[1]|tonumber)}) | add),
      binaries:($bins | split("\n") | map(select(length>0) | split("  ") | {(.[1]):.[0]}) | add),
      scope:"Exploratory shared VM. One pinned thread. Raw driver times, no file I/O. No global load gate.",
      verification:"Exit 0, empty stderr, byte comparison and SHA-256 of every recovered sample. Matched FLAC STREAMINFO and MD5. Identical FFV1 packets, separate configuration hashes; only the four expected SAR 0/0 warnings accepted. Payload, checksum, MD5 or configuration, and truncated trailer controls on inputs and outputs.",
      rows:.}' results/*.json >receipt.json
(set -C; cat receipt.json >"$out")
printf 'Wrote %s\n' "$out"
