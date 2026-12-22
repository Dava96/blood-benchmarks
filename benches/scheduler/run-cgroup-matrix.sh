#!/usr/bin/env bash
# Linux cgroup v2. Build first with sh run.sh --build-only, outside every scope.
set -euo pipefail
export LC_ALL=C
if [[ $(uname -m) == x86_64 ]]; then export GODEBUG=cpu.avx512=off; fi
unset BLOOD_THREADS GOMAXPROCS RAYON_NUM_THREADS LD_PRELOAD BLOOD_RT_SCRUB BLOOD_RT_NOCACHE

fail() { printf 'run-cgroup-matrix.sh: %s\n' "$*" >&2; exit 2; }

# Keep a shell in the scope until the final counter reads. A collected transient
# scope can disappear before systemd-run returns to the parent.
inside() {
    local dir=$1 exe=$2 work=$3 threads=$4 arg=$5 mode=$6
    local cg path key value quota period rc=0 limit=30s
    while IFS=: read -r key value path; do
        if [[ $key == 0 && -z $value ]]; then cg=/sys/fs/cgroup$path; break; fi
    done </proc/self/cgroup
    [[ -r ${cg:?}/cpu.stat ]] || fail 'cannot read scope cpu.stat'
    if [[ $threads != auto ]]; then export BLOOD_THREADS=$threads GOMAXPROCS=$threads; fi
    shift 6
    for prop in "$@"; do
        value=${prop#*=}
        case $prop in
            CPUQuota=*)
                read -r quota period <"$cg/cpu.max"
                [[ $quota != max ]] && (( quota * 100 == ${value%\%} * period )) || fail 'CPUQuota was not applied'
                ;;
            TasksMax=*) [[ $(<"$cg/pids.max") == "$value" ]] || fail 'TasksMax was not applied'; limit=10s ;;
            MemoryHigh=*) [[ $(<"$cg/memory.high") == 67108864 ]] || fail 'MemoryHigh was not applied' ;;
            MemoryMax=*) [[ $(<"$cg/memory.max") == 134217728 ]] || fail 'MemoryMax was not applied' ;;
            AllowedCPUs=*) [[ $(<"$cg/cpuset.cpus.effective") == "$value" ]] || fail 'AllowedCPUs was not applied' ;;
        esac
    done

    printf '%s\n' "$(<"$cg/cpu.stat")" >"$dir/before"
    if [[ $mode == step || $mode == neighbor ]]; then printf 'ready\n' >"$dir/start"; fi
    timeout -k 1s "$limit" "$exe" "$work" "$threads" "$arg" >"$dir/result" 2>"$dir/error" || rc=$?
    printf '%s\n' "$(<"$cg/cpu.stat")" >"$dir/after"
    if [[ $mode == pressure ]]; then
        [[ -r $cg/memory.peak && -r $cg/memory.current && -r $cg/memory.events ]] || fail 'need memory.peak, memory.current and memory.events'
        printf '%s %s\n' "$(<"$cg/memory.peak")" "$(<"$cg/memory.current")" >"$dir/memory"
        printf '%s\n' "$(<"$cg/memory.events")" >"$dir/events"
    elif [[ $mode == pids ]]; then
        printf '%s\n' "$(<"$cg/pids.events")" >"$dir/events"
    fi
    printf '%s\n' "$rc" >"$dir/rc"
}

if [[ ${1:-} == --inside ]]; then shift; inside "$@"; exit; fi
[[ $(uname -s) == Linux && -f /sys/fs/cgroup/cgroup.controllers ]] || fail 'Linux with a unified cgroup v2 hierarchy is required'
for cmd in systemd-run systemctl jq timeout; do command -v "$cmd" >/dev/null || fail "missing $cmd"; done
here=$(cd -P "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BIN_DIR=${BIN_DIR:-${TMPDIR:-/tmp}/sched-bench-$(id -u)}
[[ -d $BIN_DIR ]] || fail 'build the scheduler binaries first'
BIN_DIR=$(cd -P "$BIN_DIR" && pwd)
OUT=${OUT:-$BIN_DIR/cgroup.jsonl}
ONLY=${ONLY:-t1,t2,t3,t4,t5,t6}
RUNTIMES=${RUNTIMES:-blood,c,go,rust}
QUICK=${QUICK:-0}
[[ $QUICK == 0 || $QUICK == 1 ]] || fail 'QUICK must be 0 or 1'
read -ra tests <<<"${ONLY//,/ }"
read -ra runtimes <<<"${RUNTIMES//,/ }"
(( ${#tests[@]} && ${#runtimes[@]} )) || fail 'empty selection'
require() {
    local file=/sys/fs/cgroup/user.slice/user-$(id -u).slice/user@$(id -u).service/cgroup.controllers
    grep -qw "$1" /sys/fs/cgroup/cgroup.controllers || fail "missing $1 controller"
    if [[ -r $file ]]; then grep -qw "$1" "$file" || fail "user manager needs $1 delegation"; fi
}
for test in "${tests[@]}"; do
    case "$test" in
        t1|t1_quota_sweep|t2|t2_fractional_pacing|t3|t3_step_change_quota|t7|t7_d3_gate) require cpu ;;
        t4|t4_noisy_neighbor) require cpuset; [[ -x $BIN_DIR/sched-bench-c ]] || fail 't4 needs sched-bench-c' ;;
        t5|t5_pids_max_headroom) require pids ;;
        t6|t6_mem_pressure_trim) require memory ;;
        r1) ulimit -Sn 32768 || fail 'r1 needs a file limit of 32768' ;;
        *) fail 'ONLY accepts t1..t7 or r1' ;;
    esac
done
for rt in "${runtimes[@]}"; do
    case $rt in blood|c|go|rust) ;; *) fail 'RUNTIMES accepts blood,c,go,rust' ;; esac
    [[ -x $BIN_DIR/sched-bench-$rt ]] || fail "missing sched-bench-$rt"
done

tmp=$(mktemp -d "$BIN_DIR/matrix.XXXXXXXX")
scope=(systemd-run --user --scope --quiet --collect)
live=
enemy=
cleanup() {
    if [[ -n $enemy ]]; then systemctl --user stop "$enemy" 2>/dev/null || :; fi
    if [[ -n $live ]]; then systemctl --user stop "$live" 2>/dev/null || :; fi
    rm -rf "$tmp"
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP
mkdir -p "$(dirname "$OUT")"
: >"$OUT"
mkfifo "$tmp/start"
exec 3<>"$tmp/start"
serial=0
outcome=0
declare -A sums=()

# Time the changes from the scope's ready signal, after systemd has applied the
# initial properties. In quick mode the five-second run ends in the third step.
step_quota() {
    local unit=$1 q
    local changes=(100 300 50 400)
    if (( QUICK )); then changes=(100 300); fi
    for q in "${changes[@]}"; do
        sleep 2
        systemctl --user set-property --runtime "$unit" "CPUQuota=$q%"
        printf '%s\n' "$q" >>"$tmp/changes"
    done
}

noisy_neighbor() {
    enemy=sched-enemy-$$.scope
    "${scope[@]}" --unit="$enemy" -p "AllowedCPUs=$cpus" -- bash -eu -c '
        timeout -k 1s 5s "$1" steady auto 2000:4
        sleep 2
        timeout -k 1s 5s "$1" steady auto 2000:4
    ' bash "$BIN_DIR/sched-bench-c" >"$tmp/enemy"
    enemy=
}

# Convert only known metrics. Raw stderr, process names and scope paths stay out
# of the report. Both snapshots are from the measured scope, never its parent.
record() {
    local rc mode=$1 status=OK result='{}' peak=null current=null sum
    rc=$(<"$tmp/rc")
    if (( rc == 0 )); then
        if ! result=$(sh "$here/run.sh" --parse-result "$rt" "$workload" "$arg" "$threads" <"$tmp/result"); then
            status=INVALID
            result='{}'
        elif [[ $workload != steady ]]; then
            sum=$(jq -r .checksum <<<"$result")
            if [[ ${sums[$workload:$arg]:-$sum} != "$sum" ]]; then status=MISMATCH; fi
            sums[$workload:$arg]=${sums[$workload:$arg]:-$sum}
        fi
    elif [[ $mode == pressure ]] && grep -Eq '^oom_kill [1-9][0-9]*$' "$tmp/events"; then
        status=OOM
    elif (( rc == 124 || rc == 137 )) || grep -q 'status=TIMEOUT' "$tmp/result" "$tmp/error"; then
        status=TIMEOUT
    elif [[ $mode == pids && ( $rc == 3 || $rc == 4 ) ]] && grep -Eq '^max [1-9][0-9]*$' "$tmp/events"; then
        status=LIMIT
    else
        status=ERROR
    fi
    if [[ $mode == pressure ]]; then read -r peak current <"$tmp/memory"; fi
    jq -nc --arg test "$test_id" --arg driver "$rt" --arg name "$label" --arg mode "$mode" \
        --arg workload "$workload" --arg input "$arg" --arg requested "$threads" \
        --argjson result "$result" --arg status "$status" --argjson rc "$rc" \
        --rawfile before "$tmp/before" --rawfile after "$tmp/after" --rawfile events "$tmp/events" \
        --argjson peak "$peak" --argjson current "$current" --rawfile steps "$tmp/changes" '
        def counters:
            split("\n") | map(select(length>0) | split(" ") | {key:.[0],value:(.[1]|tonumber)}) | from_entries;
        ($before|counters) as $a | ($after|counters) as $b |
        {test:$test,driver:$driver,case:$name,workload:$workload,arg:$input,requested:$requested,
         status:$status,exit_code:$rc} + $result |
        .cpu_stat = (reduce ["usage_usec","nr_periods","nr_throttled","throttled_usec"][] as $k
            ({}; .[$k] = if $a[$k] != null and $b[$k] != null then $b[$k]-$a[$k] else null end)) |
        .throttle_pct = (.cpu_stat | if .nr_periods > 0 and .nr_throttled != null
            then 100*.nr_throttled/.nr_periods else null end) |
        .ops_per_sec = (if .elapsed_ns > 0 then .ops*1e9/.elapsed_ns else null end) |
        if $mode == "pressure" then .memory = {peak:$peak,current:$current,events:($events|counters)}
        elif $mode == "pids" then .pids_events = ($events|counters)
        elif $mode == "step" then .quota_pct = [400, ($steps|split("\n")[]|select(length>0)|tonumber)] | .interval_s = 2
        else . end |
        if .workload == "steady" and .status == "OK" then
            (.arg|split(":")[0]|tonumber/1000) as $seconds |
            (.windows|map(.width)) as $w |
            .resizes = (if (.windows|map(.sec)) == [range(1;$seconds+1)] and all($w[]; .>0)
                then [range(1;$seconds) as $i | select($w[$i]!=$w[$i-1])] | length
                else null end) |
            if $mode == "control" then
                .status = (if .resizes == null then "INCOMPLETE" elif .resizes <= 2 then "PASS" else "FAIL" end)
            elif $mode == "step" and .resizes == null then .status = "INCOMPLETE"
            else . end
        else . end' >"$tmp/row"
    publish
}

publish() {
    local status
    cat "$tmp/row" >>"$OUT"
    status=$(jq -r .status "$tmp/row")
    case $status in
        OK|PASS|LIMIT) ;;
        INCOMPLETE) if (( outcome == 0 )); then outcome=3; fi ;;
        *) outcome=1 ;;
    esac
    jq -r '
        def fmt: if . == null then "—" else ((.*100|round)/100|tostring) end;
        def us: if . == null then "—" else (./1000|fmt) end;
        (if .memory then "peak/current B: \(.memory.peak)/\(.memory.current); high/oom: \(.memory.events.high)/\(.memory.events.oom)"
         elif .pids_events then "max events: \(.pids_events.max); exit: \(.exit_code)"
         elif .case == "D3" then "usec drop: \(.throttle_drop_pct|fmt)%; vs static-2: \(.static2_pct|fmt)%"
         elif .quota_pct then (.quota_pct|join(" → ")) + "%"
         elif .cpu_stat.throttled_usec != null then "thr: \(.cpu_stat.throttled_usec/1000|fmt) ms"
         else "" end) as $note |
        [.test,.driver,.case,.workload,(.width|fmt),(.ops_per_sec|fmt),(.throttle_pct|fmt),
         ([.p50_ns,.p99_ns,.p999_ns]|map(us)|join("/")),(.resizes|fmt),.status,$note] |
        "| " + join(" | ") + " |"' "$tmp/row"
}

sample() {
    local workload=$1 arg=$2 threads=$3 label=$4 mode=$5 prop pid
    shift 5
    local flags=()
    for prop in "$@"; do flags+=(-p "$prop"); done
    serial=$((serial+1))
    live=sched-row-$$-$serial.scope
    if [[ $mode == step ]]; then live=sched-t3-$$.scope; fi
    : >"$tmp/events"
    : >"$tmp/changes"
    "${scope[@]}" --unit="$live" "${flags[@]}" -- bash "$here/run-cgroup-matrix.sh" \
        --inside "$tmp" "$BIN_DIR/sched-bench-$rt" "$workload" "$threads" "$arg" "$mode" "$@" &
    pid=$!
    if [[ $mode == step || $mode == neighbor ]]; then
        read -rt 10 -u 3 || fail 'scope did not signal readiness'
        if [[ $mode == step ]]; then step_quota "$live"; else noisy_neighbor; fi
    fi
    wait "$pid" || fail "scope failed for $test_id $rt; check user controller delegation"
    live=
    record "$mode"
}

t1_quota_sweep() {
    local q ms=4000
    if (( QUICK )); then ms=2000; fi
    for q in 50 100 150 200 300 400; do sample steady "$ms:4" auto "$q%" quota "CPUQuota=$q%"; done
    sample steady "$ms:4" auto unthrottled quota
}

t2_fractional_pacing() {
    local q
    for q in 50 75 125 150 250; do
        sample r3 4:15000000:16:50 auto "$q%" quota "CPUQuota=$q%"
        sample steady 3000:4 auto "$q%" quota "CPUQuota=$q%"
    done
}

t3_step_change_quota() {
    local ms=10000
    if (( QUICK )); then ms=5000; fi
    sample steady "$ms:4" auto step step CPUQuota=400%
    sample steady 10000:4 auto control-200% control CPUQuota=200%
}

t4_noisy_neighbor() {
    # Prefer 0-1. Use the first two eligible CPUs on hosts with restricted affinity.
    local cpus
    cpus=$(awk '/^Cpus_allowed_list:/ {
        split($2, groups, ","); split(groups[1], a, "-"); split(groups[2], b, "-")
        if (a[2] > a[1]) print a[1] "-" (a[1]+1)
        else if (b[1] != "") print a[1] (b[1]==a[1]+1?"-":",") b[1]
        else print a[1]
    }' /proc/self/status)
    [[ -n $cpus ]] || fail 'empty CPU set'
    sample steady 8000:4 auto "CPUs $cpus" neighbor "AllowedCPUs=$cpus"
}

t5_pids_max_headroom() {
    local max
    for max in 32 64 128 256; do sample s1 256 auto "TasksMax=$max" pids "TasksMax=$max"; done
}

t6_mem_pressure_trim() {
    sample s5 2000:2 auto 64M/128M pressure MemoryHigh=64M MemoryMax=128M
}

t7_d3_gate() {
    : >"$tmp/controls"
    for width in 4 auto 2; do
        sample steady 10000:4 "$width" "200%/$width" quota CPUQuota=200%
        cat "$tmp/row" >>"$tmp/controls"
    done
    jq -sc '
        def fixed($n): .driver != "c" and .status == "OK" and .width == $n and .resizes == 0 and .windows[0].width == $n;
        .[0] as $wide | .[1] as $auto | .[2] as $two |
        {test:"t7", driver:$auto.driver, case:"D3", workload:"steady", resizes:$auto.resizes,
         throttle_drop_pct: (if $wide.status == "OK" and $auto.status == "OK"
            and ($wide.cpu_stat.throttled_usec // 0) > 0 and $auto.cpu_stat.throttled_usec != null
            then 100*(1-($auto.cpu_stat.throttled_usec/$wide.cpu_stat.throttled_usec)) else null end),
         static2_pct: (if ($two|fixed(2)) and $two.ops_per_sec > 0 and $auto.ops_per_sec != null
            then 100*$auto.ops_per_sec/$two.ops_per_sec else null end)} |
        .status = (if $auto.status != "OK" or .resizes == null or .throttle_drop_pct == null or .static2_pct == null
            then "INCOMPLETE"
            elif .throttle_drop_pct >= 50 and .resizes <= 2 and .static2_pct >= 85 then "PASS" else "FAIL" end)
        ' "$tmp/controls" >"$tmp/row"
    publish
}

printf '%s\n' '| Test | Runtime | Case | Work | Width | Ops/s | Throttled % | p50/99/999 µs | Resizes | Status | Details |' \
    '|---|---|---|---|---:|---:|---:|---:|---:|---|---|'
for test in "${tests[@]}"; do
    test_id=${test%%_*}
    for rt in "${runtimes[@]}"; do
        case "$test_id" in
            t1) t1_quota_sweep ;;
            t2) t2_fractional_pacing ;;
            t3) t3_step_change_quota ;;
            t4) t4_noisy_neighbor ;;
            t5) t5_pids_max_headroom ;;
            t6) t6_mem_pressure_trim ;;
            t7) t7_d3_gate ;;
            r1) for arg in 1024:4 4096:2; do sample r1 "$arg" auto "$arg" readiness; done ;;
        esac
    done
done
exit "$outcome"
