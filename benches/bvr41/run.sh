#!/bin/sh
# POSIX sh runner for the 41-row Blood-vs-Rust (BVR-41) Rust rivals suite:
# 1. Builds bvr_std (zero crates via rustc --edition 2024 -C opt-level=3),
#    bvr_crates (best-in-class crates, glibc), and bvr_crates_mimalloc (crates + mimalloc 0.1.52).
#    Both sides run the exact same algorithms: single-needle memmem scans, radix sort, atoi_simd,
#    one-pass bitset AND, u64 line lengths, and the identical 4 MiB-corpus zstd fixture.
# 2. Verifies EXTRA ruzstd_decompress and EXTRA json_serde diagnostic rows + all 41 golden checksums
#    in sums.tsv.
# 3. Runs ROUNDS (default 5) rotated interleaved passes pinned to taskset -c 2 (each binary runs
#    med5 internally = 25 timed iterations/row at ROUNDS=5) and prints the 41-row median table.
#
# Environment knobs:
#   TARGET_CPU=x86-64-v3   (default: matched-ISA x86-64-v3; use 'default' for generic x86-64 or 'native')
#   ROUNDS=5               (number of rotated passes; use ROUNDS=1 for a quick check)
#   PIN_CPU=2              (CPU core for taskset; use 'off' to disable pinning)
#   BLOOD_BIN=/path/to/bin (optional compiled Blood bench.bvr.suite.main binary to interleave)
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
BIN_DIR=${BIN_DIR:-"$DIR/target/bench-bin"}
SUMS_FILE="$DIR/sums.tsv"
ZSTD_FRAME=${BVR_ZSTD_FRAME:-"$DIR/fixtures/zstd_frame.bin"}
TARGET_CPU=${TARGET_CPU:-x86-64-v3}
ROUNDS=${ROUNDS:-5}
PIN_CPU=${PIN_CPU:-2}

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

CPU_FLAG=""
if [ "$TARGET_CPU" != "default" ] && [ -n "$TARGET_CPU" ]; then
    CPU_FLAG="-C target-cpu=$TARGET_CPU"
fi

LOCK_FLAG=""
if [ -f "$DIR/Cargo.lock" ]; then
    LOCK_FLAG="--locked"
fi

mkdir -p "$BIN_DIR"
echo "==> [1/3] Building BVR-41 Rust rivals (TARGET_CPU='$TARGET_CPU')..."
# shellcheck disable=SC2086
rustc --edition 2024 -C opt-level=3 $CPU_FLAG "$DIR/std/src/main.rs" -o "$BIN_DIR/bvr_std"
(
    cd "$DIR"
    RUSTFLAGS="${RUSTFLAGS:-$CPU_FLAG}" cargo build --release $LOCK_FLAG -p bvr_crates -p bvr_crates_mimalloc
)
cp "$DIR/target/release/bvr_crates" "$BIN_DIR/bvr_crates"
cp "$DIR/target/release/bvr_crates_mimalloc" "$BIN_DIR/bvr_crates_mimalloc"

ARMS="std crates crates_mi"
strip_bin "$BIN_DIR/bvr_std"
strip_bin "$BIN_DIR/bvr_crates"
strip_bin "$BIN_DIR/bvr_crates_mimalloc"

if [ -n "${BLOOD_BIN:-}" ]; then
    cp "$BLOOD_BIN" "$BIN_DIR/blood"
    strip_bin "$BIN_DIR/blood"
    ARMS="blood std crates crates_mi"
fi

bin_for_arm() {
    case "$1" in
        blood) echo "$BIN_DIR/blood" ;;
        std) echo "$BIN_DIR/bvr_std" ;;
        crates) echo "$BIN_DIR/bvr_crates" ;;
        crates_mi) echo "$BIN_DIR/bvr_crates_mimalloc" ;;
    esac
}

check_sums_file() {
    arm_label=$1
    out_file=$2
    awk -v lab="$arm_label" '
        NR == FNR {
            if ($0 !~ /^#/ && NF >= 2) { want[$1] = $2; expected++ }
            next
        }
        $1 == "ROW" {
            n++
            if (!( $2 in want )) {
                printf "UNKNOWN ROW[%s]: %s\n", lab, $2 > "/dev/stderr"
                bad++
            } else if ($3 != want[$2]) {
                printf "CHECKSUM MISMATCH[%s] %s: got=%s want=%s\n", lab, $2, $3, want[$2] > "/dev/stderr"
                bad++
            }
        }
        $1 == "EXTRA" {
            if ($2 == "ruzstd_decompress" && $3 != want["zstd_decompress"]) {
                printf "EXTRA MISMATCH[%s] ruzstd_decompress: got=%s\n", lab, $3 > "/dev/stderr"
                bad++
            }
            if ($2 == "json_serde" && $3 != want["json_parse"]) {
                printf "EXTRA MISMATCH[%s] json_serde: got=%s\n", lab, $3 > "/dev/stderr"
                bad++
            }
        }
        END {
            if (n != expected || bad > 0) {
                printf "FAILED checksum gate [%s]: rows=%d/%d bad=%d\n", lab, n, expected, bad + 0 > "/dev/stderr"
                exit 1
            }
        }
    ' "$SUMS_FILE" "$out_file"
}

SAMPLES="$BIN_DIR/.bvr_samples_$$.tsv"
TMP_RUN="$BIN_DIR/.bvr_run_$$.out"
trap 'rm -f "$SAMPLES" "$TMP_RUN"' EXIT INT TERM
: > "$SAMPLES"

echo "==> [2/3] Verifying diagnostic EXTRA rows (ruzstd_decompress, json_serde) & zstd frame..."
BVR_ZSTD_FRAME="$ZSTD_FRAME" run_pinned "$BIN_DIR/bvr_crates" > "$TMP_RUN"
check_sums_file "crates_extras" "$TMP_RUN"

echo "==> [3/3] Running $ROUNDS rotated interleaved passes (med5/pass, pin=$PIN_CPU)..."
r=1
while [ "$r" -le "$ROUNDS" ]; do
    if [ -n "${BLOOD_BIN:-}" ]; then
        case $(((r - 1) % 4)) in
            0) ORDER="blood std crates crates_mi" ;;
            1) ORDER="std crates crates_mi blood" ;;
            2) ORDER="crates crates_mi blood std" ;;
            3) ORDER="crates_mi blood std crates" ;;
        esac
    else
        case $(((r - 1) % 3)) in
            0) ORDER="std crates crates_mi" ;;
            1) ORDER="crates crates_mi std" ;;
            2) ORDER="crates_mi std crates" ;;
        esac
    fi
    echo "    pass $r/$ROUNDS ($ORDER)..."
    for arm in $ORDER; do
        bin=$(bin_for_arm "$arm")
        BVR_ZSTD_FRAME="$ZSTD_FRAME" BVR_SKIP_EXTRAS=1 run_pinned "$bin" > "$TMP_RUN"
        check_sums_file "${arm}_r${r}" "$TMP_RUN"
        awk -v arm="$arm" -v r="$r" '
            $1 == "ROW" { printf "%s\t%s\t%d\t%s\t%s\n", arm, $2, r, $4, $5 }
            $1 == "EXTRA" && $2 == "ruzstd_decompress" { printf "%s_ruzstd\tzstd_decompress\t%d\t%s\t%s\n", arm, r, $4, $5 }
        ' "$TMP_RUN" >> "$SAMPLES"
    done
    r=$((r + 1))
done

awk -v has_blood="${BLOOD_BIN:+1}" -v rounds="$ROUNDS" -v target_cpu="$TARGET_CPU" '
NR == FNR {
    if ($0 !~ /^#/ && NF >= 2) {
        row_idx++
        rows[row_idx] = $1
    }
    next
}
{
    arm = $1; row = $2; ns = $4 + 0; insts = $5 + 0
    key = arm SUBSEP row
    cnt[key]++
    v_ns[key, cnt[key]] = ns
    v_in[key, cnt[key]] = insts
}
function med_ns(key,    n, i, j, tmp, a) {
    n = cnt[key]
    if (n == 0) return 0
    for (i = 1; i <= n; i++) a[i] = v_ns[key, i]
    for (i = 2; i <= n; i++) {
        tmp = a[i]; j = i - 1
        while (j >= 1 && a[j] > tmp) { a[j + 1] = a[j]; j-- }
        a[j + 1] = tmp
    }
    return a[int((n - 1) / 2) + 1]
}
function med_in(key,    n, i, j, tmp, a) {
    n = cnt[key]
    if (n == 0) return 0
    for (i = 1; i <= n; i++) a[i] = v_in[key, i]
    for (i = 2; i <= n; i++) {
        tmp = a[i]; j = i - 1
        while (j >= 1 && a[j] > tmp) { a[j + 1] = a[j]; j-- }
        a[j + 1] = tmp
    }
    return a[int((n - 1) / 2) + 1]
}
END {
    printf "\n=== BVR-41 Scoreboard (TARGET_CPU=%s, median of %d rotated passes x med5) ===\n", target_cpu, rounds
    if (has_blood == "1") {
        printf "%-3s %-22s | %10s | %10s | %10s | %10s | %8s | %8s | %8s\n", "#", "Row", "Blood ms", "Std* ms", "Crates ms", "Crates+mi", "B/Std*", "B/Crates", "B/Mi"
        printf "----+----------------------+------------+------------+------------+------------+----------+----------+---------\n"
    } else {
        printf "%-3s %-22s | %10s | %10s | %10s | %10s | %10s\n", "#", "Row", "Std* ms", "Crates ms", "Crates+mi", "Std* Minst", "Mi Minst"
        printf "----+----------------------+------------+------------+------------+------------+-----------\n"
    }
    sum_b = 0; sum_s = 0; sum_c = 0; sum_m = 0
    log_bs = 0; log_bc = 0; log_bm = 0; log_cm = 0
    for (i = 1; i <= row_idx; i++) {
        r = rows[i]
        s_ns = med_ns("std" SUBSEP r)
        s_in = med_in("std" SUBSEP r)
        star = " "
        if (r == "zstd_decompress" && s_ns == 0) {
            s_ns = med_ns("crates_ruzstd" SUBSEP r)
            s_in = med_in("crates_ruzstd" SUBSEP r)
            star = "*"
        }
        c_ns = med_ns("crates" SUBSEP r)
        m_ns = med_ns("crates_mi" SUBSEP r)
        m_in = med_in("crates_mi" SUBSEP r)
        sum_s += s_ns / 1e6; sum_c += c_ns / 1e6; sum_m += m_ns / 1e6
        if (s_ns > 0 && m_ns > 0) log_cm += log(m_ns / s_ns)
        if (has_blood == "1") {
            b_ns = med_ns("blood" SUBSEP r)
            sum_b += b_ns / 1e6
            r_bs = (s_ns > 0) ? (b_ns / s_ns) : 0
            r_bc = (c_ns > 0) ? (b_ns / c_ns) : 0
            r_bm = (m_ns > 0) ? (b_ns / m_ns) : 0
            if (r_bs > 0) log_bs += log(r_bs)
            if (r_bc > 0) log_bc += log(r_bc)
            if (r_bm > 0) log_bm += log(r_bm)
            printf "%2d  %-22s | %10.2f | %9.2f%s | %10.2f | %10.2f | %7.3fx | %8.3fx | %7.3fx\n", i, r, b_ns/1e6, s_ns/1e6, star, c_ns/1e6, m_ns/1e6, r_bs, r_bc, r_bm
        } else {
            printf "%2d  %-22s | %9.2f%s | %10.2f | %10.2f | %9.1fM | %9.1fM\n", i, r, s_ns/1e6, star, c_ns/1e6, m_ns/1e6, s_in/1e6, m_in/1e6
        }
    }
    if (has_blood == "1") {
        printf "----+----------------------+------------+------------+------------+------------+----------+----------+---------\n"
        printf "    %-22s | %10.2f | %10.2f | %10.2f | %10.2f | %7.4fx | %8.4fx | %7.4fx\n", "Total ms / Geomean", sum_b, sum_s, sum_c, sum_m, exp(log_bs / row_idx), exp(log_bc / row_idx), exp(log_bm / row_idx)
        printf "    Blood / Crates (glibc) 41-row geomean: %.4fx\n", exp(log_bc / row_idx)
    } else {
        printf "----+----------------------+------------+------------+------------+------------+-----------\n"
        printf "    %-22s | %10.2f | %10.2f | %10.2f | Crates+mi / Std* GM = %.4fx\n", "Total (41 rows, ms)", sum_s, sum_c, sum_m, exp(log_cm / row_idx)
    }
    printf "(* zstd_decompress Std* substitutes pure-Rust ruzstd 0.7.3 on the identical shared fixture; raw bvr_std reports 0 ns.)\n"
    printf "All 41/41 row checksums verified against sums.tsv across every pass (bad = 0).\n"
}
' "$SUMS_FILE" "$SAMPLES"