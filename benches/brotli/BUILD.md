# `brotli` — Brotli Decompression (`pkg/brotli`, decode-only)

Benchmarks Blood's zero-`unsafe`, zero-FFI RFC 7932 decoder (`pkg/brotli`) against `google/brotli` `libbrotlidec` on Silesia-12 compressed at quality 1 and quality 6. `pkg/brotli` is decode-only; `brotli-c` only links `libbrotlienc` to generate the `q1`/`q6` compressed inputs during setup.

## Rival build (`v0.1.0`+)

- `run.sh` downloads `google/brotli` `v1.2.1` (`https://github.com/google/brotli/archive/refs/tags/v1.2.1.tar.gz`, SHA-256 `98d35d11a78dc453aebb7d10c3748f3f73ff78c8267c0dc697b8631f67bf7e8f`), verifies its digest, compiles `c/common/*.c`, `c/dec/*.c`, and `c/enc/*.c` into static archives with `${CC:-clang} -O3 -march=x86-64-v3 -DNDEBUG`, and links `c/main.c` statically (plus `-lm`).
- Set `BROTLI_SRC=/path/to/brotli` to use a pre-fetched local source tree (matching `benches/zlib/run.sh`'s `LIBDEFLATE_SRC`). Do not silently fall back to the distro baseline `x86-64` `libbrotlidec.so` for matched-ISA `v0.1.0`+ runs (the historical `results/v0.0.15/brotli.json` receipt linked Ubuntu 24.04 distro `libbrotlidec 1.1.0`).
- Because `libbrotlidec.a` is linked statically into `out/brotli-c`, `objdump -d` scans both `brotli-blood` and the full `libbrotlidec` decoder for `0 %zmm`.

## Parity & A/A controls

- Before timing, `run.sh` ensures every `q1`/`q6` `in<i>.br` file is present, computes exact FNV-1a-64 + length reference digests directly from the raw uncompressed corpus files, and checks **every individual decoded file** plus the concatenated full corpus across both `d_reuse` and `d_fresh` for both `brotli-blood` and `brotli-c`.
- Timed runs and both A/A controls (`aa_control` for `blood-brotli` and `aa_control_c` for `libbrotlidec`, both on `d_reuse` at `q6`) share the same pass count (`DECODE_ITERS`, default `2`).

## Running

```sh
BLOOD_REPO=/path/to/blood CORPUS_DIR=/path/to/silesia ./run.sh
```

Set `SKIP_BENCH=1` to build and verify parity only, or `BROTLI_SRC=/path/to/brotli` for offline builds.
