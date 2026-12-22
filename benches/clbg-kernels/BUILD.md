# `clbg-kernels` — Build & Fairness Notes

Strict 1:1 naive single-threaded ports of five [Computer Language Benchmarks Game (CLBG)](https://benchmarksgame-team.pages.debian.net/benchmarksgame/) kernels in zero-`unsafe` Blood `0.0.12` versus `clang-23 -O3` C.

## Important Caveats (Read First)

1. **Smaller `N` values than CLBG standard defaults:** every kernel runs at a scaled-down default `N` so interleaved ABBA runs stay quick. Do not compare wall-clock numbers directly against CLBG website tables without passing the full CLBG `N` as `argv[1]`.
2. **Naive single-thread variants only:** each kernel is a direct, single-threaded, 1:1 implementation matched between Blood and C. These are **not** CLBG's fastest leaderboard entries (no manual SIMD intrinsics, no multithreading, and no custom user-level arena/bump allocator in `binary-trees`).
   - **Default runtime allocator:** Blood's default allocator uses `std/rt_slab.blood` (a 16 KiB thread-local slab/free-list allocator for 32/64 B classes, functionally a built-in pool unless `BLOOD_RT_NOCACHE=1`) over `libc.so.6`, whereas C uses `glibc 2.39 malloc`.
3. **`binary-trees` node size (24 B `Node` cell in `v0.0.17` vs C's 16 B `malloc` node):** both implementations allocate one node per tree vertex including leaves (`2^(d + 1) - 1` allocations per tree, matching CLBG's no-leaf-elision rule). In `v0.0.17`, Blood's direct recursive `enum Tree { Empty, Node { left: Tree, right: Tree } }` allocates a **24 B** cell (8 B `CELL_HEADER` + two 8 B child pointers) via `std/rt_slab.blood`, compared to C's **16 B** raw `struct Node { Node *left; Node *right; }` from `malloc`. *(In the archived `v0.0.12` capture below, cells were 48 B with an atomic RC header.)*

| Kernel | Default `N` here | CLBG standard `N` | C flags | Receipt |
|---|---:|---:|---|---|
| `nbody` | `5_000_000` | `50_000_000` | `clang-23 -O3 -march=x86-64-v3 -lm` (see FMA note) | `results/v0.0.12/clbg-nbody.json` |
| `spectral-norm` | `2_500` | `5_500` | `clang-23 -O3 -march=x86-64-v3 -lm` | `results/v0.0.12/clbg-spectral-norm.json` |
| `fannkuch-redux` | `10` | `12` | `clang-23 -O3 -march=x86-64-v3 -lm` | `results/v0.0.12/clbg-fannkuch-redux.json` |
| `mandelbrot` | `4_000` | `16_000` | `clang-23 -O3 -march=x86-64-v3 -ffp-contract=off -lm` | `results/v0.0.12/clbg-mandelbrot.json` |
| `binary-trees` | `16` | `21` | `clang-23 -O3 -march=x86-64-v3 -lm` | `results/v0.0.12/clbg-binary-trees.json` |

Combined summary receipt: `results/v0.0.12/clbg-kernels.json`.

### Floating-Point Contraction (FMA) Notes

- **`mandelbrot`:** `clang-23 -O3` with default FMA contraction flips boundary pixel bits at `N=200` and `N=4000`. The C rival is compiled with `-ffp-contract=off` so its PBM P4 output matches Blood `0.0.12` and the canonical CLBG IEEE-754 formula byte-for-bit.
- **`nbody`:** both Blood and C use the matched Structure-of-Arrays (`[f64; 5]`) layout with the seven `f64[5]` arrays hoisted into locals across the step loop (`advance_steps`). The primary C rival is `clang-23 -O3 -march=x86-64-v3 -lm` (`172.58 ms` in the historical `v0.0.12` receipt, 60 FMA instructions, parity-passing to 9 decimal places), while strict-IEEE Blood (`nbody/main.blood`) emits 0 FMA (`190.77 ms` thin-LTO in `v0.0.12`, 8× `vsqrtpd`, 0 `%zmm`). Under strict `-ffp-contract=off`, C SoA ran in `403.76 ms` before hoisting the local arrays across the step loop (recorded in `results/v0.0.12/clbg-nbody.json`).

### CLI Contract

Each Blood kernel accepts an optional unsigned integer `N` as its first argument. Omitting `N` uses the default `N` shown above; passing a malformed or out-of-range value prints an error to stderr and exits with status `2`.

## Build

Run from `benches/clbg-kernels/`:

```sh
export BLOOD_CPU=x86-64-v3 BLOOD_JOBS=3
mkdir -p bin

for k in binary-trees fannkuch-redux mandelbrot nbody spectral-norm; do
  entry="$(printf '%s' "$k" | tr '-' '_').main"
  (cd "$k" && blood load . && \
    blood build --release "$entry" -o "../bin/${k}-blood" && \
    blood build --release --lto=thin "$entry" -o "../bin/${k}-blood-thin")
done

# C rivals (per-kernel flags)
clang-23 -O3 -march=x86-64-v3                  nbody/c/main.c          -lm -o bin/nbody-c
clang-23 -O3 -march=x86-64-v3 -ffp-contract=off nbody/c/main.c         -lm -o bin/nbody-c-nofma
clang-23 -O3 -march=x86-64-v3                  spectral-norm/c/main.c  -lm -o bin/spectral-norm-c
clang-23 -O3 -march=x86-64-v3 -ffp-contract=off spectral-norm/c/main.c -lm -o bin/spectral-norm-c-nofma
clang-23 -O3 -march=x86-64-v3                  fannkuch-redux/c/main.c -lm -o bin/fannkuch-redux-c
clang-23 -O3 -march=x86-64-v3 -ffp-contract=off mandelbrot/c/main.c    -lm -o bin/mandelbrot-c-nofma
clang-23 -O3 -march=x86-64-v3                  binary-trees/c/main.c   -lm -o bin/binary-trees-c
```

## Check, Lint, Parity, and Scrub

```sh
for k in binary-trees fannkuch-redux mandelbrot nbody spectral-norm; do
  (cd "$k" && blood check . && blood lint .)
done

# Parity (Blood vs C)
diff -u <(./bin/nbody-blood 5000000)         <(./bin/nbody-c 5000000)
diff -u <(./bin/spectral-norm-blood 2500)    <(./bin/spectral-norm-c 2500)
diff -u <(./bin/fannkuch-redux-blood 10)     <(./bin/fannkuch-redux-c 10)
cmp     <(./bin/mandelbrot-blood 4000)       <(./bin/mandelbrot-c-nofma 4000)
diff -u <(./bin/binary-trees-blood 16)       <(./bin/binary-trees-c 16)

# Allocator scrub check (small N)
BLOOD_RT_SCRUB=1 ./bin/nbody-blood 1000 >/dev/null
BLOOD_RT_SCRUB=1 ./bin/spectral-norm-blood 100 >/dev/null
BLOOD_RT_SCRUB=1 ./bin/fannkuch-redux-blood 7 >/dev/null
BLOOD_RT_SCRUB=1 ./bin/mandelbrot-blood 200 >/dev/null
BLOOD_RT_SCRUB=1 ./bin/binary-trees-blood 10 >/dev/null
```
