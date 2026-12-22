# `float-url` — Build & Reproducibility Guide

End-to-end (read file once, parse every line, verify exact digest) comparison of Blood `0.0.12` stdlib parsers (`std.num.parse_f64_bytes` and `std.url.parse`, zero `unsafe`) against `fast_float`, glibc `strtod`, and `ada-url`.

> **Status: `NEEDS_RERUN` (`1.15×` win headline withdrawn).**
> - In the recorded `v0.0.12` receipts (`results/v0.0.12/float-parse.json` and `results/v0.0.12/url-parse.json`), **every** rival comparison is marked **`Inconclusive`** (`Noisy` or `Bimodal`) by `bbench`. Both ran with `locked = false`, `max_load = 2`, and no PMU counters; `url-parse` ran at `load_1m = 0.60` (above the `0.5` cap).
> - On `float-parse`, the withdrawn `1.15×` headline compared the lower ThinLTO median (`60.918 ms`) against `fast_float (stream)` (`69.891 ms`), even though `bbench`'s paired ThinLTO-vs-release ratio is `1.005` (`Inconclusive (Noisy)`) and `release` is `69.066 ms` (CV `15.4%`).
> - On `url-parse`, all rival rows are likewise `Inconclusive` (including the `1.31×` thin-vs-thin median ratio). Both workloads require a quiet, locked `v0.0.13` rerun (`bbench --hw --lock --order abba --runs 20 --warmup 5 --max-load 0.5`) with one pre-declared Blood build per comparison, plus real float corpora (`canada.txt`, `mesh.txt`) and parse-only timing alongside end-to-end.
>
> **Component-hash parity upgrade (post-`v0.0.12`):** Both `url/blood/main.blood` and `url/cpp/main.cpp` now compute **length-framed 64-bit FNV-1a digests over the actual parsed bytes of all 8 URL components** (`scheme`, `username`, `password`, `host`, `port`, `path`, `query`, `fragment`) plus a combined `hash`, replacing the old `v0.0.12` summed-length check (which omitted `username`, `password`, and `fragment` and could hide equal-length parsing errors).
> - Canonical form shared by both harnesses: bare `scheme` (trailing `:` stripped), `userinfo` split at the first `:` into `username`/`password`, lowercased `host` without port (`get_hostname()` in `ada-url`), ASCII decimal non-default `port` (omitting `http`/`ws` `80`, `https`/`wss` `443`, `ftp` `21`), `path` (`/` for empty `http`/`https` authority path), bare `query` (leading `?` stripped; `None` and `Some("")` both hash as empty), and bare `fragment` (leading `#` stripped; `None` and `Some("")` both hash as empty). Raw component bytes are hashed as returned by each parser without masking percent-encoding differences (for example, a literal `:` in a password stays `:` in RFC 3986 `std.url` and becomes `%3A` in WHATWG `ada-url`, changing `pass`).
>
> **Fairness note:** `float-parse` compares equivalent IEEE-754 double parsing. `url-parse` is **not equivalent work (RFC 3986 subset vs WHATWG)**: Blood's `std.url.parse` skips dot-segment collapsing, IDNA/punycode, legacy IPv4 normalization, and percent-encoding normalization (while normalizing empty `http`/`https` paths to `/` and validating UTF-8); `ada-url` implements the full WHATWG URL Standard, and `data/generated/urls.txt` omits dot-segments, backslashes, and raw non-ASCII. See `bench.toml` for details.

## Historical `v0.0.12` Receipt Summary (`NEEDS_RERUN` — all rival rows inconclusive)

Preserved verbatim from `results/v0.0.12/float-parse.json` (20 ABBA runs, `load_1m = 0.49`, `locked = false`) and `results/v0.0.12/url-parse.json` (20 ABBA runs, `load_1m = 0.60`, `locked = false`, recorded **before** the component-hash upgrade):

| Workload | Variant | Median (ms) | CV (%) | `bbench` paired verdict vs baseline |
|---|---|---:|---:|---|
| `float-parse` | `blood-0.0.12 (release)` | 69.066 | 15.4 | Baseline |
| `float-parse` | `blood-0.0.12 (release+thin)` | 60.918 | 12.2 | Inconclusive (Noisy, ratio 1.005) |
| `float-parse` | `fast_float v9.0.1 (memchr)` | 70.128 | 28.4 | Inconclusive (Bimodal) |
| `float-parse` | `fast_float v9.0.1 (stream)` | 69.891 | 17.4 | Inconclusive (Noisy) |
| `float-parse` | `glibc strtod` | 284.062 | 17.6 | Inconclusive (Bimodal) |
| `url-parse` | `blood-0.0.12 (chunked, release)` | 90.588 | 18.1 | Baseline |
| `url-parse` | `blood-0.0.12 (chunked, release+thin)` | 78.756 | 14.1 | Inconclusive (Noisy) |
| `url-parse` | `blood-0.0.12 (read_text, release+thin)` | 99.262 | 19.2 | Inconclusive (Noisy) |
| `url-parse` | `ada-url v4.1.1 (aggregator)` | 115.443 | 24.7 | Inconclusive (Bimodal) |
| `url-parse` | `ada-url v4.1.1 (aggregator, thin)` | 103.037 | 13.6 | Inconclusive (Bimodal) |
| `url-parse` | `ada-url v4.1.1 (url)` | 143.522 | 15.8 | Inconclusive (Bimodal) |

## Environment

| Component | Version / Flag |
|---|---|
| Target CPU | `x86-64-v3` (`0 %zmm` in Blood and C++ binaries) |
| Blood | `0.0.12` (`#c289a641`, store vintage `#6d46aeab`), `BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3` |
| C++ compiler | `clang++-23` (`Ubuntu clang version 23.1.6`) |
| Linker (thin LTO) | `lld` (`-fuse-ld=lld`) |
| C / C++ runtime | `glibc 2.39-0ubuntu8.9`, `libstdc++6 14.2.0-4ubuntu2~24.04.1` |
| Allocators | Blood default (`std/rt_slab.blood` 16 KiB thread-local slab allocator for 32/64 B classes unless `BLOOD_RT_NOCACHE=1`, over `libc.so.6`) vs `glibc 2.39 malloc` (C++) |

Run all commands below from `benches/float-url/`.

## 1. Fetch vendored C++ singleheaders

`vendor/` and `bin/` are git-ignored. Fetch the exact pinned upstream releases:

- **`fast_float` `v9.0.1`** — repo `https://github.com/fastfloat/fast_float`, tag commit `dd25733fc73159330a883da357632ca517e17703`
- **`ada-url` `v4.1.1`** — repo `https://github.com/ada-url/ada`, release archive `singleheader.zip` (`ada.h`, `ada.cpp`, `ada_c.h`)

```sh
mkdir -p bin vendor/fast_float/include/fast_float vendor/ada

# fast_float v9.0.1 single-header release asset
curl -fsSL \
  https://github.com/fastfloat/fast_float/releases/download/v9.0.1/fast_float.h \
  -o vendor/fast_float/include/fast_float/fast_float.h

# ada-url v4.1.1 single-header release archive
curl -fsSL \
  https://github.com/ada-url/ada/releases/download/v4.1.1/singleheader.zip \
  -o vendor/ada-singleheader.zip
unzip -qo vendor/ada-singleheader.zip -d vendor/ada
```

Verify SHA-256 digests:

```sh
sha256sum -c <<'EOF'
2ddd7c80bd601c65a55d4dff9a82791f030df877311af2c56d12fe21603ba97e  vendor/fast_float/include/fast_float/fast_float.h
d87de673260243306f2a20d3a761de7cca8119b9491ac6b4ccdb3c88d731ef5c  vendor/ada-singleheader.zip
99fa32a2e31a61e17598775d9166d7e5b7e648b31e5f4b3b27de59dfb2951bf3  vendor/ada/ada.h
e693ea65504493eda3a8bbdd0453819256dcace6a50a0f46a8ab1db330f2e98a  vendor/ada/ada.cpp
EOF
```

(Alternatively, `fast_float` may be cloned at tag `v9.0.1`: `git clone --depth 1 --branch v9.0.1 https://github.com/fastfloat/fast_float vendor/fast_float` and verified against `dd25733fc73159330a883da357632ca517e17703`.)

## 2. Generate deterministic input corpora

```sh
python3 data/gen.py data/generated
sha256sum -c <<'EOF'
b5c7dcf6571ba47a91649d90f670a20d9b1465f9ef98c7b1f4e77acf17d54e6d  data/generated/floats.txt
e75f02c8add30c15ad7a7b167ecd0060b51d4292f0e14092915a2a2e94004bf6  data/generated/urls.txt
EOF
```

### Optional real-world & hard float corpora

Default `data/gen.py` output is unchanged. To fetch Daniel Lemire's real-world `canada.txt` and `mesh.txt` (from `lemire/simple_fastfloat_benchmark`, SHA-256 verified) or generate the deterministic 500K hard float corpus (`floats_hard.txt`: 40% `>19-digit` exact midpoint/near-midpoint tie-breakers, 20% 20–38 digit decimals, 40% uniform 17-digit floats in `[0, 1)`):

```sh
./data/fetch_real.sh data/generated
python3 data/gen.py --hard data/generated
sha256sum -c <<'EOF'
157834558e841b454a507d76f1744136afb192db4006a532205bb5defcbe93a0  data/generated/canada.txt
8d2adfc655583b7259c18de73f9b0833cdec9fa60b369208e4e0fd034797d341  data/generated/mesh.txt
f09b505966422e3b1e366313cd78b0efd89343014574aea1ab3623758aab448b  data/generated/floats_hard.txt
EOF
```

Both Blood and C++ float drivers accept any file path plus optional `--parse-only` (prints monotonic parse-only `ns_per_float` and `mb_per_s` to `stderr` after file load, keeping `stdout` unchanged) and `--iters N` (repeats parsing `N` times on the already-loaded buffer; default `1`).

## 3. Build Blood binaries

```sh
export BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3

# float-parse
(cd float/blood && blood load . && \
  blood build float_bench.main --release -o ../../bin/float_blood_rel && \
  blood build float_bench.main --release --lto=thin -o ../../bin/float_blood_thin)

# url-parse
(cd url/blood && blood load . && \
  blood build url_bench.main --release -o ../../bin/url_blood_rel && \
  blood build url_bench.main --release --lto=thin -o ../../bin/url_blood_thin)
```

## 4. Build C++ rivals (including `bin/ada.o`)

### `float-parse`

```sh
clang++-23 -O3 -march=x86-64-v3 -std=c++17 -DUSE_FAST_FLOAT \
  -Ivendor/fast_float/include float/cpp/main.cpp -o bin/float_fast_float

clang++-23 -O3 -march=x86-64-v3 -std=c++17 -DUSE_FAST_FLOAT -DFAST_FLOAT_STREAM \
  -Ivendor/fast_float/include float/cpp/main.cpp -o bin/float_fast_float_stream

clang++-23 -O3 -march=x86-64-v3 -std=c++17 \
  float/cpp/main.cpp -o bin/float_strtod
```

### `url-parse`

Compile the reusable `ada-url` object `bin/ada.o` once (linked by both `ada::url_aggregator` and `ada::url` non-LTO binaries), and compile `ada.cpp` directly alongside `url/cpp/main.cpp` for ThinLTO:

```sh
# Shared non-LTO object
clang++-23 -O3 -march=x86-64-v3 -std=c++20 -c vendor/ada/ada.cpp -o bin/ada.o

# ada::url_aggregator (default, non-LTO)
clang++-23 -O3 -march=x86-64-v3 -std=c++20 \
  -Ivendor/ada url/cpp/main.cpp bin/ada.o -o bin/url_ada

# ada::url_aggregator (ThinLTO via lld)
clang++-23 -O3 -march=x86-64-v3 -std=c++20 -flto=thin -fuse-ld=lld \
  -Ivendor/ada url/cpp/main.cpp vendor/ada/ada.cpp -o bin/url_ada_thin

# ada::url (split-string representation, non-LTO)
clang++-23 -O3 -march=x86-64-v3 -std=c++20 -DUSE_ADA_URL_SPLIT \
  -Ivendor/ada url/cpp/main.cpp bin/ada.o -o bin/url_ada_split
```

## 5. Check, test, lint, and verify

```sh
(cd float/blood && blood check . && blood lint .)
(cd url/blood && blood check . && blood lint . && blood test main.blood)

# Expected float stdout (default synthetic): count=2000000 xor=5c110f6cea553dbc sum=a3edabd2dfc01758
# Optional corpora (single pass):
#   canada.txt:      count=111126 xor=8030ae2ee7885824 sum=aef80b9e01dff6f8
#   mesh.txt:        count=73019 xor=4020d54cdffff7f2 sum=3465354ddfcc09a6
#   floats_hard.txt: count=500000 xor=fd8d9d8c2903ef3d sum=42c1fc33ad19332f
BLOOD_RT_SCRUB=1 ./bin/float_blood_rel data/generated/floats.txt
./bin/float_fast_float data/generated/floats.txt

# Expected url stdout (length-framed 64-bit FNV-1a over all 8 parsed components; SHA-256 14fe2088360018901bb533ee07dc9b18e3bf0a48baccd9cddd0dee8319be85a0):
# count=500000 hash=7bc62941c5a5be38 scheme=c775a69cb9c2a525 user=ed0fae7324e709a5 pass=ed0fae7324e709a5 host=fd533ae3484314a6 port=36ba0fc258a83d90 path=c62dd0847d4a3358 query=264842e7bd077407 frag=14577d378f5c213b
BLOOD_RT_SCRUB=1 ./bin/url_blood_rel data/generated/urls.txt
./bin/url_ada data/generated/urls.txt
./bin/url_ada_split data/generated/urls.txt
```

## Receipts

- `results/v0.0.12/float-parse.json` (historical, `NEEDS_RERUN`: all rival rows inconclusive; `1.15×` headline withdrawn)
- `results/v0.0.12/url-parse.json` (historical, `NEEDS_RERUN`: all rival rows inconclusive; recorded before the component-hash parity upgrade)
