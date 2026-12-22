# `ray-tracer` — Hardcoded 27-Primitive `stairs` Scene

> **Status: `WITHDRAWN / NEEDS_RERUN` — cross-session `2.18×` ratio RETIRED.**
>
> The previously reported **`2.18×`** ratio (`564.06 ms / 258.97 ms`, `stairs` 640×360 BVH8/beam vs `rattle-fast`) is **withdrawn** because it divided times from **two different sessions**. Blood BVH was never benchmarked head-to-head against Rattle in an interleaved run: Blood BVH was ABBA-interleaved only against Blood base in `results/v0.0.12/ray-tracer-bvh.json`, while Rattle came from a separate session in `results/v0.0.12/ray-tracer.json`.
>
> **Scope limit:** Any remaining archived note applies **strictly to the hardcoded 27-primitive `stairs` scene** (25 blocks + 2 balls in `build_world()`, with no scene loader). An interleaved same-session rerun of Blood BVH vs Rattle (at each thread count) with retained output images and pixel-error metrics is **pending on `v0.0.13`**.

## Why the `2.18×` claim is retired

1. **Cross-session division with visible drift:**
   - In `ray-tracer.json` (`abba1_stairs_640x360_r5`), `rattle-fast` measured `564.06 ms` alongside Blood base at **`648.0 ms`** (in `abba2_stairs_640x360_r5`, `624.56 ms` vs **`718.96 ms`**).
   - In `ray-tracer-bvh.json` (`stairs_640x360_r6`), Blood BVH measured `258.97 ms` alongside the **same** Blood base at **`590.27 ms`**.
   - Dividing `564.06 / 258.97 = 2.18×` mixes sessions with different baselines. Even normalizing through Blood base (`(564.06 / 648.0) × (590.27 / 258.97)`) drops the ratio to `~1.98×`, and it remains an invalid cross-session estimate.
   - The `1.76×` 720p figure (`1.5607 s / 0.88653 s` `perf stat` elapsed) is also cross-session.
2. **Small, noisy samples and host load spikes:**
   - Rattle's 640×360 8-vCPU ABBA blocks have only `n = 5` runs with high CVs: **`22.1%`** (`abba1`, Welch `p = 0.60` vs Blood base) and **`19.2%`** (`abba2`, Welch `p = 0.23` vs Blood base).
   - Blood BVH's 1280×720 ABBA block (`n = 4`) ran during a host load spike (`load_1m` `0.82 -> 3.99`, well above the `0.5` cap): `1,057.87 ms` vs Rattle `1,404 ms` (separate session, `n = 3`; `1.33×` cross-session).
   - Single-thread 640×360 had only `n = 2` Blood BVH runs (`1,830.11 ms`) vs `n = 3` Rattle runs (`2,548 ms`, separate session; `1.39×` cross-session).
3. **Hardcoded 27-primitive scene vs general renderer:**
   - Both `blood/main.blood` and `blood/main_bvh.blood` hardcode a single scene in `build_world()` containing **25 blocks and 2 balls (27 primitives)** — there is **no scene loader**.
   - `blood/main_bvh.blood` includes a compile-time sun-direction bounding box (`SUN_DX0..SUN_DZ1`) and a scene-specialized `sole_gloss_block` fast path.
   - Rattle is a general renderer whose receipt includes `town` (6,251 primitives) timings with **no Blood counterpart** (e.g. `1,099 ms` / `1,192 ms` at 640×360, `3,558 ms` / `3,560 ms` at 1280×720), and upstream Rattle also runs `desk` (5.2M), `room` (5.9M), and `hall` (11.4M).
4. **Approximate floating-point parity & missing retained 720p image:**
   - At 640×360, Blood BVH vs Rattle gives `MAD = 0.00588/255`, `max_diff = 8`, `exact_pct = 99.49%`, `within_1_pct = 99.9505%`. (Note: `METHODOLOGY.md` currently requires `max_diff = 0` unless amended for floating-point image renderers.)
   - At 1280×720, Blood BVH was compared **only** against Blood base (`MAD = 0.000073/255`, `max_diff = 7`, `exact_pct = 99.9932%`) because the **Rattle 1280×720 PNG was not retained**.
5. **Reproducibility & packaging gaps:**
   - No `run.sh`, no Rattle build recipe, and no image-comparison script are committed yet.
   - The receipts (`ray-tracer.json` and `ray-tracer-bvh.json`) are custom aggregated JSON files, not raw `bbench.v1` receipts.
   - `blood/main.blood` and `blood/main_bvh.blood` sit in the same package (`blood/package.blood`, `entry: "blood_stairs.main"`) with the same namespace (`blood_stairs`) and both define `pub fn main()`; they should be split into separate packages.

## Archived same-session measurements (hardcoded 27-primitive `stairs` scene)

The tables below keep each session **separate** and do **not** treat cross-session divisions as headline wins. All values are verbatim from `results/v0.0.12/ray-tracer.json` and `results/v0.0.12/ray-tracer-bvh.json` (AMD EPYC 9554P, 8 vCPU VM, Linux 6.12.115 `x86_64`, Blood `0.0.12`, Rattle `rattle-3237c1496` @ `3237c1496bb7566637d2bacf51c67d8c984d4e56`).

### Session A: `ray-tracer.json` (Blood base SIMD vs `rattle-fast`, same session)

| Block | Resolution | Runs | `rattle-fast` median (±MAD, CV) | Blood base median (±MAD, CV) | Paired ratio / Welch `p` |
| --- | --- | ---: | ---: | ---: | --- |
| `abba1_stairs_640x360_r5` | 640×360 (8 vCPU) | 5 | 564.06 ms (±72.41, 22.1%) | 648.0 ms (±20.12, 7.3%) | 1.14× (Rattle faster), `p = 0.60` |
| `abba2_stairs_640x360_r5` | 640×360 (8 vCPU) | 5 | 624.56 ms (±94.13, 19.2%) | 718.96 ms (±47.97, 13.1%) | 1.14× (Rattle faster), `p = 0.23` |
| `abba_stairs_1280x720_r3` | 1280×720 (8 vCPU) | 3 | 1,404 ms (±36, 3.2%) | 2,247 ms (±46, 3.9%) | 1.64× (Rattle faster), `p < 0.001` |
| `abba_stairs_640x360_1cpu_r3` | 640×360 (1T) | 3 | 2,548 ms (±2, 5.3%) | 4,264 ms (±26, 1.4%) | 1.67× (Rattle faster) |

### Session B: `ray-tracer-bvh.json` (Blood BVH vs Blood base, same session — NO Rattle arm)

*(Host load `0.82` before, spiking to `3.99` after.)*

| Block | Resolution | Runs | Blood base median (±MAD, CV) | Blood BVH median (±MAD, CV) | Base / BVH ratio |
| --- | --- | ---: | ---: | ---: | ---: |
| `stairs_640x360_r6` | 640×360 (8 vCPU) | 6 | 590.27 ms (±7.92, 6.36%) | 258.97 ms (±6.16, 2.92%) | 2.279× |
| `stairs_1280x720_r4` | 1280×720 (8 vCPU, load spike `0.82 -> 3.99`) | 4 | 2,449.9 ms (±146.07, 7.7%) | 1,057.87 ms (±47.06, 8.26%) | 2.316× |
| `stairs_640x360_1t_r2` | 640×360 (1T) | 2 | 4,471.11 ms (±15.73, 0.5%) | 1,830.11 ms (±31.18, 2.41%) | 2.443× |

### Separate-session PMU & `perf stat` reference (not a head-to-head wall-time verdict)

- **640×360 (8 vCPU, inside `bwrap`):** Rattle `29.58B` instructions / `10.23B` cycles / `0.6023 s` (`r = 3`, Session A) vs Blood BVH `17.67B` instructions / `6.81B` cycles / `0.24723 s` (`r = 5`, Session B) — `1.67×` fewer instructions, `1.50×` fewer cycles across sessions.
- **1280×720 (8 vCPU, inside `bwrap`):** Rattle `117.81B` instructions / `41.22B` cycles / `1.5607 s` (`r = 3`, Session A) vs Blood BVH `69.88B` instructions / `25.61B` cycles / `0.88653 s` (`r = 3`, Session B).

### Safety, determinism & binary metadata (from `ray-tracer-bvh.json`)

- `0` `unsafe` tokens across `main.blood` and `main_bvh.blood`; default bounds and overflow checks enabled, with `2` disclosed `@overflow(wrap)` SplitMix64 RNG functions (`stir`, `scramble`).
- `0 %zmm` and `0 vmaskmov` instructions in Blood BVH (`x86-64-v3`, `--release --lto=thin`, stripped `321,888 B`).
- 1T and 8T Blood BVH 640×360 PPM outputs are byte-identical (SHA-256 `00a92d618b5a3fd00bc3d7ace9d710f147cf9ba42c2340d3e08ef3abc2cfd62c`).
- Peak RSS inside `bwrap` (640×360): Blood BVH `6,228 KiB` vs Rattle `55,504 KiB` (separate sessions).

## Pending `v0.0.13` rerun

1. Interleave **Blood BVH and Rattle in the same locked `bbench` session** at each thread count (1T and 8T, 640×360 and 1280×720) using `bbench --hw --lock --order abba --runs 10 --warmup 3 --max-load 0.5`.
2. **Retain both Blood and Rattle output images** and record exact pixel-error metrics (`MAD`, `max_diff`, `exact_pct`, `within_1_pct`) and file SHA-256s at every resolution.
3. Commit `run.sh`, the Rattle build recipe, and the image-diff script, saving raw `bbench.v1` receipts.
4. Split `blood/main.blood` and `blood/main_bvh.blood` into separate packages.
5. Keep claims strictly restricted to the hardcoded 27-primitive `stairs` scene (or implement scene loading and benchmark `town` and larger scenes).