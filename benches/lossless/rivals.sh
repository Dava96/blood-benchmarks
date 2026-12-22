#!/usr/bin/env bash
# Linux/x86-64. Sources are verified by run.sh before extraction.
set -euo pipefail
read -ra flags <<<"$(jq -er .run.cflags manifest.json)"
flac=$(basename "$(jq -er .flac.url manifest.json)" .tar.xz)
av=$(basename "$(jq -er .ffv1.url manifest.json)" .tar.xz)
(
    cd "$flac"
    CFLAGS="${flags[*]}" ./configure --enable-static --disable-shared \
        --disable-ogg --disable-cpplibs --disable-programs --disable-examples --disable-doxygen-docs
    make -j"$JOBS" -C src/libFLAC libFLAC.la
)
(
    cd "$av"
    ./configure --cc="$CC" --extra-cflags="${flags[*]}" \
        --enable-static --disable-shared --disable-debug --disable-doc \
        --disable-autodetect --disable-network --disable-programs \
        --disable-avdevice --disable-avfilter --disable-avformat --disable-swscale \
        --disable-swresample --disable-everything --disable-avx512 --disable-avx512icl \
        --enable-encoder=ffv1 --enable-decoder=ffv1
    make -j"$JOBS" libavcodec/libavcodec.a libavutil/libavutil.a
)
driver=(-std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror "${flags[@]}")
"$CC" "${driver[@]}" -I"$flac/include" "$SUITE/c/flac.c" \
    "$flac/src/libFLAC/.libs/libFLAC.a" -lm -pthread -o flac-ref
"$CC" "${driver[@]}" -I"$av" "$SUITE/c/ffv1.c" \
    "$av/libavcodec/libavcodec.a" "$av/libavutil/libavutil.a" -lm -pthread -o ffv1-ref
