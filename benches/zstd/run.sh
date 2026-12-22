#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
cd "$SCRIPT_DIR"
export LC_ALL=C TZ=UTC BLOOD_CPU="${BLOOD_CPU:-x86-64-v3}" BLOOD_STD_STORE=0 BLOOD_OBJ_CACHE=0

BLOOD_BIN="${BLOOD_BIN:-blood}"
BLOOD_REPO="${BLOOD_REPO:-}"
CORPUS_DIR="${CORPUS_DIR:-}"
ZSTD_SRC="${ZSTD_SRC:-}"
WORK_DIR="${WORK_DIR:-$SCRIPT_DIR/.work}"
BBENCH="${BBENCH:-bbench}"
BBENCH_PFX="${BBENCH_PFX:-}"
SKIP_BENCH="${SKIP_BENCH:-0}"
SKIP_BUILD="${SKIP_BUILD:-0}"
OUT_DIR="$SCRIPT_DIR/out"
RAW_DIR="$WORK_DIR/raw"
mkdir -p "$OUT_DIR" "$RAW_DIR" "$WORK_DIR/dump"

if [ -z "$BLOOD_REPO" ] || [ -z "$CORPUS_DIR" ] || [ -z "$ZSTD_SRC" ]; then
  echo "error: set BLOOD_REPO, CORPUS_DIR (Silesia-12), and ZSTD_SRC (libzstd 1.5.7)" >&2
  exit 2
fi

# 1. Build Blood driver (--release == --release --opt 3 --lto=off)
if [ "$SKIP_BUILD" != "1" ]; then
WS="$WORK_DIR/ws"
rm -rf "$WS" "$WORK_DIR/db"
mkdir -p "$WS/bench"
cp -al "$BLOOD_REPO/std" "$WS/std"
cp blood/package.blood blood/main.blood "$WS/bench/"
cat > "$WS/workspace.blood" <<'EOF'
Workspace { members: ["std", "bench"] }
EOF
(cd "$WS" && "$BLOOD_BIN" --db "$WORK_DIR/db" load --stage-only . && "$BLOOD_BIN" --db "$WORK_DIR/db" --frozen build --release zstdbench.main -o "$OUT_DIR/zstd-blood")

# 2. Build libzstd 1.5.7 single-threaded rival (-O3 -march=x86-64-v3)
if [ ! -f "$ZSTD_SRC/lib/libzstd.a" ]; then
  make -C "$ZSTD_SRC/lib" -j4 CC="${CC:-clang}" MOREFLAGS="-O3 -march=x86-64-v3 -DNDEBUG -DZSTD_MULTITHREAD=0" libzstd.a
fi
"${CC:-clang}" -O3 -march=x86-64-v3 -DNDEBUG -I"$ZSTD_SRC/lib" c/main.c "$ZSTD_SRC/lib/libzstd.a" -o "$OUT_DIR/zstd-c"

# 3. Verify 0 %zmm
for b in zstd-blood zstd-c; do
  z="$(objdump -d "$OUT_DIR/$b" | grep -c '%zmm' || true)"
  [ "$z" -eq 0 ] || { echo "error: $b has $z %zmm" >&2; exit 1; }
done
echo "ok: 0 %zmm"

# 4. Cross-library parity & compressed size capture
mapfile -t FILES < <(find "$CORPUS_DIR" -maxdepth 1 -type f | sort)
"$OUT_DIR/zstd-blood" c_warm 1 3 "$WORK_DIR/dump" "${FILES[@]}" 2> "$WORK_DIR/size_b_warm.txt" > /dev/null
"$OUT_DIR/zstd-blood" c_stream22 1 3 "$WORK_DIR/dump" "${FILES[@]}" 2> "$WORK_DIR/size_b_s22.txt" > /dev/null
"$OUT_DIR/zstd-c" c_warm 1 3 "$WORK_DIR/dump" "${FILES[@]}" 2> "$WORK_DIR/size_c_warm.txt" > /dev/null
"$OUT_DIR/zstd-c" verify 1 3 "$WORK_DIR/dump" "${FILES[@]}"
"$OUT_DIR/zstd-c" verify 1 22 "$WORK_DIR/dump" "${FILES[@]}"
DB="$("$OUT_DIR/zstd-blood" d_warm 1 3 "$WORK_DIR/dump" "${FILES[@]}")"
DC="$("$OUT_DIR/zstd-c" d_warm 1 3 "$WORK_DIR/dump" "${FILES[@]}")"
[ "$DB" = "$DC" ] || { echo "error: decode mismatch: $DB vs $DC" >&2; exit 1; }
echo "ok: parity ($DB)"
cat "$WORK_DIR/size_b_warm.txt" "$WORK_DIR/size_b_s22.txt" "$WORK_DIR/size_c_warm.txt"

fi
[ "$SKIP_BENCH" = "1" ] && exit 0

rm -rf ./.work/silesia && ln -s "$CORPUS_DIR" ./.work/silesia
mapfile -t RFILES < <(LC_ALL=C ls -1 ./.work/silesia | sort | sed 's|^|./.work/silesia/|')
FSTR="${RFILES[*]}"
wait_quiet() {
  local limit="${WAIT_LOAD:-0.42}" tries=0 l1
  while [ "$tries" -lt 36 ]; do
    l1="$(awk '{print $1}' /proc/loadavg)"
    if awk -v a="$l1" -v b="$limit" 'BEGIN{exit !(a<=b)}'; then return 0; fi
    sleep 5
    tries=$((tries + 1))
  done
  echo "warn: load_1m still ${l1} after wait" >&2
}
run_bb() {
  local name="$1"; shift
  local out="./.work/raw/${name}.json"
  rm -f "$out"
  local ml rc
  local limits="0.5"; [ "${ALLOW_RELAXED:-0}" = "1" ] && limits="0.5 1.0 2.0"
  for ml in $limits; do
    [ "$ml" != "0.5" ] && echo "WARN: relaxed max-load=$ml for $name" >&2
    wait_quiet
    rc=0
    taskset -c 2 $BBENCH_PFX "$BBENCH" --hw --lock --order abba --runs 10 --warmup 3 --max-load "$ml" --verify --export-json "$out" "$@" || rc=$?
    if [ "$rc" -eq 0 ] && [ -s "$out" ]; then
      if [ -n "$BBENCH_PFX" ]; then $BBENCH_PFX chmod 644 "$out"; fi
      return 0
    fi
  done
  return 2
}
run_bb compress_warm -n blood-zstd --bin "./out/zstd-blood" "./out/zstd-blood c_warm 1 3 - $FSTR" -n libzstd-1.5.7 --bin "./out/zstd-c" "./out/zstd-c c_warm 1 3 - $FSTR"
run_bb compress_stream22 -n blood-zstd --bin "./out/zstd-blood" "./out/zstd-blood c_stream22 1 3 - $FSTR" -n libzstd-1.5.7 --bin "./out/zstd-c" "./out/zstd-c c_stream22 1 3 - $FSTR"
run_bb decompress_warm -n blood-zstd --bin "./out/zstd-blood" "./out/zstd-blood d_warm 3 3 ./.work/dump $FSTR" -n libzstd-1.5.7 --bin "./out/zstd-c" "./out/zstd-c d_warm 3 3 ./.work/dump $FSTR"
run_bb aa_control -n blood-a --bin "./out/zstd-blood" "./out/zstd-blood d_warm 1 3 ./.work/dump $FSTR" -n blood-b --bin "./out/zstd-blood" "./out/zstd-blood d_warm 1 3 ./.work/dump $FSTR"