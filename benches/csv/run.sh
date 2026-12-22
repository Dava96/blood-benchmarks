#!/bin/sh
# POSIX sh runner for the CSV Rust rivals suite:
# 1. Builds all Rust CSV variants (thin-LTO glibc for crates/naive/cli; fat-LTO + mimalloc for maxopt/*).
# 2. Generates the 5 x 48 MiB deterministic xorshift64 CSV datasets + edge/rejection fixtures.
# 3. Verifies bit-for-bit checksum parity on edge_cases.csv, all 3 fail-closed limit rejections,
#    streaming CLI count + SHA-256 transform outputs, and every timed workload parse vs sums.tsv.
# 4. Runs ROUNDS (default 5) alternating forward/reverse interleaved rounds (med5 in-process passes
#    after 1 warmup pass) pinned to taskset -c 2 and prints a median-of-ROUNDS table.
#
# Optional Blood comparison:
#   BLOOD_CUR_BIN=/path/to/blood_cur_v3 \
#   BLOOD_PARSE_BIN=/path/to/blood_parse_v3 \
#   BLOOD_FOLD_BIN=/path/to/blood_fold_v3 \
#   BLOOD_BCSV_BIN=/path/to/bcsv_v3 \
#   ./run.sh
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
DATA_DIR=${DATA_DIR:-"$DIR/data"}
BIN_DIR=${BIN_DIR:-"$DIR/target/bench-bin"}
SUMS_FILE="$DIR/sums.tsv"
ROUNDS=${ROUNDS:-5}
WARMUP=${WARMUP:-1}
PASSES=${PASSES:-5}
MODES=${MODES:-"parse fnv sum"}
WORKLOADS=${WORKLOADS:-"plain_ascii mixed_quotes heavy_escapes wide_50col unicode_utf8"}
PIN_CPU=${PIN_CPU:-2}
BENCH_RUSTFLAGS=${RUSTFLAGS:--C target-cpu=x86-64-v3}
SKIP_CLI_BENCH=${SKIP_CLI_BENCH:-0}

run_pinned() {
    if [ "$PIN_CPU" != "off" ] && command -v taskset >/dev/null 2>&1; then
        taskset -c "$PIN_CPU" "$@"
    else
        "$@"
    fi
}

strip_bin() {
    strip --strip-all "$1" 2>/dev/null || strip "$1" 2>/dev/null || true
}

sha256_16() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{ print substr($1, 1, 16) }'
    else
        shasum -a 256 "$1" | awk '{ print substr($1, 1, 16) }'
    fi
}

LOCK_FLAG=""
if [ -f "$DIR/Cargo.lock" ]; then
    LOCK_FLAG="--locked"
fi

echo "==> [1/4] Building CSV rivals (RUSTFLAGS='$BENCH_RUSTFLAGS')..."
(
    cd "$DIR"
    RUSTFLAGS="$BENCH_RUSTFLAGS" cargo build --release $LOCK_FLAG -p csv_crates
    RUSTFLAGS="$BENCH_RUSTFLAGS" cargo build --profile maxopt $LOCK_FLAG -p csv_maxopt
)

mkdir -p "$BIN_DIR"
for b in rust_naive rust_csv rust_csv_core rust_csv_cli; do
    cp "$DIR/target/release/$b" "$BIN_DIR/$b"
    strip_bin "$BIN_DIR/$b"
done
for b in rust_maxopt_safe rust_maxopt_avx2 rust_same_algo_avx2; do
    cp "$DIR/target/maxopt/$b" "$BIN_DIR/$b"
    strip_bin "$BIN_DIR/$b"
done

PARSERS="rust_naive rust_csv rust_csv_core rust_maxopt_safe rust_maxopt_avx2 rust_same_algo_avx2"
if [ -n "${BLOOD_PARSE_BIN:-}" ]; then
    cp "$BLOOD_PARSE_BIN" "$BIN_DIR/blood_parse"
    strip_bin "$BIN_DIR/blood_parse"
    PARSERS="blood_parse $PARSERS"
fi
if [ -n "${BLOOD_FOLD_BIN:-}" ]; then
    cp "$BLOOD_FOLD_BIN" "$BIN_DIR/blood_fold"
    strip_bin "$BIN_DIR/blood_fold"
    PARSERS="blood_fold $PARSERS"
fi
if [ -n "${BLOOD_CUR_BIN:-}" ]; then
    cp "$BLOOD_CUR_BIN" "$BIN_DIR/blood_cur"
    strip_bin "$BIN_DIR/blood_cur"
    PARSERS="blood_cur $PARSERS"
fi

CLI_BINS="rust_csv_cli"
if [ -n "${BLOOD_BCSV_BIN:-}" ]; then
    cp "$BLOOD_BCSV_BIN" "$BIN_DIR/bcsv"
    strip_bin "$BIN_DIR/bcsv"
    CLI_BINS="bcsv rust_csv_cli"
fi

if [ "${FORCE_GEN:-0}" = "1" ] || [ ! -f "$DATA_DIR/unicode_utf8.csv" ] || [ ! -f "$DATA_DIR/edge_cases.csv" ]; then
    echo "==> [2/4] Generating deterministic 5 x 48 MiB CSV datasets in $DATA_DIR..."
    mkdir -p "$DATA_DIR"
    "$DIR/target/release/gen_data" "$DATA_DIR"
else
    echo "==> [2/4] Reusing existing CSV datasets in $DATA_DIR (set FORCE_GEN=1 to regenerate)."
fi

echo "==> [3/4] Verifying edge_cases.csv, fail-closed limit rejections, and CLI SHA-256 parity..."
for mode in parse fnv sum; do
    for b in $PARSERS; do
        out=$("$BIN_DIR/$b" "$DATA_DIR/edge_cases.csv" "$mode" 0 1)
        awk -v line="$out" -v bin="$b" -v m="$mode" '
            $1 == "FIXTURE" && $2 == "edge_cases" && $3 == m {
                want_b = $4; want_r = $5; want_f = $6; want_u = $7; want_h = $8; found = 1
            }
            END {
                if (!found) { printf "missing FIXTURE edge_cases %s in sums.tsv\n", m > "/dev/stderr"; exit 1 }
                n = split(line, toks, " ")
                for (i = 1; i <= n; i++) {
                    eq = index(toks[i], "=")
                    if (eq > 0) kv[substr(toks[i], 1, eq - 1)] = substr(toks[i], eq + 1)
                }
                if (kv["bytes"] != want_b || kv["rows"] != want_r || kv["fields"] != want_f || kv["unesc"] != want_u || kv["hash"] != want_h) {
                    printf "MISMATCH edge_cases %s %s: got=%s\n", bin, m, line > "/dev/stderr"
                    exit 1
                }
            }
        ' "$SUMS_FILE"
    done
done

for spec in "oversize_field.csv:1024:65536" "oversize_quoted.csv:1024:65536" "too_many_fields.csv:16777216:16"; do
    fix=${spec%%:*}
    rest=${spec#*:}
    mf=${rest%%:*}
    mfr=${rest#*:}
    for b in $PARSERS; do
        set +e
        "$BIN_DIR/$b" "$DATA_DIR/$fix" parse 0 1 "$mf" "$mfr" >/dev/null 2>&1
        rc=$?
        set -e
        if [ "$rc" -ne 2 ]; then
            echo "FAIL rejection gate: $b on $fix returned exit $rc (expected 2)" >&2
            exit 1
        fi
    done
done

TMP_OUT="$BIN_DIR/.cli_verify_$$.tmp"
trap 'rm -f "$TMP_OUT" "$BIN_DIR/.samples_$$.tsv"' EXIT INT TERM

for w in $WORKLOADS; do
    want_cnt=$(awk -v w="$w" '$1 == "CLI_COUNT" && $2 == w { printf "%s\t%s", $3, $4 }' "$SUMS_FILE")
    for cb in $CLI_BINS; do
        got_cnt=$("$BIN_DIR/$cb" --no-headers count "$DATA_DIR/$w.csv")
        if [ "$got_cnt" != "$want_cnt" ]; then
            echo "MISMATCH CLI count ($cb on $w): got='$got_cnt' want='$want_cnt'" >&2
            exit 1
        fi
    done
done

if [ "$SKIP_CLI_BENCH" != "1" ]; then
    for job in \
        "select_plain:--no-headers select 1,5,10 plain_ascii.csv" \
        "select_mixed:--no-headers select 1,3,6,11 mixed_quotes.csv" \
        "filter_plain:--no-headers filter 5 == us-east plain_ascii.csv" \
        "filter_mixed:--no-headers filter 7 == Portland mixed_quotes.csv" \
        "to_tsv_mixed:--no-headers to-tsv mixed_quotes.csv" \
        "to_tsv_heavy:--no-headers to-tsv heavy_escapes.csv"
    do
        label=${job%%:*}
        args=${job#*:}
        want_len=$(awk -v j="$label" '$1 == "CLI_SHA256" && $2 == j { print $3 }' "$SUMS_FILE")
        want_sha=$(awk -v j="$label" '$1 == "CLI_SHA256" && $2 == j { print $4 }' "$SUMS_FILE")
        for cb in $CLI_BINS; do
            # shellcheck disable=SC2086
            set -- $args
            last=""
            for tok in "$@"; do last="$tok"; done
            case "$label" in
                select_*) "$BIN_DIR/$cb" "$1" "$2" "$3" "$DATA_DIR/$last" > "$TMP_OUT" ;;
                filter_*) "$BIN_DIR/$cb" "$1" "$2" "$3" "$4" "$5" "$DATA_DIR/$last" > "$TMP_OUT" ;;
                to_tsv_*) "$BIN_DIR/$cb" "$1" "$2" "$DATA_DIR/$last" > "$TMP_OUT" ;;
            esac
            got_len=$(wc -c < "$TMP_OUT" | awk '{ print $1 }')
            got_sha=$(sha256_16 "$TMP_OUT")
            if [ "$got_len" != "$want_len" ] || [ "$got_sha" != "$want_sha" ]; then
                echo "MISMATCH CLI transform ($cb $label): got=${got_len}B/${got_sha} want=${want_len}B/${want_sha}" >&2
                exit 1
            fi
        done
    done
fi
rm -f "$TMP_OUT"
echo "    edge_cases (3 modes), 3 rejection fixtures, 5 CLI counts, and 6 CLI SHA-256 checks: ALL OK."

SAMPLES="$BIN_DIR/.samples_$$.tsv"
: > "$SAMPLES"

REV_PARSERS=""
for b in $PARSERS; do
    REV_PARSERS="$b $REV_PARSERS"
done

echo "==> [4/4] Running $ROUNDS alternating interleaved rounds (warmup=$WARMUP, passes=$PASSES, pin=$PIN_CPU)..."
r=1
while [ "$r" -le "$ROUNDS" ]; do
    if [ $((r % 2)) -eq 1 ]; then
        ORDER="$PARSERS"
        DIR_TAG="FWD"
    else
        ORDER="$REV_PARSERS"
        DIR_TAG="REV"
    fi
    echo "    round $r/$ROUNDS ($DIR_TAG)..."
    for mode in $MODES; do
        for w in $WORKLOADS; do
            for b in $ORDER; do
                out=$(run_pinned "$BIN_DIR/$b" "$DATA_DIR/$w.csv" "$mode" "$WARMUP" "$PASSES")
                med_ns=$(awk -v line="$out" -v bin="$b" -v w="$w" -v m="$mode" '
                    $1 == "WORKLOAD" && $2 == w && $3 == m {
                        wb = $4; wr = $5; wf = $6; wu = $7; wh = $8; found = 1
                    }
                    END {
                        if (!found) { printf "missing WORKLOAD %s %s\n", w, m > "/dev/stderr"; exit 1 }
                        n = split(line, toks, " ")
                        for (i = 1; i <= n; i++) {
                            eq = index(toks[i], "=")
                            if (eq > 0) kv[substr(toks[i], 1, eq - 1)] = substr(toks[i], eq + 1)
                        }
                        if (kv["bytes"] != wb || kv["rows"] != wr || kv["fields"] != wf || kv["unesc"] != wu || kv["hash"] != wh) {
                            printf "CHECKSUM MISMATCH %s %s %s: got=%s\n", bin, w, m, line > "/dev/stderr"
                            exit 1
                        }
                        print kv["med_ns"] "\t" kv["bytes"]
                    }
                ' "$SUMS_FILE")
                printf "%s\t%s\t%s\t%d\t%s\n" "$mode" "$w" "$b" "$r" "$med_ns" >> "$SAMPLES"
            done
        done
    done
    r=$((r + 1))
done

awk -v parsers="$PARSERS" -v workloads="$WORKLOADS" -v modes="$MODES" -v rounds="$ROUNDS" '
BEGIN {
    np = split(parsers, P, " ")
    nw = split(workloads, W, " ")
    nm = split(modes, M, " ")
}
{
    mode = $1; w = $2; b = $3; ns = $5 + 0; bytes = $6 + 0
    key = mode SUBSEP w SUBSEP b
    cnt[key]++
    val[key, cnt[key]] = ns
    wbytes[w] = bytes
}
function median_for(key,    n, i, j, tmp, arr) {
    n = cnt[key]
    if (n == 0) return 0
    for (i = 1; i <= n; i++) arr[i] = val[key, i]
    for (i = 2; i <= n; i++) {
        tmp = arr[i]; j = i - 1
        while (j >= 1 && arr[j] > tmp) { arr[j + 1] = arr[j]; j-- }
        arr[j + 1] = tmp
    }
    return arr[int((n - 1) / 2) + 1]
}
END {
    tot_bytes = 0
    for (wi = 1; wi <= nw; wi++) tot_bytes += wbytes[W[wi]]
    for (mi = 1; mi <= nm; mi++) {
        mode = M[mi]
        printf "\n=== CSV Rivals — mode: %s (median of %d interleaved rounds, decimal MB/s) ===\n", mode, rounds
        printf "%-15s", "Workload"
        for (pi = 1; pi <= np; pi++) printf " | %20s", P[pi]
        printf "\n"
        printf "%-15s", "---------------"
        for (pi = 1; pi <= np; pi++) printf "-+-%20s", "--------------------"
        printf "\n"
        for (pi = 1; pi <= np; pi++) tot_ms[pi] = 0
        for (wi = 1; wi <= nw; wi++) {
            w = W[wi]
            printf "%-15s", w
            for (pi = 1; pi <= np; pi++) {
                b = P[pi]
                ns = median_for(mode SUBSEP w SUBSEP b)
                ms = ns / 1e6
                mbps = (ms > 0) ? (wbytes[w] / 1e6) / (ms / 1e3) : 0
                tot_ms[pi] += ms
                printf " | %8.2f ms (%6.1f)", ms, mbps
            }
            printf "\n"
        }
        printf "%-15s", "---------------"
        for (pi = 1; pi <= np; pi++) printf "-+-%20s", "--------------------"
        printf "\n"
        printf "%-15s", "Total (5 files)"
        for (pi = 1; pi <= np; pi++) {
            mbps = (tot_ms[pi] > 0) ? (tot_bytes / 1e6) / (tot_ms[pi] / 1e3) : 0
            printf " | %8.2f ms (%6.1f)", tot_ms[pi], mbps
        }
        printf "\n"
    }
    printf "\nAll checksums verified against sums.tsv (bad = 0).\n"
}
' "$SAMPLES"