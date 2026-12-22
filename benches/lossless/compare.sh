#!/usr/bin/env bash
# Called by run.sh in a private build directory, pinned to one CPU.
set -euo pipefail

phase=$1
pairs=$(jq -er .run.pairs manifest.json)
warmups=$(jq -er .run.warmup_pairs manifest.json)
(( pairs >= 10 && pairs % 2 == 0 ))
mkdir -p results
digest() { sha256sum "$1" | cut -d' ' -f1; }
quiet() {
    if ! timeout 30s "$@" >ns 2>diagnostics || [[ -s diagnostics ]]; then
        cat diagnostics >&2
        printf 'Failed: %s\n' "$*" >&2
        exit 1
    fi
}

# Compare the properties a raw sample hash cannot distinguish (e.g. rate).
format_ok() {
    local info
    [[ $(od -An -v -tx1 -j26 -N16 "$1" | tr -d '[:space:]') == "$raw_md5" ]]
    info=$(od -An --endian=big -tu8 -j18 -N8 "$1")
    (( ((info >> 44) & 0xfffff) == params[2] &&
       ((info >> 41) & 7) + 1 == params[0] &&
       ((info >> 36) & 31) + 1 == params[1] &&
       (info & 0xfffffffff) * params[0] * (params[1] / 8) == bytes ))
}

# Flip one bit without changing the cached corpus.
flip() {
    local old
    cp "$1" damaged
    old=$(od -An -tu1 -j"$2" -N1 damaged)
    printf '%b' "\\$(printf '%03o' "$((old ^ 1))")" |
        dd of=damaged bs=1 seek="$2" conv=notrunc status=none
}

reject() {
    local what=$1 driver expected status
    shift
    for driver in ./native "$ref"; do
        expected=1
        if [[ $driver == ./native ]]; then expected=4; fi
        rm -f bad.raw
        status=0
        timeout 30s "$driver" "$codec-decode" "$@" >ns 2>diagnostics || status=$?
        if [[ $status != "$expected" || -e bad.raw ]]; then
            printf '%s: %s did not reject %s cleanly (status %s)\n' "$name" "$driver" "$what" "$status" >&2
            cat diagnostics >&2
            exit 1
        fi
    done
}

# Check both decoders on the original stream and each encoder's output.
reject_damage() {
    local stream=$1 size
    shift
    size=$(stat -c %s "$stream")
    flip "$stream" "$((size / 2))"
    reject payload damaged bad.raw "$@"
    flip "$stream" "$((size - 1))"
    reject checksum damaged bad.raw "$@"
    head -c -1 "$stream" >damaged
    reject trailer damaged bad.raw "$@"
    if [[ $codec == flac ]]; then
        flip "$stream" 26
        reject MD5 damaged bad.raw
    else
        flip "$1" 0
        reject configuration "$stream" bad.raw damaged "${params[@]}"
    fi
}

# One fresh process for each warmup and sample. Only the driver times conversion.
# Verify the actual output every time, including the A/A control.
invoke() {
    local driver=$1 input=$coded result=result.bin
    local -a args=("${decode[@]}")
    if [[ $mode == encode ]]; then
        input=$raw
        args=("${encode[@]}")
        if [[ $codec == flac && $driver == "$ref" ]]; then args+=("$level"); fi
    fi
    rm -f result.bin result.cfg result.raw
    quiet /usr/bin/time -q -f %M -o rss "$driver" "$codec-$mode" "$input" result.bin "${args[@]}"
    read -r wall <ns
    read -r peak <rss
    [[ $wall =~ ^[1-9][0-9]*$ && $peak =~ ^[1-9][0-9]*$ ]]
    compressed=$input_size
    if [[ $mode == encode ]]; then
        compressed=$(stat -c %s result.bin)
        local -a read_args=()
        if [[ $codec == ffv1 ]]; then
            local config_hash=$ref_cfg
            if [[ $driver == ./native ]]; then config_hash=$blood_cfg; fi
            [[ $(digest result.cfg) == "$config_hash" ]]
            cmp result.bin "$coded"
            compressed=$((compressed + $(stat -c %s result.cfg)))
            read_args=("${encode[@]}")
        else
            format_ok result.bin
        fi
        if [[ $phase == check ]]; then
            quiet ./native "$codec-decode" result.bin result.raw "${read_args[@]}"
            cmp "$raw" result.raw
            rm result.raw
            reject_damage result.bin "${read_args[@]}"
        fi
        quiet "$ref" "$codec-decode" result.bin result.raw "${read_args[@]}"
        result=result.raw
    fi
    cmp "$raw" "$result"
    hash=$(digest "$result")
    [[ $hash == "$baseline" ]]
}

sample() {
    local label=$1 driver=$2 index=$3 load
    invoke "$driver"
    if (( round < 0 )); then return; fi
    read -r load _ </proc/loadavg
    printf '%s\n' "$load" >>"$log.load"
    printf '{"name":"%s","round":%d,"seq":%d,"predecessor":%s,"wall_ns":%s,"digest":"%s","peak_rss_bytes":%d,"stdout_bytes":%s,"bytes":%s,"coded_bytes":%s,"exit_code":0}\n' \
        "$label" "$round" "$seq" "$prev" "$wall" "$hash" "$((peak * 1024))" "$bytes" "$bytes" "$compressed" >>"$log.jsonl"
    seq=$((seq + 1))
    prev=$index
}

measure() {
    local log=$1 challenger=$2 candidate=$3 round seq=0 prev=null
    : >"$log.jsonl"
    : >"$log.load"
    for ((round=-warmups; round<pairs; round++)); do
        if (( round % 2 == 0 )); then
            sample reference "$ref" 0
            sample "$challenger" "$candidate" 1
        else
            sample "$challenger" "$candidate" 1
            sample reference "$ref" 0
        fi
    done
    ./bbench --ingest-jsonl "$log.jsonl" --verify --verify-hash sha256 \
        --name reference --name "$challenger" --forbid-avx512 --no-isa-deps \
        --bin "$ref" --bin "$candidate" --tier idiomatic-safe --cpu-target x86-64-v3 \
        --caveat "Exploratory shared VM. ABBA driver times exclude file I/O. RSS covers the whole process." \
        --caveat "FFV1: identical packets, separate configuration hashes; RFC 9043 SAR 0/0 checked on each slice." \
        --caveat "Fresh buffers. Blood uses its default allocator, C uses glibc and the codec libraries." \
        --caveat "Parity hashes the recovered PCM or YUV. Encoded sizes can differ. See control and workload details." \
        --json "$log.json" >"$log.txt"
    jq -e --argjson n "$pairs" --arg sha "$baseline" --arg label "$challenger" '
        .parity_checked and .parity_ok and ([.results[].name] == ["reference", $label]) and
        all(.results[]; (.samples | length == $n) and (.disqualified == false) and
            .parity.digest == $sha and .coded_bytes > 0)' "$log.json" >/dev/null
}

compare() {
    local mode=$1 level=${2:-} label="$name-$1${2:+-level$2}"
    printf '%s: %s\n' "$phase" "$label"
    if [[ $phase == check ]]; then
        invoke "$ref"
        invoke ./native
        return
    fi
    measure control repeat "$ref"
    measure paired blood ./native
    jq -n --arg input "$name" --arg action "$mode" --arg level "$level" \
        --slurpfile aa control.json --slurpfile ab paired.json \
        --slurpfile aa_load control.load --slurpfile ab_load paired.load \
        '{input:$input, action:$action, level:(if $level == "" then null else ($level | tonumber) end),
          control_load_1m:$aa_load, paired_load_1m:$ab_load, control:$aa[0], paired:$ab[0]}' \
        >"results/$label.json"
}

run_case() {
    local name=$1 codec=$2 baseline=$3 raw_md5 ref_cfg blood_cfg
    shift 3
    local raw="$name.raw" coded="$name.coded" ref="./$codec-ref" bytes input_size
    local -a params=("$@") encode=("$@") decode=()
    if [[ $codec == flac ]]; then
        if [[ $phase == check ]]; then quiet "$ref" flac-decode "$coded" "$raw"; fi
        raw_md5=$(md5sum "$raw" | cut -d' ' -f1)
    else
        ref_cfg=$(jq -er .ffv1.configuration_sha256 manifest.json)
        blood_cfg=$(jq -er .ffv1.blood_configuration_sha256 manifest.json)
        encode=(result.cfg "$@")
        decode=("$name.cfg" "$@")
        if [[ $phase == check ]]; then
            quiet "$ref" ffv1-encode "$raw" "$coded" "${decode[@]}"
            [[ $(digest "$name.cfg") == "$ref_cfg" ]]
            [[ $(digest "$coded") == "$(jq -er --arg n "$name" '.workload[] | select(.name==$n).packet_sha256' manifest.json)" ]]
        fi
    fi
    [[ $(digest "$raw") == "$baseline" ]]
    bytes=$(stat -c %s "$raw")
    input_size=$(stat -c %s "$coded")
    if [[ $codec == flac ]]; then
        format_ok "$coded"
    else
        input_size=$((input_size + $(stat -c %s "$name.cfg")))
    fi
    if [[ $phase == check ]]; then reject_damage "$coded" "${decode[@]}"; fi
    compare decode
    if [[ $codec == flac ]]; then
        for preset in $(jq -r '.flac.levels[]' manifest.json); do compare encode "$preset"; done
    else
        compare encode
    fi
}

jq -r '.workload[] | [.name, .codec, .raw_sha256, .parameters[]] | @tsv' manifest.json >cases
while read -ra fields; do run_case "${fields[@]}"; done <cases
