# `image` — Image Codecs (`pkg/image`)

Benchmark suite comparing zero-`unsafe` pure-Blood `pkg/image` codecs (PNG, JPEG, WebP VP8 & VP8L, and GIF) against C rivals via `./run.sh` (set `BLOOD_REPO=/path/to/blood`). See `bench.toml` for suite metadata and fairness notes, and `results/v0.0.17/image.json` for the latest receipt.

## PNG decode rivals (`v0.1.0`+)

- PNG decode rivals for `v0.1.0`+ must include `ufoym/vio` (CRC+Adler on) and `zhaob1n/libqpng` (`verify_adler=true`) alongside `wuffs`, `libspng+zlib-ng`, Rust `png`, and `libpng-sys`.
- Drop `ui_4k` vs `libpng` as a headline due to system `zlib 1.3` 672:1 RLE.
