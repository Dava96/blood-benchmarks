#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
cd "$SCRIPT_DIR"
export LC_ALL=C TZ=UTC BLOOD_CPU="${BLOOD_CPU:-x86-64-v3}" BLOOD_STD_STORE=0 BLOOD_OBJ_CACHE=0

BLOOD_BIN="${BLOOD_BIN:-blood}"
BLOOD_REPO="${BLOOD_REPO:-}"
CORPUS_DIR="${CORPUS_DIR:-}"
# Set BROTLI_SRC=/path/to/brotli to use a local google/brotli source tree
# (matching zlib/run.sh's LIBDEFLATE_SRC). When unset, the pinned release
# tarball below is downloaded, SHA-256 verified, and built statically with
# -O3 -march=x86-64-v3 -DNDEBUG instead of linking distro -lbrotlidec (do not
# silently fall back to the distro baseline x86-64 shared library).
BROTLI_VER="1.2.1"
BROTLI_URL="https://github.com/google/brotli/archive/refs/tags/v${BROTLI_VER}.tar.gz"
BROTLI_SHA256="98d35d11a78dc453aebb7d10c3748f3f73ff78c8267c0dc697b8631f67bf7e8f"
BROTLI_SRC="${BROTLI_SRC:-}"
WORK_DIR="${WORK_DIR:-$SCRIPT_DIR/.work}"
BBENCH="${BBENCH:-bbench}"
BBENCH_PFX="${BBENCH_PFX:-}"
SKIP_BENCH="${SKIP_BENCH:-0}"
SKIP_BUILD="${SKIP_BUILD:-0}"
DECODE_ITERS="${DECODE_ITERS:-2}"
OUT_DIR="$SCRIPT_DIR/out"
RAW_DIR="$WORK_DIR/raw"
mkdir -p "$OUT_DIR" "$RAW_DIR" "$WORK_DIR/q1" "$WORK_DIR/q6" "$WORK_DIR/q11"
WORK_DIR_ABS="$(CDPATH='' cd -- "$WORK_DIR" && pwd)"

[ -n "$BLOOD_REPO" ] && [ -n "$CORPUS_DIR" ] || { echo "error: set BLOOD_REPO and CORPUS_DIR" >&2; exit 2; }

if [ "$SKIP_BUILD" != "1" ]; then
WS="$WORK_DIR/ws"
rm -rf "$WS" "$WORK_DIR/db"
mkdir -p "$WS/pkg" "$WS/bench"
cp -al "$BLOOD_REPO/std" "$WS/std"
cp -al "$BLOOD_REPO/pkg/brotli" "$WS/pkg/brotli"
cp blood/package.blood blood/main.blood "$WS/bench/"
cat > "$WS/workspace.blood" <<'EOF'
Workspace { members: ["std", "pkg/brotli", "bench"] }
EOF
(cd "$WS" && "$BLOOD_BIN" --db "$WORK_DIR/db" load --stage-only . && "$BLOOD_BIN" --db "$WORK_DIR/db" --frozen build --release brotlibench.main -o "$OUT_DIR/brotli-blood")

if [ -z "$BROTLI_SRC" ]; then
  BROTLI_TAR="$WORK_DIR/brotli-v${BROTLI_VER}.tar.gz"
  BROTLI_SRC="$WORK_DIR/brotli-${BROTLI_VER}"
  if [ ! -s "$BROTLI_TAR" ]; then
    curl -fsSL --retry 3 --max-time 60 "$BROTLI_URL" -o "$BROTLI_TAR"
  fi
  got_sha="$(sha256sum "$BROTLI_TAR" | awk '{print $1}')"
  if [ "$got_sha" != "$BROTLI_SHA256" ]; then
    echo "error: brotli tarball SHA-256 mismatch: got $got_sha, expected $BROTLI_SHA256" >&2
    rm -f "$BROTLI_TAR"
    exit 1
  fi
  if [ ! -f "$BROTLI_SRC/c/dec/decode.c" ]; then
    rm -rf "$BROTLI_SRC"
    tar -xzf "$BROTLI_TAR" -C "$WORK_DIR"
  fi
elif [ ! -f "$BROTLI_SRC/c/dec/decode.c" ] || [ ! -f "$BROTLI_SRC/c/include/brotli/decode.h" ]; then
  echo "error: BROTLI_SRC ($BROTLI_SRC) does not look like a google/brotli source tree" >&2
  exit 2
fi

BROTLI_BUILD="$WORK_DIR_ABS/brotli-build"
BROTLI_STAMP="${CC:-clang}|$(CDPATH='' cd -- "$BROTLI_SRC" && pwd)"
if [ ! -f "$BROTLI_BUILD/libbrotlidec.a" ] || [ ! -f "$BROTLI_BUILD/libbrotlienc.a" ] || [ ! -f "$BROTLI_BUILD/libbrotlicommon.a" ] || [ "$(cat "$BROTLI_BUILD/.stamp" 2>/dev/null || true)" != "$BROTLI_STAMP" ]; then
  rm -rf "$BROTLI_BUILD"
  mkdir -p "$BROTLI_BUILD/obj/common" "$BROTLI_BUILD/obj/dec" "$BROTLI_BUILD/obj/enc"
  (
    cd "$BROTLI_SRC"
    for comp in common dec enc; do
      for f in "c/$comp"/*.c; do
        "${CC:-clang}" -O3 -march=x86-64-v3 -DNDEBUG -Ic/include -c "$f" -o "$BROTLI_BUILD/obj/$comp/$(basename "$f" .c).o"
      done
      ar rcs "$BROTLI_BUILD/libbrotli${comp}.a" "$BROTLI_BUILD/obj/$comp"/*.o
    done
  )
  printf '%s\n' "$BROTLI_STAMP" > "$BROTLI_BUILD/.stamp"
fi
"${CC:-clang}" -O3 -march=x86-64-v3 -DNDEBUG -I"$BROTLI_SRC/c/include" c/main.c \
  "$BROTLI_BUILD/libbrotlidec.a" "$BROTLI_BUILD/libbrotlienc.a" "$BROTLI_BUILD/libbrotlicommon.a" \
  -lm -o "$OUT_DIR/brotli-c"

for b in brotli-blood brotli-c; do
  z="$(objdump -d "$OUT_DIR/$b" | grep -c '%zmm' || true)"
  [ "$z" -eq 0 ] || { echo "error: $b has $z %zmm" >&2; exit 1; }
done
echo "ok: 0 %zmm"

mapfile -t FILES < <(find "$CORPUS_DIR" -maxdepth 1 -type f | sort)
[ "${#FILES[@]}" -gt 0 ] || { echo "error: no corpus files found in $CORPUS_DIR" >&2; exit 2; }

cat > "$WORK_DIR/ref-fnv.c" <<'EOF'
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    uint64_t h = 14695981039346656037ULL;
    size_t total = 0;
    static unsigned char buf[1 << 20];
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (!f) { perror(argv[i]); return 2; }
        for (;;) {
            size_t n = fread(buf, 1, sizeof(buf), f);
            for (size_t j = 0; j < n; j++) {
                h ^= (uint64_t)buf[j];
                h *= 1099511628211ULL;
            }
            total += n;
            if (n < sizeof(buf)) {
                if (ferror(f)) { perror(argv[i]); fclose(f); return 2; }
                break;
            }
        }
        fclose(f);
    }
    printf("ok in=%zu out=%zu fnv=%016llx\n", total, total, (unsigned long long)h);
    return 0;
}
EOF
"${CC:-clang}" -O3 -DNDEBUG "$WORK_DIR/ref-fnv.c" -o "$WORK_DIR/ref-fnv"

REF_FILES=()
for f in "${FILES[@]}"; do
  REF_FILES+=("$("$WORK_DIR/ref-fnv" "$f")")
done
REF_ALL="$("$WORK_DIR/ref-fnv" "${FILES[@]}")"

VDIR="$WORK_DIR/verify"
mkdir -p "$VDIR"
for q in 1 6; do
  need_enc=0
  for i in "${!FILES[@]}"; do
    if [ ! -f "$WORK_DIR/q${q}/in${i}.br" ]; then
      need_enc=1
      break
    fi
  done
  if [ "$need_enc" -eq 1 ]; then
    rm -f "$WORK_DIR/q${q}"/in*.br
    "$OUT_DIR/brotli-c" enc "$q" "$WORK_DIR/q${q}" "${FILES[@]}"
  fi
  for i in "${!FILES[@]}"; do
    ln -sf "$WORK_DIR_ABS/q${q}/in${i}.br" "$VDIR/in0.br"
    want="${REF_FILES[$i]}"
    for mode in d_reuse d_fresh; do
      DB="$("$OUT_DIR/brotli-blood" "$mode" 1 "$VDIR" "${FILES[$i]}")"
      DC="$("$OUT_DIR/brotli-c" "$mode" 1 "$VDIR" "${FILES[$i]}")"
      if [ "$DB" != "$want" ] || [ "$DC" != "$want" ]; then
        echo "error: q${q} $mode mismatch on ${FILES[$i]}: want=($want) blood=($DB) c=($DC)" >&2
        exit 1
      fi
    done
  done
  for mode in d_reuse d_fresh; do
    DB="$("$OUT_DIR/brotli-blood" "$mode" 1 "$WORK_DIR/q${q}" "${FILES[@]}")"
    DC="$("$OUT_DIR/brotli-c" "$mode" 1 "$WORK_DIR/q${q}" "${FILES[@]}")"
    if [ "$DB" != "$REF_ALL" ] || [ "$DC" != "$REF_ALL" ]; then
      echo "error: q${q} $mode full-corpus mismatch: want=($REF_ALL) blood=($DB) c=($DC)" >&2
      exit 1
    fi
  done
  echo "ok: q${q} parity verified on all ${#FILES[@]} files + full corpus ($REF_ALL)"
done
rm -rf "$VDIR"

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
for q in 1 6; do
  run_bb "decode_reuse_q${q}" -n blood-brotli --bin "./out/brotli-blood" "./out/brotli-blood d_reuse $DECODE_ITERS ./.work/q${q} $FSTR" -n libbrotlidec --bin "./out/brotli-c" "./out/brotli-c d_reuse $DECODE_ITERS ./.work/q${q} $FSTR"
  run_bb "decode_fresh_q${q}" -n blood-brotli --bin "./out/brotli-blood" "./out/brotli-blood d_fresh $DECODE_ITERS ./.work/q${q} $FSTR" -n libbrotlidec --bin "./out/brotli-c" "./out/brotli-c d_fresh $DECODE_ITERS ./.work/q${q} $FSTR"
done
# Match A/A pass count (DECODE_ITERS) with the timed decode runs across both arms.
run_bb aa_control -n blood-a --bin "./out/brotli-blood" "./out/brotli-blood d_reuse $DECODE_ITERS ./.work/q6 $FSTR" -n blood-b --bin "./out/brotli-blood" "./out/brotli-blood d_reuse $DECODE_ITERS ./.work/q6 $FSTR"
run_bb aa_control_c -n libbrotlidec-a --bin "./out/brotli-c" "./out/brotli-c d_reuse $DECODE_ITERS ./.work/q6 $FSTR" -n libbrotlidec-b --bin "./out/brotli-c" "./out/brotli-c d_reuse $DECODE_ITERS ./.work/q6 $FSTR"
