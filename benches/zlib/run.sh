#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
cd "$SCRIPT_DIR"
export LC_ALL=C TZ=UTC BLOOD_CPU="${BLOOD_CPU:-x86-64-v3}" BLOOD_STD_STORE=0 BLOOD_OBJ_CACHE=0

BLOOD_BIN="${BLOOD_BIN:-blood}"
BLOOD_REPO="${BLOOD_REPO:-}"
CORPUS_DIR="${CORPUS_DIR:-}"
LIBDEFLATE_SRC="${LIBDEFLATE_SRC:-}"
WORK_DIR="${WORK_DIR:-$SCRIPT_DIR/.work}"
BBENCH="${BBENCH:-bbench}"
BBENCH_PFX="${BBENCH_PFX:-}"
SKIP_BENCH="${SKIP_BENCH:-0}"
SKIP_BUILD="${SKIP_BUILD:-0}"
OUT_DIR="$SCRIPT_DIR/out"
RAW_DIR="$WORK_DIR/raw"
mkdir -p "$OUT_DIR" "$RAW_DIR" "$WORK_DIR/dump"

[ -n "$BLOOD_REPO" ] && [ -n "$CORPUS_DIR" ] && [ -n "$LIBDEFLATE_SRC" ] || { echo "error: set BLOOD_REPO, CORPUS_DIR, LIBDEFLATE_SRC" >&2; exit 2; }

if [ "$SKIP_BUILD" != "1" ]; then
WS="$WORK_DIR/ws"
rm -rf "$WS" "$WORK_DIR/db"
mkdir -p "$WS/bench"
cp -al "$BLOOD_REPO/std" "$WS/std"
cp blood/package.blood blood/main.blood "$WS/bench/"
cat > "$WS/workspace.blood" <<'EOF'
Workspace { members: ["std", "bench"] }
EOF
(cd "$WS" && "$BLOOD_BIN" --db "$WORK_DIR/db" load --stage-only . && "$BLOOD_BIN" --db "$WORK_DIR/db" --frozen build --release zdriver.main -o "$OUT_DIR/zlib-blood")
if [ ! -f "$LIBDEFLATE_SRC/build/libdeflate.a" ]; then
  mkdir -p "$LIBDEFLATE_SRC/build/obj"
  # Keep -O3 -march=x86-64-v3 -DNDEBUG for the v3 build; -march=native builds unrestricted stock libdeflate.
  (cd "$LIBDEFLATE_SRC" && for f in lib/*.c lib/x86/*.c; do
    "${CC:-clang}" -O3 -march=x86-64-v3 -DNDEBUG -I. -Ilib -Icommon -c "$f" -o "build/obj/$(echo "$f" | tr / _).o"
  done && ar rcs build/libdeflate.a build/obj/*.o)
fi
"${CC:-clang}" -O3 -march=x86-64-v3 -DNDEBUG -I"$LIBDEFLATE_SRC" c/main.c "$LIBDEFLATE_SRC/build/libdeflate.a" -o "$OUT_DIR/zlib-libdeflate"
"${CC:-clang}" -O3 -march=x86-64-v3 -DNDEBUG -DUSE_SYSTEM_ZLIB c/main.c -lz -o "$OUT_DIR/zlib-sys"

for b in zlib-blood zlib-sys; do
  z="$(objdump -d "$OUT_DIR/$b" | grep -c '%zmm' || true)"
  [ "$z" -eq 0 ] || { echo "error: $b has $z %zmm" >&2; exit 1; }
done
# Stock unrestricted libdeflate may emit runtime-dispatched AVX-512 kernels (and -march=native uses AVX-512).
ld_z="$(objdump -d "$OUT_DIR/zlib-libdeflate" | grep -c '%zmm' || true)"
echo "ok: zlib-blood/zlib-sys 0 %zmm (zlib-libdeflate: $ld_z %zmm)"

mapfile -t FILES < <(find "$CORPUS_DIR" -maxdepth 1 -type f | sort)
for lvl in 1 6 9; do
  "$OUT_DIR/zlib-blood" zc 1 "$lvl" "$WORK_DIR/dump" "${FILES[@]}" 2> "$WORK_DIR/sz_b_l${lvl}.txt" > /dev/null
  "$OUT_DIR/zlib-libdeflate" zc 1 "$lvl" "$WORK_DIR/dump" "${FILES[@]}" 2> "$WORK_DIR/sz_ld_l${lvl}.txt" > /dev/null
  "$OUT_DIR/zlib-libdeflate" vz 1 "$lvl" "$WORK_DIR/dump" "${FILES[@]}"
  cat "$WORK_DIR/sz_b_l${lvl}.txt" "$WORK_DIR/sz_ld_l${lvl}.txt"
done
"$OUT_DIR/zlib-libdeflate" zc 1 6 "$WORK_DIR/dump" "${FILES[@]}" 2>/dev/null > /dev/null
DB="$("$OUT_DIR/zlib-blood" zd 1 6 "$WORK_DIR/dump" "${FILES[@]}")"
DL="$("$OUT_DIR/zlib-libdeflate" zd 1 6 "$WORK_DIR/dump" "${FILES[@]}")"
[ "$DB" = "$DL" ] || { echo "error: zd mismatch: $DB vs $DL" >&2; exit 1; }
echo "ok: zd parity ($DB)"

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
run_bb zlib_decompress -n blood-deflate --bin "./out/zlib-blood" "./out/zlib-blood zd 3 6 ./.work/dump $FSTR" -n libdeflate --bin "./out/zlib-libdeflate" "./out/zlib-libdeflate zd 3 6 ./.work/dump $FSTR"
for lvl in 1 6 9; do
  run_bb "zlib_compress_l${lvl}" -n blood-deflate --bin "./out/zlib-blood" "./out/zlib-blood zc 1 $lvl - $FSTR" -n libdeflate --bin "./out/zlib-libdeflate" "./out/zlib-libdeflate zc 1 $lvl - $FSTR"
done
run_bb aa_control -n blood-a --bin "./out/zlib-blood" "./out/zlib-blood zd 1 6 ./.work/dump $FSTR" -n blood-b --bin "./out/zlib-blood" "./out/zlib-blood zd 1 6 ./.work/dump $FSTR"
