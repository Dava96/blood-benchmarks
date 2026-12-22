# bninja — Ninja-Compatible Build Executor (Wave 0 + Core)

Self-contained, **zero-`unsafe`**, **zero-FFI** (`deps: []`, pure `std.sys.*`) Blood `0.0.12` implementation of a Ninja-compatible `build.ninja` executor under `blood/`:

| File | Role |
|---|---|
| `blood/package.blood` | Standalone package manifest (`name: "bninja"`, `deps: []`, no `ffi`) |
| `blood/graph.blood` | Typed arena IDs (`NodeId`, `EdgeId`, `RuleId`, `EnvId`, `PoolId`), zero-copy `Span` references, 48-byte `Edge`, `rapidhashv1` (Ninja `.ninja_log` v7 / Samurai exact hash), open-addressing node intern table (0.7 load factor), scoped `Env` with lazy hash indexing, `Pool`, path canonicalization, and lazy edge/rule variable evaluation with shell escaping |
| `blood/parse.blood` | Manifest parser using a lookup-table scanner and SIMD/SWAR `std.bytes.find_byte` / `find_byte3`: variables, `rule`, `build` (explicit & implicit `|` outputs, explicit / implicit `|` / order-only `||` inputs, indented edge bindings), `default`, `pool`, `include`, `subninja`, `$$`/`$ `/`$:`/`$var`/`${var}`/`$\n`/`$\r\n`, comments, `ninja_required_version` |
| `blood/exec.blood` | Subtools (`targets`, `compdb`, `commands`, `list`), `.ninja_log` v7 loader/appender/rewriter (recording relative `start_ms`/`end_ms` from `std.perf.now_ns()` and `Output.elapsed_ms`), symlink-following `stat` (`std.sys.Fs.stat_follow_os`), iterative stack-safe DFS DAG planner with cycle detection, lazy CSR consumer adjacency list (built only when `ntotal > 0`), `-n` dry-run, and bounded parallel `-j N` execution (`plan`, `schedule_wave`, `dispatch_wave`, `reap_wave`) via `std.sys.run_batch_each` / `std.sys.Process.run_status` with pool depth enforcement, partial spawn-failure reaping/reporting, `restat`, `generator`, `rspfile`/`rspfile_content`, and `NINJA_STATUS` |
| `blood/main.blood` | CLI parser (`-C`, `-f`, `-j`, `-k`, `-l`, `-n`, `-t`, `-v`/`--verbose`, `-d`, `-w`, `-h`/`--help`, `--version`, `--`, positional targets) |

## Benchmark Results (`results/v0.0.12/ninja.json`)

Measured with `bbench 0.1.0 --hw --max-load 2.0 --lock --runs 10 --warmup 3` (ABBA interleaved, `--shell none`) on an 8-vCPU Linux x86-64 VM (AMD EPYC 9554P), all binaries compiled with `-march=x86-64-v3` / `BLOOD_CPU=x86-64-v3` (`0` AVX-512 `%zmm` instructions verified via `objdump -d`).

> **Hardware PMU note:** `perf_event_paranoid = 4` on the benchmark VM, so `instructions:u` / `cycles:u` are unavailable (`null` in `bbench` JSON). Wall-clock median, 95% CI, user/sys CPU, peak RSS, minor faults, and `strace -c` syscall counts are reported instead.

### 1. 50,000-edge parse + `-t targets all` (`workloads/w50k`, 9.29 MB, 1.63 MiB stdout)

| Binary | Median ± MAD | 95% CI | User / Sys CPU | Peak RSS | Minor Faults | Stripped Bin | vs `samu` | vs `ninja` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `samu` 1.9.0 (`clang-23 -O3`) | 199.08 ± 10.58 ms | [189.08 .. 216.66 ms] | 159.47 / 41.40 ms | 40.68 MiB | 12,006 | 58.9 KiB | 1.00x | 0.91x |
| `ninja` 1.14.0.git (`clang++-23 -O3`) | 181.98 ± 6.82 ms | [175.64 .. 233.03 ms] | 138.07 / 42.97 ms | 52.26 MiB | 13,065 | 344.2 KiB | 1.09x | 1.00x |
| `bninja-rel` (`blood 0.0.12 --release`) | 68.47 ± 4.11 ms | [65.09 .. 78.07 ms] | 51.37 / 18.52 ms | 23.72 MiB | 5,615 | 532.8 KiB | **2.91x** (HL 2.82x) | **2.66x** |
| `bninja-thin` (`blood 0.0.12 --release --lto=thin`) | **66.53 ± 4.98 ms** | [61.78 .. 81.94 ms] | **50.37 / 15.59 ms** | **23.64 MiB** | 5,616 | 538.6 KiB | **2.99x** (HL 3.12x) | **2.74x** (HL 2.84x) |

With `--output pipe` (5 runs, real pipe drain), `samu` = 235.77 ms, `ninja` = 211.83 ms, `bninja-rel` = 77.77 ms (3.03x faster than `samu`, 2.72x faster than `ninja`).

### 2. 2,000-edge warm no-op build (`workloads/w2k`, 1,999 real edges + 1 `phony`, shared `.ninja_log` v7)

| Binary | Median ± MAD | 95% CI | User / Sys CPU | Peak RSS | Minor Faults | `newfstatat` | vs `samu` | vs `ninja` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `samu` 1.9.0 | 16.37 ± 1.96 ms | [14.51 .. 19.67 ms] | 6.31 / 10.12 ms | 3.69 MiB | 518 | 3,933 | 1.00x | 1.05x |
| `ninja` 1.14.0.git | 17.17 ± 1.20 ms | [16.23 .. 20.90 ms] | 7.24 / 10.46 ms | 6.61 MiB | 780 | 3,936 | 0.95x | 1.00x |
| `bninja-rel` (`--release`) | 12.21 ± 1.12 ms | [11.11 .. 15.36 ms] | 3.54 / 8.46 ms | **3.11 MiB** | **341** | 3,933 | **1.34x** (HL 1.31x) | **1.41x** |
| `bninja-thin` (`--release --lto=thin`) | **11.19 ± 0.36 ms** | [10.89 .. 15.02 ms] | **2.75 / 8.50 ms** | 3.13 MiB | **341** | 3,933 | **1.46x** (HL 1.35x) | **1.53x** (HL 1.46x) |

### Fairness Notes & Syscall Audit

- **2k warm no-op parity is exact:** all three tools read the same `build/.ninja_log` v7 (2,000 lines, 148,701 bytes), hash every reachable edge command with `rapidhashv1`, and `stat` every reachable file (`strace -c`: `bninja` = 3,933 `newfstatat`, `samu` = 3,933, `ninja` = 3,936). `bninja` prints `ninja: no work to do.\n` to stdout (matching `ninja`, `blake3=4b9b05157845a144`), while `samu` prints `samu: nothing to do\n` to stderr.
- **No depfiles / `.ninja_deps` in the 2k no-op workload:** `workloads/w2k` contains no `depfile` / `deps = gcc` declarations and no `.ninja_deps` file, so `ninja`'s `.ninja_deps` load and implicit header-discovery cost are not exercised in that measurement.
- **Wave-barrier pool-depth & status-line behavior:** `-j N` dispatches ready waves (up to `4 * max_jobs`, `1` when `-j 1`, capped at `4096`) via `std.sys.run_batch_each` rather than continuously refilling newly unblocked dependents mid-wave. Pool `depth = K` is therefore enforced per wave (at most `K` edges from a pool enter a wave, so additional ready edges for that pool wait for the entire current wave to drain even if an earlier pool edge finishes first). Status lines (`[s/t] ...`) are also printed at wave dispatch time as commands are queued into the batch rather than lazily on individual command start/completion (differing from Ninja's incremental completion-order updates on interactive TTYs).
- **50k `-t targets all` buffering difference:** both `samu` and `ninja` call `setvbuf(stdout, NULL, _IOLBF, 0)` and issue 50,000 `write` syscalls even when stdout is redirected, whereas `bninja` buffers into `Bytes` and issues 1 `write` syscall (plus 7 `read` / 13 `brk` vs `ninja`'s 156 `read` / 267 `brk` and `samu`'s 2,276 `read` / 234 `brk`). Even excluding all syscall time, **user CPU** is 50.37 ms (`bninja-thin`) vs 138.07 ms (`ninja`, 2.74x) and 159.47 ms (`samu`, 3.17x), driven by flat contiguous arenas, zero-copy manifest spans, and skipping per-edge `Env` allocations when an edge has no local bindings.
- **Binary size:** `bninja` is 532.8–538.6 KiB stripped (`libc.so.6` only) because it embeds Blood's stdlib/runtime, larger than `samu` (58.9 KiB) and `ninja` (344.2 KiB, 4 shared libs).
- **VM noise:** `bbench` flagged 11.8–18.0% CV across all four commands (standard shared-VM jitter, including bimodal pairs on `50k` `bninja-thin` vs `samu`); Welch's *t*-test is `p < 0.001` on every `bninja-thin` comparison against both rivals, and 95% Hodges-Lehmann CIs remain well above 1.0x.

## Parity Verified

- **50k `-t targets all`:** exact byte-for-byte match vs `ninja` (`sha256=38eed1ed41fb563873fb3868ee785785e4e7525c84eed70d76576bdfad75016d`, declaration order); exact sorted match vs `samu` (`sha256=a1791d2a42c6dcc32a997f18f9cc5bc79118ee0b739f2f8f69284ba6046f08d5`, `blake3=bd31b4538dd70444`, since `samu` prepends edges in reverse order).
- **Upstream `ninja`'s own `build.ninja`:** exact byte-for-byte match on both `-t targets all` and `-t compdb` (including multi-input per-edge emission matching Ninja 1.14's `PrintCompdbObjectsForEdge`).
- **200-target dry-run (`-n`):** exact 199-action count, exact sorted action set vs both `ninja` and `samu`, sequential `[1/199]..[199/199]` counters, verified topological order (`GEN` < `CC` < `AR` < `LINK`), and no files created on disk.
- **200-target real parallel build (`-j4`):** byte-identical `build/` tree vs `ninja`; `.ninja_log` v7 written by `bninja` records monotonic `start_ms`/`end_ms` relative to build start (preserving them across log recompaction) and is accepted with zero rebuilds by both `ninja` (`ninja: no work to do.`) and `samu` (`samu: nothing to do`).
- **Incremental rebuilds:** touching 1 `.c` file rebuilds the exact same 3 edges (`CC`, `AR`, `LINK`) byte-for-byte as `ninja`; touching 1 module header rebuilds the exact same 44-edge set; touching an order-only input's source rebuilds only `[1/1] GEN build/gen/config.h`; editing a variable in `build.ninja` triggers rebuild via `.ninja_log` v7 hash mismatch.
- **Language & execution features:** `include` / `subninja` scoping, `$$` / `$ ` / `$:` / `$var` / `${var}` / `$\n`, implicit outputs (`|`), `rspfile` / `rspfile_content` (and cleanup), `restat = 1` pruning, `generator = 1`, path canonicalization (`a/b/../c//out.txt` -> `a/c/out.txt`), `-C dir`, `-f file`, `-v`, `-d explain`, `-k 0`, `-w dupbuild=warn`, `-t targets depth`, `-t targets rule` (sorted-set match; `ninja` walks an unordered map while `bninja` walks declaration order), `-t commands`, `-t list`, `NINJA_STATUS`.
- **Parallelism & pool limits:** 4 × 0.15 s jobs with `-j4` completed in 0.190 s; 4 × 0.12 s jobs in a `depth = 2` pool with `-j8` completed in 0.264 s.
- **Negative controls (18/18 rejected with non-zero exit):** missing source, 2-node cycle (with and without explicit target), self-cycle (with and without explicit target), undefined rule, duplicate build output, unknown CLI target, unknown `default` target, unknown pool, pool without depth, pool `depth = 0`, rule without command, unexpected indent, failing subcommand, invalid `$` escape, unsupported `ninja_required_version`, missing manifest (plus empty manifest verified to print `ninja: no work to do.`).
- **Memory safety & lint:** `BLOOD_RT_SCRUB=1` passed on 50k `-t targets all`, 2k warm no-op, and 200-target `-j4` build + no-op; `0` `blood lint` findings; `0` `unsafe` / `@intrinsic` / `std.Unsafe` / `extern service` occurrences; partial spawn failures in a wave reap completed outputs, clean up response files, mark unexecuted tail edges failed, flush `.ninja_log`, and exit non-zero.

## Remaining Gaps (Wave 0)

- **No `.ninja_deps` or `depfile` / `msvc_deps_prefix`:** dynamic header discovery from `.d` files (`deps = gcc` / `deps = msvc`) is not implemented yet.
- **No `dyndep` or `|@` validations.**
- **No automatic manifest self-rebuilding:** if a `build` edge regenerates `build.ninja` itself, `bninja` does not rebuild and reload the manifest before building requested targets.
- **Wave-barrier parallel scheduling, pool depth & status lines:** `-j N` dispatches ready waves (up to `4 * max_jobs`, capped at `4096`, with per-pool `depth` enforced per wave) via `std.sys.run_batch_each` rather than continuously refilling newly unblocked dependents from a `poll` loop while a straggler finishes, and prints status lines at wave dispatch rather than per-command completion.
- **Fixed default `-j 8`:** without `std.os.Libc` (`cpu_count`), omitting `-j` defaults to `8` rather than `nproc + 2`. `-l` (load average) is accepted and ignored.
- **Subtools not yet implemented:** `clean`, `browse`, `deps`, `graph`, `inputs`, `missingdeps`, `multi-inputs`, `query`, `recompact`, `restat`, `rules`, `cleandead`, `compdb-targets`.
- **Single-input `compdb` vs `samu`:** `bninja -t compdb` matches Ninja 1.14 (emits all edges when no rule filter is given, and one object per input on multi-input edges), whereas `samu` emits `[]` without rule filters and only `in[0]`.
- **`-C` banner & `NINJA_STATUS`:** `bninja` does not emit `ninja: Entering directory ...` on `-C`, and `NINJA_STATUS` placeholders `%o`, `%e`, `%c`, `%w`, `%E`, `%W`, `%P` emit `?`.
- **`$in` / `$out` evaluation on `build` lines with local overrides:** indented `build` bindings are evaluated in the enclosing scope, and `build` line paths can observe those bindings (matching `samu`).
- **Blood `0.0.12` closure note:** `|p, _| -> bool` triggered `[load] rejected not_built_yet: closure`; naming and typing both parameters (`|p: std.sys.BatchProgress, o: std.sys.Output| -> bool`) compiles cleanly.