# BVR-41 Rivals Suite

> Latest receipt on disk: `results/v0.0.17/bvr41.json` (shared-VM `exploratory` tier; awaiting unified scoreboard ingestion and `sums.tsv` sync for 3 drifted rows).

## Reference Toolchain & Environment

- **Rust:** `rustc 1.100.0 (0ef1bc386 2026-11-09)` / `cargo 1.100.0 (3acc79c0c 2026-11-05)`
- **Blood reference commit:** `435357d485509b1b1041d2b73ba8272d1f6be987` (`blood-s51`, `Ubuntu clang 23.1.6`)
- **Reference OS / CPU:** Linux `6.12.115` `x86_64`, AMD EPYC 9554P (Zen 4, AVX2 + AVX-512 + SHA-NI, 32 MiB L3), glibc `2.39`, single pinned core via `taskset -c 2`.
- **Runners:** Pure POSIX `/bin/sh` (`awk`, `strip`, `sha256sum`/`shasum`, optional `taskset`). Zero Python.

---


## 2. `bvr41/` — 41-Row Blood-vs-Rust Suite

### Variants, Profiles, & Flags

| Binary | Source | Build Flags | Allocator | Description |
|---|---|---|---|---|
| `bvr_std` | `bvr41/std/src/main.rs` | `rustc --edition 2024 -C opt-level=3` (+ `-C target-cpu=...`) or `cargo build --release -p bvr_std` | glibc | Zero external crates: `std::collections::HashMap` (SipHash-1-3), `str::lines`, `to_string`/`parse`, `std::str::from_utf8`, `str::match_indices`, scalar BLAKE3 & FIPS 180-4 SHA-256 |
| `bvr_crates` | `bvr41/crates/` | `cargo build --release` (`opt-level=3`, `lto="thin"`, `codegen-units=1`, + `RUSTFLAGS`) | glibc | Best-in-class crates: `rustc-hash 2.1.4` (`FxHashMap`), `memchr 2.8.4`, `itoa 1.0.19`, `ryu 1.0.23`, `fast-float2 0.2.4`, `const-hex 1.20.0`, `blake3 1.8.9`, `sha2 0.10.9`, `simdutf8 0.1.5`, `aho-corasick 1.1.5`, `bumpalo 3.20.4`, `zstd 0.13.6` (C `libzstd`), plus diagnostic `ruzstd 0.7.3` & `serde_json 1.0.150` |
| `bvr_crates_mimalloc` | `bvr41/crates_mimalloc/` | `cargo build --release` (`opt-level=3`, `lto="thin"`, `codegen-units=1`, + `RUSTFLAGS`) | `mimalloc =0.1.52` | Identical 41-row best-in-class crate suite linked with `#[global_allocator] static GLOBAL: mimalloc::MiMalloc` |

Retired user-space instruction counts are read directly in-process via Linux `perf_event_open(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS, exclude_kernel | exclude_hv)` (`0` when unavailable or on macOS), matching Blood's `std.perf.InstCounter`.

### Building Blood's BVR-41 Binary (from `anomalyco/blood`)

```sh
mkdir -p $WORK/bvr-duel/repo $WORK/bvr-duel/bin
git -C /path/to/blood archive HEAD | tar -C $WORK/bvr-duel/repo -xf -
cp -a /path/to/store-s51 $WORK/bvr-duel/store && chmod -R u+w $WORK/bvr-duel/store

cd $WORK/bvr-duel/repo
/path/to/blood-s51 --db $WORK/bvr-duel/store load .
/path/to/blood-s51 --db $WORK/bvr-duel/store branch bvr-s51 main
/path/to/blood-s51 --db $WORK/bvr-duel/store --branch bvr-s51 edit --sync bench/bvr/suite.blood bench/bvr/suite_ext.blood
BLOOD_OBJ_CACHE=0 /path/to/blood-s51 --db $WORK/bvr-duel/store --branch bvr-s51 build bench.bvr.suite.main -o $WORK/bvr-duel/bin/suite_s51
```

### Running the BVR-41 Suite

```sh
cd bvr41

# Standard cargo build check (builds bvr_std, bvr_crates, bvr_crates_mimalloc)
cargo build --release

# Matched-ISA x86-64-v3 (Duel A — primary apples-to-apples comparison, 5 rotated passes x med5 on CPU 2)
TARGET_CPU=x86-64-v3 ./run.sh

# Default rustc baseline ISA (Duel B — generic x86-64 + runtime CPUID in crates)
TARGET_CPU=default ./run.sh

# Native CPU target (Duel C — e.g. Zen 4 -C target-cpu=native)
TARGET_CPU=native ./run.sh

# Interleaved 4-way Latin-square duel with a compiled Blood binary
BLOOD_BIN=$WORK/bvr-duel/bin/suite_s51 TARGET_CPU=x86-64-v3 ./run.sh
```

Every pass verifies all 41 `ROW` checksums (plus `EXTRA ruzstd_decompress` and `EXTRA json_serde`) against `bvr41/sums.tsv` and exits non-zero immediately on any mismatch.

---


### BVR-41 Caveats
1. **Target ISA (`x86-64-v3` vs `rustc` default `x86-64` vs runtime CPUID):** Blood's Linux `x86_64` release backend defaults to `-O3 -march=x86-64-v3`, while `rustc` defaults to baseline `x86-64` (SSE2). Comparing unadjusted default flags penalizes Rust on auto-vectorized floating-point/integer loops (`particles`, `nbody`, `vec_sum_i64`) and compile-time AVX2 in `const-hex`. Always treat `TARGET_CPU=x86-64-v3` (the default in `bvr41/run.sh`) as the primary matched-ISA comparison. Conversely, even under `-C target-cpu=x86-64-v3`, two Rust crates dispatch beyond `x86-64-v3` via runtime CPUID on Zen 4: `sha2 0.10.9` uses hardware SHA-NI (`sha256_16mb`) and `blake3 1.8.9` uses 16-way AVX-512 (`blake3_16mb`), whereas Blood emits pure `x86-64-v3`.
2. **`map_count_words` in `bvr_std`:** The preserved 29-row `suite.rs` stdlib baseline uses `m.get` + `m.insert` (double probe with SipHash-1-3), whereas `bvr_crates` and `bvr_crates_mimalloc` use single-probe `*m.entry(...).or_insert(0) += 1` on `FxHashMap`. Replacing `get`+`insert` with `entry()` in `bvr_std` roughly halves that single stdlib row (~75 ms → ~36 ms on Zen 4) without changing checksum `8069`.
3. **`json_parse` uses Rust's faster hand-written parser:** In both `bvr_crates` and `bvr_crates_mimalloc`, the hand-written recursive JSON parser is faster than `serde_json::from_str::<serde_json::Value>` (~3.9 ms vs ~5.7 ms with `mimalloc` on Zen 4), so `ROW json_parse` keeps the faster hand parser while `EXTRA json_serde` measures `serde_json 1.0.150` separately (skipped via `BVR_SKIP_EXTRAS=1` during timed passes so it never perturbs timing or peak RSS).
4. **`bitset_and` loop form:** Both Rust baselines preserve the original `let mut c = a.to_vec(); for i in 0..c.len() { c[i] &= b[i]; }` loop; rewriting as `a.iter().zip(b).map(|(x, y)| x & y).collect::<Vec<_>>()` folds allocation and bitwise AND into one pass.
5. **`zstd_decompress` stdlib substitution & frame:** Rust's `std` has no zstd decoder, so `bvr_std` verifies the 4 MiB raw corpus checksum (`3145509976444688182`) and reports `0 ns`. `bvr41/run.sh` substitutes `EXTRA ruzstd_decompress` (pure-Rust `ruzstd 0.7.3` decoding the exact same `1,214,333 B` frame in `fixtures/zstd_frame.bin`, SHA-256 `77e73cfeb68a293e758cea4513758abefb665d9aae6dbfbed77bbd8f51ea04e0`) as `Std*` in the 41-row summary, while `bvr_crates` and `bvr_crates_mimalloc` time `zstd 0.13.6` (C `libzstd`).
6. **Hash function choice & diagnostic crate size:** `std::collections::HashMap` uses DoS-resistant SipHash-1-3 by default, whereas `bvr_crates` uses non-cryptographic `FxHashMap` (`rustc-hash 2.1.4`). Stripped `bvr_crates` / `bvr_crates_mimalloc` ELF sizes include `ruzstd` and `serde_json` for the two `EXTRA` diagnostic checks.
