#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
cd "$SCRIPT_DIR"
export LC_ALL=C TZ=UTC BLOOD_CPU="${BLOOD_CPU:-x86-64-v3}" BLOOD_STD_STORE=0 BLOOD_OBJ_CACHE=0

BLOOD_BIN="${BLOOD_BIN:-blood}"
BLOOD_REPO="${BLOOD_REPO:-}"
CORPUS_DIR="${CORPUS_DIR:-}"
LZ4_SRC="${LZ4_SRC:-}"
WORK_DIR="${WORK_DIR:-$SCRIPT_DIR/.work}"
BBENCH="${BBENCH:-bbench}"
BBENCH_PFX="${BBENCH_PFX:-}"
SKIP_BENCH="${SKIP_BENCH:-0}"
SKIP_BUILD="${SKIP_BUILD:-0}"
OUT_DIR="$SCRIPT_DIR/out"
RAW_DIR="$WORK_DIR/raw"
DUMP="$WORK_DIR/dump"
mkdir -p "$OUT_DIR" "$RAW_DIR" "$DUMP"

[ -n "$BLOOD_REPO" ] || { echo "error: set BLOOD_REPO" >&2; exit 2; }
[ -n "$CORPUS_DIR" ] || { echo "error: set CORPUS_DIR (Silesia-12 directory)" >&2; exit 2; }

if [ -z "$LZ4_SRC" ]; then
  LZ4_SRC="$WORK_DIR/lz4-1.10.0"
  if [ ! -f "$LZ4_SRC/lib/lz4.c" ]; then
    mkdir -p "$WORK_DIR"
    curl -fsSL https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz | tar -xz -C "$WORK_DIR"
  fi
fi

if [ "$SKIP_BUILD" != "1" ]; then
WS="$WORK_DIR/ws"
rm -rf "$WS" "$WORK_DIR/db"
mkdir -p "$WS/pkg" "$WS/bench"
cp -al "$BLOOD_REPO/std" "$WS/std"
cp -al "$BLOOD_REPO/pkg/lz4" "$WS/pkg/lz4"
cp blood/package.blood blood/main.blood "$WS/bench/"
cat > "$WS/workspace.blood" <<'EOF'
Workspace { members: ["std", "pkg/lz4", "bench"] }
EOF
(cd "$WS" && "$BLOOD_BIN" --db "$WORK_DIR/db" load --stage-only . && "$BLOOD_BIN" --db "$WORK_DIR/db" --frozen build --release lz4bench.main -o "$OUT_DIR/lz4-blood")
"${CC:-clang}" -O3 -march=x86-64-v3 -DNDEBUG -I"$LZ4_SRC/lib" c/main.c "$LZ4_SRC/lib/lz4.c" "$LZ4_SRC/lib/lz4frame.c" "$LZ4_SRC/lib/lz4hc.c" "$LZ4_SRC/lib/xxhash.c" -o "$OUT_DIR/lz4-c"

for b in lz4-blood lz4-c; do
  z="$(objdump -d "$OUT_DIR/$b" | grep -c '%zmm' || true)"
  [ "$z" -eq 0 ] || { echo "error: $b has $z %zmm" >&2; exit 1; }
done
echo "ok: 0 %zmm"

mapfile -t FILES < <(LC_ALL=C ls -1 "$CORPUS_DIR" | sort | sed "s|^|$CORPUS_DIR/|")
[ "${#FILES[@]}" -eq 12 ] || { echo "error: expected 12 Silesia files, got ${#FILES[@]}" >&2; exit 2; }

# Pre-generate C blocks/frames + linked 64 KiB frames and verify cross-library parity
"$OUT_DIR/lz4-c" dump_c 1 "$DUMP" "${FILES[@]}"
"$OUT_DIR/lz4-c" bc 1 - "${FILES[@]}" 2>"$WORK_DIR/sz_c_bc.txt" >/dev/null
"$OUT_DIR/lz4-blood" bc 1 "$DUMP" "${FILES[@]}" 2>"$WORK_DIR/sz_b_bc.txt" >/dev/null
"$OUT_DIR/lz4-c" verify_b 1 "$DUMP" "${FILES[@]}"
"$OUT_DIR/lz4-c" fc 1 "$DUMP" "${FILES[@]}" 2>"$WORK_DIR/sz_c_fc.txt" >/dev/null
"$OUT_DIR/lz4-blood" fc 1 "$DUMP" "${FILES[@]}" 2>"$WORK_DIR/sz_b_fc.txt" >/dev/null
"$OUT_DIR/lz4-c" verify_f 1 "$DUMP" "${FILES[@]}"
"$OUT_DIR/lz4-c" gen_linked 1 "$DUMP" "${FILES[@]}"
"$OUT_DIR/lz4-blood" verify_lnk 1 "$DUMP" "${FILES[@]}"
DB="$("$OUT_DIR/lz4-blood" bd_pre 1 "$DUMP" "${FILES[@]}")"
DC="$("$OUT_DIR/lz4-c" bd_pre 1 "$DUMP" "${FILES[@]}")"
[ "$DB" = "$DC" ] || { echo "error: bd_pre mismatch: $DB vs $DC" >&2; exit 1; }
FB="$("$OUT_DIR/lz4-blood" fd_pre 1 "$DUMP" "${FILES[@]}")"
FC="$("$OUT_DIR/lz4-c" fd_pre 1 "$DUMP" "${FILES[@]}")"
[ "$FB" = "$FC" ] || { echo "error: fd_pre mismatch: $FB vs $FC" >&2; exit 1; }
echo "ok: bd_pre ($DB) fd_pre ($FB)"
cat "$WORK_DIR/sz_b_bc.txt" "$WORK_DIR/sz_c_bc.txt" "$WORK_DIR/sz_b_fc.txt" "$WORK_DIR/sz_c_fc.txt"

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
run_bb block_decompress -n blood-lz4 --bin "./out/lz4-blood" "./out/lz4-blood bd_pre 10 ./.work/dump $FSTR" -n liblz4-1.10.0 --bin "./out/lz4-c" "./out/lz4-c bd_pre 10 ./.work/dump $FSTR"
run_bb block_compress -n blood-lz4 --bin "./out/lz4-blood" "./out/lz4-blood bc 3 - $FSTR" -n liblz4-1.10.0 --bin "./out/lz4-c" "./out/lz4-c bc 3 - $FSTR"
run_bb frame_decompress -n blood-lz4 --bin "./out/lz4-blood" "./out/lz4-blood fd_pre 5 ./.work/dump $FSTR" -n liblz4-1.10.0 --bin "./out/lz4-c" "./out/lz4-c fd_pre 5 ./.work/dump $FSTR"
run_bb frame_compress -n blood-lz4 --bin "./out/lz4-blood" "./out/lz4-blood fc 2 - $FSTR" -n liblz4-1.10.0 --bin "./out/lz4-c" "./out/lz4-c fc 2 - $FSTR"
run_bb aa_control -n blood-a --bin "./out/lz4-blood" "./out/lz4-blood bd_pre 5 ./.work/dump $FSTR" -n blood-b --bin "./out/lz4-blood" "./out/lz4-blood bd_pre 5 ./.work/dump $FSTR"