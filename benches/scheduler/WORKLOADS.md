# Scheduler workload reference

Run `sched-bench-{blood,c,go,rust} WORKLOAD THREADS [ARG]` as described in
[BUILD.md](BUILD.md). Each process emits one final `RESULT` with the input,
runtime, requested threads, effective `width`, monotonic `elapsed_ns`, process
`cpu_ns`, `idle_cpu_ns`, `ops`, `p50_ns`, `p99_ns`, `p999_ns`, `max_ns` and
`checksum`. Unused timing fields are zero. Pass `auto` or `0` for runtime
defaults; the harness records the original request separately. A width change
is an observation, including when a quota clamps Blood's `Tasks.width()`.

## Exact work and parity

Indices start at zero. Ranges exclude the upper bound. All arithmetic in the
kernel and checksum accumulators wraps modulo 2^64; `>>` shifts in zeros.

```text
mix(x):
    x = x + 0x9e3779b97f4a7c15
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9
    x = (x ^ (x >> 27)) * 0x94d049bb133111eb
    return x ^ (x >> 31)

spin(seed, steps):
    x = seed
    for i in 0..steps: x = mix(x ^ i)
    return x

fold(acc, v): return mix(acc ^ v)
```

**Ordered** means `acc = 0`, then `acc = fold(acc, out[i])` in increasing
index order. **Unordered** starts `sum = xor = 0`; for each value `v`, add
`mix(v)` to `sum` and XOR it into `xor`. Merge local tallies by adding sums
and XORing XORs. Finalize once with `mix(sum ^ mix(xor))`. Checksums are
decimal strings in JSONL to preserve all 64 bits.

Percentiles use ascending samples and nearest rank. For `n > 0`, take index
`min(n-1, (n*permille+999) div 1000 - 1)` for `500`, `990`, `999` or `1000`;
return zero for an empty sample. Timing and thread counts never enter a digest.

## Scheduler tasks

- **s1 · Elastic blocking, `N` (128).** Fork `N` tasks, each starting at
  `x=i+1`. Repeat `x=spin(x,2048)` then sleep 500 µs eight times. Join and
  fold in order. `ops=8*N`. Sweep 16, 64, 128, 256 and 512. A five-second
  watchdog bounds stalls. Independent sleepers can queue behind carriers.
- **s2 · Recursive fork-join, `shape:depth` (`bal:24`).** The checksum is the
  root result; `ops` counts forks (leaves minus one). In a binary tree fork
  `L=tree(d-1,mix(seed))`, compute `R=tree(d-gap,mix(seed ^ tag))` inline,
  join `L` and return `mix(L ^ mix(R ^ d))`. When `d < gap`, return
  `spin(seed,steps)`. `bal` uses `(root seed,gap,tag,steps)=(1,2,1,8)`;
  `unbal:24` uses `(7,3,3,16)`. `fan4:8` starts at seed 3. At depth zero
  return `spin(seed,8)`; otherwise each child `k` takes
  `(d-1,mix(seed ^ k))`. Fork 0, 1 and 2, run 3 inline, then fold the four
  results in child order starting from `d`.
- **s3 · Lock cascade, `N:shards:steps` (`64:1:8`).** Each task locks shard
  `i % shards` 10,000 times. Each shard starts at `(n,acc)=(0,0)`; under the
  lock increment `n`, then `acc ^= spin(n,steps)`. Each counter visits each
  value once. Fold `mix(acc ^ n)` in shard order. `ops=10000*N`.
- **s4 · Channels, `topology:capacity` (`mpmc:64`).** Send 40,000 messages.
  Producer/consumer counts are `spsc` 1/1, `mpsc` 4/1, `spmc` 1/4 and
  `mpmc` 4/4. Divide sends evenly; producer `p` sends `p*100000+i+1`.
  SPMC drains until close; MPMC consumers each take 10,000. `pipe:depth`
  instead sends 20,000 successive values from 1 through `depth+1` channels
  of capacity 64. Stage `k` forwards `mix(v ^ k)` and propagates close.
  Use the unordered digest of sink values. `ops` counts source messages.
- **s5 · Idle and burst, `idle_ms:bursts` (`200:3`).** Burst `b` forks
  10,000 tasks computing `spin(b*100000+i+1,64)`. Continue one ordered fold
  across bursts. Sum burst wall and CPU times; report the median and maximum
  burst wall times. Sleep only between bursts, counting process CPU across
  those sleeps in `idle_cpu_ns`. `ops=10000*bursts`.
- **s6 · Work stealing, `99`, `90`, `sp` or `a2a` (default `99`).** For
  1,024 tasks compute `spin(i+1,steps)`. In `99` the first 10 run 2,000,000
  steps; in `90` the first 102 run 200,000. The rest run 2,000. In `sp`,
  one producer submits 4,096 tasks of 4,096 steps. In `a2a`, 16 parents
  each submit 256 leaves computing `spin(p*1000+j+1,4096)`. Fold in order,
  first leaves within each parent and then parent results for `a2a`.
  `ops` counts leaves.

## Readiness and response time

- **r1 · Readiness, `N:rounds` (`256:8`).** Establish `N` loopback TCP pairs
  before timing. Send one eight-byte token `r*N+i+1` per pair per round.
  Read every token before advancing. Unordered digest; `ops=N*rounds`.
  Allow at least `2*N+64` open descriptors. Descriptor exhaustion can exit 3.
- **r2 · Fan-out RPC, `N:waves` (`64:4`).** In each wave `w`, fork `N`
  tasks. Time each task from its start through `spin(w*10000+i+1,2000)` and
  a 500 µs sleep, extended to 5 ms when `(w*31+i)%100 == 0`. Report task
  latency percentiles; fold values by wave then index. `ops=N*waves`.
- **r3 · Hogs and probes, `hogs:hog_steps:probes:iters`
  (`4:15000000:16:50`).** Set a shared epoch before submitting hogs
  `spin(1000+h,hog_steps)`, then submit probes. Probe `p` begins at `x=p+1`.
  For each `k`, wake at `epoch+(k+1)*1 ms`, record `max(0,woke-due)`, then
  run `x=spin(x,15000)`. A late start counts as lag. Fold hog outputs in
  order, then final probe outputs in order. `ops=probes*iters`.
- **r4 · Queue flood, `N` (50000).** One producer submits `N` tasks
  computing `spin(i+1,32)`, timing each submission individually. Percentiles
  capture submission stalls, including work run by the caller. Join and fold
  in order. `ops=N`.
- **steady · `duration_ms:workers` (`4000:4`).** Until the deadline, each
  compute worker chains 50,000-step spins, incrementing an atomic operation
  count after each. Four probes follow absolute 1 ms deadlines and run
  `spin(p+1,5000)` after each wake. Each `WINDOW` records `sec`, delta `ops`,
  current `width`, `lag_p50_ns` and `lag_p99_ns`. Final percentiles cover
  all probe lags. Work volume varies with time; `checksum=0` is a sentinel.

## Linux cgroup v2

Each row runs in a fresh user scope. Automatic runs unset `BLOOD_THREADS` and
`GOMAXPROCS`. The shell reads the scope's own `cpu.stat` around the command,
including watchdog overhead, before collection. JSONL `cpu_stat` contains
deltas for `usage_usec`, `nr_periods`, `nr_throttled` and `throttled_usec`.
Throttled % is `100 * Δnr_throttled / Δnr_periods`; zero periods give `null`.
Throughput uses `ops * 1e9 / elapsed_ns`. Quotas constrain aggregate CPU time
per period. Parent limits and affinity still apply.

| Test | Configuration and observation |
|---|---|
| `t1` | `steady 4000:4` at 50, 100, 150, 200, 300, 400% and with no local quota. `QUICK=1` uses `2000:4`. Compare throughput, width and throttling. |
| `t2` | At 50, 75, 125, 150 and 250%, run `r3 4:15000000:16:50` and `steady 3000:4`. Compare p50/p99/p999 wake lag with throttling. |
| `t3` | One live `steady 10000:4` scope. Set 400 → 100 → 300 → 50 → 400%, two seconds per step. `QUICK=1` runs five seconds through the 300% step. A separate ten-second constant 200% control allows at most two observed resizes. |
| `t4` | Pin sibling scopes to CPUs 0–1, or the first eligible CPUs. During `steady 8000:4`, the C sibling runs two-second `steady` bursts alternating with two seconds off. Compare windows across phases. |
| `t5` | Run `s1 256` at `TasksMax=32,64,128,256` with a ten-second timeout. The shell and watchdog also occupy task slots. `LIMIT` requires a controlled exit (3 or 4) and `pids.events` evidence. A timeout, crash or wrong digest fails the row. |
| `t6` | Run `s5 2000:2` under `MemoryHigh=64M`, `MemoryMax=128M`. Read `memory.peak`, `memory.current` and `memory.events` after the process exits while the scope is live. Current bytes include remaining scope charges; they cannot establish the process's idle RSS. |

**`t7` · D3 shortcut.** Run `steady 10000:4` three times under 200%, requesting
4, auto and 2 threads. Require a relative drop in throttled-period percentage
of at least 50% versus fixed 4, at most two observed auto resizes in ten
seconds and auto throughput at least 85% of fixed 2. A resize is a change
between consecutive one-second width samples; changes within a second can
be missed. Missing windows, a clamped fixed control, a zero denominator or
C's unrestricted thread-per-task execution make the gate incomplete.

## Comparison limits

The primary candidate is `s2 bal:24`, Blood versus Go at effective width 8.
The local JSONL is directional. Headline claims require the repository's
locked, same-session `bbench` protocol and independent digest verification.
Keep time-bounded, pressure and unequal-budget rows out of win counts.

- Blood uses `PoolTasks` and the release standard library. Its only declared
  FFI symbol is `clock_gettime`. Go uses goroutines and buffered channels.
  Rust uses Rayon for `s2`, `s6` and `r4`, Tokio elsewhere. Tokio shares a
  multi-consumer channel receiver behind a mutex and yields between steady
  compute batches. Timer resolution and lazy worker startup differ.
- C is an unchecked reference. It uses a work-stealing pool for `s2`, `s5`,
  `s6` and `r4`, and one pthread per task for blocking workloads. Its
  reported width does not cap those threads. `r1` uses Blood `Poll`, C
  epoll/kqueue, Go reader goroutines or Tokio's blocking pool.
- Wall time covers in-process work. Explicit pools can be constructed before
  timing; lazy thread creation can fall inside it. Blood and C use process
  CPU clocks, Go uses `getrusage` and Rust reads accounting ticks on Linux
  or `ps` on macOS. Short CPU intervals can round to zero. Each runtime
  keeps its normal allocator and release overflow behavior outside the kernel.
- The separate Linux preload pass counts successful `pthread_create` calls
  and peak simultaneous children, excluding the caller. Direct thread
  creation and static binaries can bypass it; missing reports are `null`.

The [pinned wrapper](BUILD.md#optional-pinned-evaluation-w1w16) complements
these rows with `w1..w8` scaling, fork/join, blocking, channel, server-shard,
mutex, preemption and flood tests. `w9..w16` cover reconnects, task limits,
cancellation, caller-runs, locked shards, broadcast wakeups, join order and
bulk drains. Keep its provider choices, native build flags, CPU budgets and
verdicts separate from this suite.
