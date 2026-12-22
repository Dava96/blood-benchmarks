// Shared kernel for the C rivals: the mixing step, clocks, percentile, a bounded MPMC
// channel (mutex + two condvars) and a work-stealing fork-join pool (per-worker deques).
#ifndef SCHED_BENCH_COMMON_H
#define SCHED_BENCH_COMMON_H

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// splitmix64 finalizer: every workload's unit of CPU work and of checksum folding.
static inline uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// `steps` sequentially dependent mixing steps: no closed form, no vector form.
static inline uint64_t spin(uint64_t seed, uint64_t steps) {
    uint64_t x = seed;
    for (uint64_t i = 0; i < steps; i++) x = mix(x ^ i);
    return x;
}

static inline uint64_t fold(uint64_t acc, uint64_t v) { return mix(acc ^ v); }

// Prints `what` with the current errno and exits 4.
_Noreturn void die(const char *what);

static inline uint64_t clock_ns(clockid_t clock) {
    struct timespec ts;
    if (clock_gettime(clock, &ts) != 0) die("clock_gettime");
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline uint64_t now_ns(void) {
#ifdef __APPLE__
    // CLOCK_MONOTONIC on Darwin rounds short fork measurements to microseconds.
    return clock_ns(CLOCK_UPTIME_RAW);
#else
    return clock_ns(CLOCK_MONOTONIC);
#endif
}

// CPU time every thread of this process has used so far, user and system.
static inline uint64_t cpu_ns(void) { return clock_ns(CLOCK_PROCESS_CPUTIME_ID); }

// A measured region: where it began, then how long it took, in monotonic and process CPU time.
typedef struct { uint64_t wall, cpu; } span_t;

static inline span_t region_begin(void) {
    span_t at;
    at.cpu = cpu_ns();
    at.wall = now_ns();
    return at;
}

static inline span_t region_end(span_t begin) {
    span_t took;
    took.wall = now_ns() - begin.wall;
    took.cpu = cpu_ns() - begin.cpu;
    return took;
}

// Sleeps the whole interval: an interrupted nanosleep resumes with the time that was left.
static inline void sleep_ns(uint64_t ns) {
    struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    while (nanosleep(&ts, &ts) != 0) {
        if (errno != EINTR) die("nanosleep");
    }
}

// pthread_create that exits with a message instead of running on with a missing thread.
void spawn(pthread_t *thread, void *(*fn)(void *), void *arg);

void sort_u64(uint64_t *v, size_t n);
// Nearest rank in permille: 500, 990, 999, 1000.
static inline uint64_t pct(const uint64_t *sorted, size_t n, uint64_t permille) {
    if (!n) return 0;
    size_t rank = (n * permille + 999) / 1000;
    return sorted[rank && rank <= n ? rank - 1 : n - 1];
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t not_empty, not_full;
    char *buf;
    size_t item, cap, head, len, recv_waiting, send_waiting;
    int closed;
} chan_t;

// A bounded channel of `cap` items, each `item` bytes.
void chan_init(chan_t *c, size_t cap, size_t item);
void chan_send(chan_t *c, const void *m);
// 1 with an item in `*out`, 0 once the channel is closed and drained.
int chan_recv(chan_t *c, void *out);
void chan_close(chan_t *c);
void chan_destroy(chan_t *c);

// Intrusive task: embed it first in a struct that carries the arguments and the result.
typedef struct task {
    void (*fn)(struct task *);
    _Atomic int done;
} task_t;

int pool_width(int threads);
// The caller becomes worker 0 and `threads - 1` workers are spawned.
void pool_start(int threads);
void pool_stop(void);
void pool_fork(task_t *t, void (*fn)(task_t *));
// Runs queued and stolen tasks until `t` is done.
void pool_join(task_t *t);

#define MS 1000000ULL
#define SECOND 1000000000ULL

// Wait for an absolute monotonic deadline and report the wake lag.
static inline uint64_t sleep_until(uint64_t due) {
    uint64_t now = now_ns();
    if (now < due) sleep_ns(due - now);
    uint64_t woke = now_ns();
    return woke > due ? woke - due : 0;
}

typedef struct { uint64_t sum, xor; } tally_t;

static inline void tally_add(tally_t *t, uint64_t value) {
    uint64_t x = mix(value);
    t->sum += x;
    t->xor ^= x;
}

static inline uint64_t digest(tally_t t) { return mix(t.sum ^ mix(t.xor)); }

typedef struct {
    span_t took;
    uint64_t idle_cpu_ns, ops, p50, p99, p999, max, checksum;
} result_t;

void *allocate(size_t n, size_t bytes);
_Noreturn void usage(void);
size_t number(const char *arg);
void split_colon(const char *arg, size_t *fields, size_t count);
void split_mode(const char *arg, char mode[8], size_t *value);
void percentiles(result_t *r, uint64_t *samples, size_t count);
void emit_result(const char *workload, int threads, int width, const char *arg, result_t r);

typedef result_t workload_fn(int width, const char *arg);
workload_fn s1, s2, s3, s4, s5, s6, r1, r2, r3, r4, steady;

#endif
