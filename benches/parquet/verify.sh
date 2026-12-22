#!/usr/bin/env sh
# Parity and hygiene verification matrix for benches/parquet/.
# Run from benches/parquet/ after building Blood (out/bparquet-rel, out/bparquet-thin),
# Rust (rust/target/release/rparquet), and generating data/ (duckdb -f queries/generate.sql).
set -eu
export LC_ALL=C

B_REL="${B_REL:-./out/bparquet-rel}"
B_THIN="${B_THIN:-./out/bparquet-thin}"
R_BIN="${R_BIN:-./rust/target/release/rparquet}"
DUCKDB="${DUCKDB:-duckdb}"
DATA="${DATA:-data}"

for bin in "$B_REL" "$B_THIN" "$R_BIN"; do
  if [ ! -x "$bin" ]; then
    echo "FAIL: missing executable $bin" >&2
    exit 1
  fi
done

pass=0
fail=0
skip=0

check_eq() {
  label="$1"
  expected="$2"
  actual="$3"
  if [ "$expected" = "$actual" ]; then
    pass=$((pass + 1))
  else
    echo "FAIL [$label]" >&2
    echo "  expected: $expected" >&2
    echo "  actual:   $actual" >&2
    fail=$((fail + 1))
  fi
}

check_all() {
  label="$1"
  shift
  ref="$("$B_REL" "$@")"
  got_thin="$("$B_THIN" "$@")"
  got_mmap="$("$B_REL" "$@" --mmap)"
  check_eq "$label (thin vs rel)" "$ref" "$got_thin"
  check_eq "$label (mmap vs rel)" "$ref" "$got_mmap"
  got_r="$("$R_BIN" "$@")"
  check_eq "$label (rust vs rel)" "$ref" "$got_r"
}

check_all_with_duck() {
  label="$1"
  sql="$2"
  shift 2
  ref="$("$B_REL" "$@")"
  got_thin="$("$B_THIN" "$@")"
  got_mmap="$("$B_REL" "$@" --mmap)"
  got_r="$("$R_BIN" "$@")"
  got_d="$("$DUCKDB" -noheader -csv -c "SET threads=1; $sql")"
  check_eq "$label (thin vs rel)" "$ref" "$got_thin"
  check_eq "$label (mmap vs rel)" "$ref" "$got_mmap"
  check_eq "$label (rust vs rel)" "$ref" "$got_r"
  check_eq "$label (duckdb vs rel)" "$ref" "$got_d"
}

FILES="
trips_uncompressed.parquet
trips_snappy.parquet
trips_zstd.parquet
trips_null_uncompressed.parquet
trips_null_snappy.parquet
trips_null_zstd.parquet
trips_null_gzip.parquet
trips_null_v2_snappy.parquet
"

for f in $FILES; do
  fp="$DATA/$f"
  if [ ! -f "$fp" ]; then
    echo "SKIP: missing $fp"
    skip=$((skip + 1))
    continue
  fi
  check_all "$f info" info "$fp"
  check_all_with_duck "$f count" \
    "SELECT 'count=' || count(*)::VARCHAR FROM read_parquet('$fp');" \
    count "$fp"
  check_all_with_duck "$f sum amount_cents" \
    "SELECT 'col=amount_cents count=' || count(amount_cents)::VARCHAR || ' sum=' || sum(amount_cents)::HUGEINT::VARCHAR FROM read_parquet('$fp');" \
    sum --col amount_cents "$fp"
  check_all_with_duck "$f sum vendor" \
    "SELECT 'col=vendor count=' || count(vendor)::VARCHAR || ' sum=' || sum(vendor)::HUGEINT::VARCHAR FROM read_parquet('$fp');" \
    sum --col vendor "$fp"
  check_all "$f stats rg" stats "$fp"
  check_all "$f stats amount_cents" stats --col amount_cents "$fp"
  check_all "$f stats tag" stats --col tag "$fp"
  check_all_with_duck "$f filter-sum q1" \
    "SELECT 'count=' || count(*)::VARCHAR || ' amount_cents=' || coalesce(sum(amount_cents)::HUGEINT::VARCHAR,'null') || ' tip_cents=' || coalesce(sum(tip_cents)::HUGEINT::VARCHAR,'null') FROM read_parquet('$fp') WHERE vendor = 3 AND flag = 1;" \
    filter-sum --query q1 "$fp"
  if [ "$f" != "trips_null_v2_snappy.parquet" ]; then
    check_all_with_duck "$f filter-sum q2" \
      "SELECT 'count=' || count(*)::VARCHAR || ' amount_cents=' || coalesce(sum(amount_cents)::HUGEINT::VARCHAR,'null') || ' tip_cents=' || coalesce(sum(tip_cents)::HUGEINT::VARCHAR,'null') FROM read_parquet('$fp') WHERE distance > 10.0 AND amount_cents >= 2500;" \
      filter-sum --query q2 "$fp"
  else
    # DuckDB writes V2 distance with BYTE_STREAM_SPLIT (code 9), rejected cleanly by Wave-0 bparquet.
    if "$B_REL" filter-sum --query q2 "$fp" >/dev/null 2>&1; then
      echo "FAIL [$f q2 expected UnsupportedEncoding { code: 9 }]" >&2
      fail=$((fail + 1))
    else
      pass=$((pass + 1))
    fi
  fi
  check_all_with_duck "$f filter-sum tag=tag_7" \
    "SELECT 'count=' || count(*)::VARCHAR || ' tip_cents=' || coalesce(sum(tip_cents)::HUGEINT::VARCHAR,'null') FROM read_parquet('$fp') WHERE tag = 'tag_7';" \
    filter-sum --where tag=tag_7 --sum tip_cents "$fp"
  check_all_with_duck "$f filter-sum pruned empty" \
    "SELECT 'count=' || count(*)::VARCHAR || ' amount_cents=' || coalesce(sum(amount_cents)::HUGEINT::VARCHAR,'null') FROM read_parquet('$fp') WHERE vendor > 999;" \
    filter-sum --where 'vendor>999' --sum amount_cents "$fp"
done

# Cross-check committed DuckDB SQL query files against bparquet and rparquet.
check_eq "queries/q_sum_uncomp.sql" \
  "$("$B_REL" sum --col amount_cents "$DATA/trips_uncompressed.parquet")" \
  "$("$DUCKDB" -noheader -csv -f queries/q_sum_uncomp.sql)"
check_eq "queries/q_sum_snappy.sql" \
  "$("$B_REL" sum --col amount_cents "$DATA/trips_snappy.parquet")" \
  "$("$DUCKDB" -noheader -csv -f queries/q_sum_snappy.sql)"
check_eq "queries/q_sum_zstd.sql" \
  "$("$B_REL" sum --col amount_cents "$DATA/trips_zstd.parquet")" \
  "$("$DUCKDB" -noheader -csv -f queries/q_sum_zstd.sql)"
check_eq "queries/q_q1_snappy.sql" \
  "$("$B_REL" filter-sum --query q1 "$DATA/trips_snappy.parquet")" \
  "$("$DUCKDB" -noheader -csv -f queries/q_q1_snappy.sql)"
check_eq "queries/q_q1_zstd.sql" \
  "$("$B_REL" filter-sum --query q1 "$DATA/trips_zstd.parquet")" \
  "$("$DUCKDB" -noheader -csv -f queries/q_q1_zstd.sql)"
check_eq "queries/q_info.sql" \
  "$("$B_REL" info "$DATA/trips_snappy.parquet")" \
  "$("$DUCKDB" -noheader -csv -f queries/q_info.sql)"

# Rust I/O and filter-mode consistency on snappy 500k null file.
ref_sum="$("$B_REL" sum --col amount_cents "$DATA/trips_null_snappy.parquet")"
check_eq "rust --io pooled sum" "$ref_sum" "$("$R_BIN" sum --io pooled --col amount_cents "$DATA/trips_null_snappy.parquet")"
check_eq "rust --io bytes sum" "$ref_sum" "$("$R_BIN" sum --io bytes --col amount_cents "$DATA/trips_null_snappy.parquet")"
ref_q1="$("$B_REL" filter-sum --query q1 "$DATA/trips_null_snappy.parquet")"
check_eq "rust --filter-mode row-filter q1" "$ref_q1" "$("$R_BIN" filter-sum --filter-mode row-filter --query q1 "$DATA/trips_null_snappy.parquet")"
check_eq "rust --io pooled q1" "$ref_q1" "$("$R_BIN" filter-sum --io pooled --query q1 "$DATA/trips_null_snappy.parquet")"

# Standalone allocator-scrub checks.
for f in trips_null_uncompressed.parquet trips_null_snappy.parquet trips_null_zstd.parquet trips_null_gzip.parquet; do
  ref="$("$B_REL" filter-sum --query q1 "$DATA/$f")"
  got="$(BLOOD_RT_SCRUB=1 BLOOD_RT_NOCACHE=1 "$B_REL" filter-sum --query q1 "$DATA/$f")"
  check_eq "$f scrub q1" "$ref" "$got"
done

# NaN != stats-pruning regression on a real DuckDB-generated file ([5.0, NaN]).
scratch="$(mktemp -d "${TMPDIR:-.}/.verify-pq.XXXXXX")"
trap 'rm -rf "$scratch"' EXIT
"$DUCKDB" -c "COPY (SELECT * FROM (VALUES (5.0::DOUBLE, 10::BIGINT), ('NaN'::DOUBLE, 20::BIGINT)) t(d, v)) TO '$scratch/nan.parquet' (FORMAT PARQUET, PARQUET_VERSION V1);"
got_nan_b="$("$B_REL" filter-sum --where 'd!=5.0' --sum v "$scratch/nan.parquet")"
got_nan_r="$("$R_BIN" filter-sum --where 'd!=5.0' --sum v "$scratch/nan.parquet")"
check_eq "nan != 5.0 (blood)" "count=1 v=20" "$got_nan_b"
check_eq "nan != 5.0 (rust)" "count=1 v=20" "$got_nan_r"

# Signed-zero & NaN equality regression.
"$DUCKDB" -c "COPY (SELECT * FROM (VALUES (-0.0::DOUBLE, 1::BIGINT), (0.0::DOUBLE, 2::BIGINT), (1.0::DOUBLE, 4::BIGINT)) t(d, v)) TO '$scratch/z.parquet' (FORMAT PARQUET, PARQUET_VERSION V1);"
got_zb="$("$B_REL" filter-sum --where 'd=0.0' --sum v "$scratch/z.parquet")"
got_zr="$("$R_BIN" filter-sum --where 'd=0.0' --sum v "$scratch/z.parquet")"
check_eq "signed zero = 0.0 (blood)" "count=2 v=3" "$got_zb"
check_eq "signed zero = 0.0 (rust)" "count=2 v=3" "$got_zr"

# Unsigned column check (must not crash or mis-prune on values fitting in signed range).
"$DUCKDB" -c "COPY (SELECT * FROM (VALUES (1::UINTEGER, 10::BIGINT), (42::UINTEGER, 20::BIGINT)) t(u, v)) TO '$scratch/u32.parquet' (FORMAT PARQUET, PARQUET_VERSION V1);"
got_ub="$("$B_REL" filter-sum --where 'u=42' --sum v "$scratch/u32.parquet")"
check_eq "uint32 filter (blood)" "count=1 v=20" "$got_ub"

# Verify 0 %zmm in Blood binaries if objdump is present.
if command -v objdump >/dev/null 2>&1; then
  for b in "$B_REL" "$B_THIN"; do
    z="$(objdump -d "$b" | grep -c '%zmm' || true)"
    check_eq "$b zmm=0" "0" "$z"
  done
fi

echo "verify.sh: pass=$pass fail=$fail skip=$skip"
[ "$fail" -eq 0 ]