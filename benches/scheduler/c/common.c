#include "common.h"
#include <limits.h>
#include <sched.h>
#include <unistd.h>

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

void sort_u64(uint64_t *v, size_t n) { qsort(v, n, sizeof *v, cmp_u64); }

void die(const char *what) {
    fprintf(stderr, "sched-bench: %s: %s\n", what, strerror(errno));
    exit(4);
}

static void spawned(int rc) {
    if (rc == 0) return;
    // A process/thread limit makes this run unavailable.
    if (rc == EAGAIN) {
        fprintf(stderr, "sched-bench: pthread_create: %s\n", strerror(rc));
        exit(3);
    }
    errno = rc;
    die("pthread_create");
}

void spawn(pthread_t *thread, void *(*fn)(void *), void *arg) { spawned(pthread_create(thread, NULL, fn, arg)); }

void chan_init(chan_t *c, size_t cap, size_t item) {
    memset(c, 0, sizeof *c);
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->not_empty, NULL);
    pthread_cond_init(&c->not_full, NULL);
    c->buf = allocate(cap, item);
    c->cap = cap;
    c->item = item;
}

void chan_send(chan_t *c, const void *m) {
    pthread_mutex_lock(&c->mu);
    while (c->len == c->cap) {
        c->send_waiting++;
        pthread_cond_wait(&c->not_full, &c->mu);
        c->send_waiting--;
    }
    memcpy(c->buf + (c->head + c->len) % c->cap * c->item, m, c->item);
    c->len++;
    if (c->recv_waiting) pthread_cond_signal(&c->not_empty);
    pthread_mutex_unlock(&c->mu);
}

int chan_recv(chan_t *c, void *out) {
    pthread_mutex_lock(&c->mu);
    while (c->len == 0 && !c->closed) {
        c->recv_waiting++;
        pthread_cond_wait(&c->not_empty, &c->mu);
        c->recv_waiting--;
    }
    if (c->len == 0) {
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    memcpy(out, c->buf + c->head * c->item, c->item);
    c->head = (c->head + 1) % c->cap;
    c->len--;
    if (c->send_waiting) pthread_cond_signal(&c->not_full);
    pthread_mutex_unlock(&c->mu);
    return 1;
}

void chan_close(chan_t *c) {
    pthread_mutex_lock(&c->mu);
    c->closed = 1;
    pthread_cond_broadcast(&c->not_empty);
    pthread_mutex_unlock(&c->mu);
}

// Work-stealing pool: each worker owns a ring deque behind a spinlock. The owner pushes and
// pops at the tail (LIFO), thieves try-lock a victim and take from the head (FIFO).
#define DEQUE_CAP (1u << 17)
#define IDLE_SPINS 256

typedef struct {
    atomic_flag lock;
    size_t head, tail;
    task_t **buf;
    char pad[128];
} deque_t;

static deque_t *deques;
static pthread_t *workers;
static int pool_threads;
static _Atomic int pool_stopping;
static _Atomic int sleepers;
static pthread_mutex_t sleep_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sleep_cv = PTHREAD_COND_INITIALIZER;
static _Thread_local int self_id;
static _Thread_local uint64_t steal_seed;

static void run_task(task_t *t) {
    t->fn(t);
    atomic_store_explicit(&t->done, 1, memory_order_release);
}

static task_t *pop_own(void) {
    deque_t *d = &deques[self_id];
    while (atomic_flag_test_and_set_explicit(&d->lock, memory_order_acquire)) {}
    task_t *t = NULL;
    if (d->tail != d->head) t = d->buf[--d->tail % DEQUE_CAP];
    atomic_flag_clear_explicit(&d->lock, memory_order_release);
    return t;
}

static task_t *steal(void) {
    for (int k = 0; k < pool_threads; k++) {
        steal_seed = mix(steal_seed);
        deque_t *d = &deques[steal_seed % (uint64_t)pool_threads];
        if (d == &deques[self_id]) continue;
        if (atomic_flag_test_and_set_explicit(&d->lock, memory_order_acquire)) continue;
        task_t *t = NULL;
        if (d->tail != d->head) t = d->buf[d->head++ % DEQUE_CAP];
        atomic_flag_clear_explicit(&d->lock, memory_order_release);
        if (t) return t;
    }
    return NULL;
}

static int any_queued(void) {
    for (int i = 0; i < pool_threads; i++) {
        deque_t *d = &deques[i];
        while (atomic_flag_test_and_set_explicit(&d->lock, memory_order_acquire)) {}
        int some = d->tail != d->head;
        atomic_flag_clear_explicit(&d->lock, memory_order_release);
        if (some) return 1;
    }
    return 0;
}

static void *worker_main(void *arg) {
    self_id = (int)(intptr_t)arg;
    steal_seed = (uint64_t)self_id + 1;
    int idle = 0;
    while (!atomic_load(&pool_stopping)) {
        task_t *t = pop_own();
        if (!t) t = steal();
        if (t) {
            run_task(t);
            idle = 0;
            continue;
        }
        if (++idle < IDLE_SPINS) {
            sched_yield();
            continue;
        }
        // Dekker handshake with pool_fork: announce the sleep, then re-check every deque.
        pthread_mutex_lock(&sleep_mu);
        atomic_fetch_add(&sleepers, 1);
        if (!any_queued() && !atomic_load(&pool_stopping)) pthread_cond_wait(&sleep_cv, &sleep_mu);
        atomic_fetch_sub(&sleepers, 1);
        pthread_mutex_unlock(&sleep_mu);
        idle = 0;
    }
    return NULL;
}

void pool_start(int threads) {
    threads = pool_width(threads);
    pool_threads = threads;
    atomic_store(&pool_stopping, 0);
    deques = allocate((size_t)threads, sizeof *deques);
    workers = allocate((size_t)threads, sizeof *workers);
    for (int i = 0; i < threads; i++) {
        atomic_flag_clear(&deques[i].lock);
        deques[i].buf = allocate(DEQUE_CAP, sizeof(task_t *));
    }
    self_id = 0;
    steal_seed = 1;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    for (int i = 1; i < threads; i++) spawned(pthread_create(&workers[i], &attr, worker_main, (void *)(intptr_t)i));
    pthread_attr_destroy(&attr);
}

void pool_stop(void) {
    atomic_store(&pool_stopping, 1);
    pthread_mutex_lock(&sleep_mu);
    pthread_cond_broadcast(&sleep_cv);
    pthread_mutex_unlock(&sleep_mu);
    for (int i = 1; i < pool_threads; i++) pthread_join(workers[i], NULL);
    for (int i = 0; i < pool_threads; i++) free(deques[i].buf);
    free(workers);
    free(deques);
}

void pool_fork(task_t *t, void (*fn)(task_t *)) {
    t->fn = fn;
    atomic_store_explicit(&t->done, 0, memory_order_relaxed);
    deque_t *d = &deques[self_id];
    while (atomic_flag_test_and_set_explicit(&d->lock, memory_order_acquire)) {}
    int full = d->tail - d->head == DEQUE_CAP;
    if (!full) d->buf[d->tail++ % DEQUE_CAP] = t;
    atomic_flag_clear_explicit(&d->lock, memory_order_release);
    if (full) {
        run_task(t);
        return;
    }
    if (atomic_load(&sleepers) > 0) {
        pthread_mutex_lock(&sleep_mu);
        pthread_cond_signal(&sleep_cv);
        pthread_mutex_unlock(&sleep_mu);
    }
}

void pool_join(task_t *t) {
    while (!atomic_load_explicit(&t->done, memory_order_acquire)) {
        task_t *next = pop_own();
        if (!next) next = steal();
        if (next) run_task(next);
        else sched_yield();
    }
}

void chan_destroy(chan_t *c) {
    pthread_cond_destroy(&c->not_empty);
    pthread_cond_destroy(&c->not_full);
    pthread_mutex_destroy(&c->mu);
    free(c->buf);
}

int pool_width(int threads) {
    if (threads) return threads;
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 && n <= INT_MAX ? (int)n : 1;
}

void *allocate(size_t n, size_t bytes) {
    void *p = calloc(n, bytes);
    if (n && !p) die("calloc");
    return p;
}

void usage(void) {
    fputs("usage: sched-bench <s1..s6|r1..r4|steady> <threads|auto> [arg]\n", stderr);
    exit(2);
}

// Each numeric component fits in a signed int. Products use size_t or uint64_t.
void split_colon(const char *arg, size_t *fields, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (*arg < '0' || *arg > '9') usage();
        char *end;
        unsigned long value = strtoul(arg, &end, 10);
        if (value > INT_MAX || *end != (i + 1 == count ? '\0' : ':')) usage();
        fields[i] = value;
        arg = end + 1;
    }
}

size_t number(const char *arg) {
    size_t n;
    split_colon(arg, &n, 1);
    return n;
}

void split_mode(const char *arg, char mode[8], size_t *value) {
    const char *sep = strchr(arg, ':');
    if (!sep || sep == arg || sep - arg >= 8) usage();
    memcpy(mode, arg, sep - arg);
    mode[sep - arg] = '\0';
    *value = number(sep + 1);
}

void percentiles(result_t *r, uint64_t *samples, size_t count) {
    sort_u64(samples, count);
    r->p50 = pct(samples, count, 500);
    r->p99 = pct(samples, count, 990);
    r->p999 = pct(samples, count, 999);
    r->max = pct(samples, count, 1000);
}

void emit_result(const char *workload, int threads, int width, const char *arg, result_t r) {
    printf("RESULT workload=%s runtime=c_pthreads threads=%d width=%d arg=%s"
           " elapsed_ns=%" PRIu64 " cpu_ns=%" PRIu64 " idle_cpu_ns=%" PRIu64
           " ops=%" PRIu64 " p50_ns=%" PRIu64 " p99_ns=%" PRIu64 " p999_ns=%" PRIu64
           " max_ns=%" PRIu64 " checksum=%" PRIu64 "\n",
           workload, threads, width, arg, r.took.wall, r.took.cpu, r.idle_cpu_ns,
           r.ops, r.p50, r.p99, r.p999, r.max, r.checksum);
}
