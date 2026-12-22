#include "common.h"
#include <signal.h>
#include <unistd.h>

// Blocking workloads use a native thread per task. The CPU-only workloads
// below use the fixed-width work-stealing pool.
static void timeout(int sig) {
    (void)sig;
    const char msg[] = "workload=s1 status=TIMEOUT\n";
    ssize_t written = write(STDERR_FILENO, msg, sizeof msg - 1);
    (void)written;
    _exit(3);
}

typedef struct {
    pthread_t thread;
    uint64_t value;
} sleeper_t;

static void *blocking(void *arg) {
    sleeper_t *s = arg;
    uint64_t x = s->value;
    for (int r = 0; r < 8; r++) {
        x = spin(x, 2048);
        sleep_ns(500000);
    }
    s->value = x;
    return NULL;
}

result_t s1(int width, const char *arg) {
    (void)width;
    size_t n = number(arg);
    if (n != 16 && n != 64 && n != 128 && n != 256 && n != 512) usage();
    sleeper_t *jobs = allocate(n, sizeof *jobs);
    if (signal(SIGALRM, timeout) == SIG_ERR) die("signal");
    alarm(5);
    result_t r = {.ops = n * 8};
    span_t start = region_begin();
    for (size_t i = 0; i < n; i++) {
        jobs[i].value = i + 1;
        spawn(&jobs[i].thread, blocking, &jobs[i]);
    }
    for (size_t i = 0; i < n; i++) {
        pthread_join(jobs[i].thread, NULL);
        r.checksum = fold(r.checksum, jobs[i].value);
    }
    r.took = region_end(start);
    alarm(0);
    free(jobs);
    return r;
}

// For binary trees, kind is the depth decrement of the inline subtree.
typedef struct {
    task_t task;
    size_t kind, depth;
    uint64_t seed, value;
} node_t;

static uint64_t tree(size_t kind, size_t d, uint64_t seed);

static void run_child(task_t *t) {
    node_t *n = (node_t *)t;
    n->value = tree(n->kind, n->depth, n->seed);
}

static uint64_t tree(size_t kind, size_t d, uint64_t seed) {
    if (kind == 4) {
        if (!d) return spin(seed, 8);
        node_t children[3];
        for (size_t k = 0; k < 3; k++) {
            children[k].kind = kind;
            children[k].depth = d - 1;
            children[k].seed = mix(seed ^ k);
            pool_fork(&children[k].task, run_child);
        }
        uint64_t last = tree(kind, d - 1, mix(seed ^ 3));
        uint64_t acc = d;
        for (size_t k = 0; k < 3; k++) {
            pool_join(&children[k].task);
            acc = fold(acc, children[k].value);
        }
        return fold(acc, last);
    }
    if (d < kind) return spin(seed, kind == 2 ? 8 : 16);
    node_t left = {.kind = kind, .depth = d - 1, .seed = mix(seed)};
    pool_fork(&left.task, run_child);
    uint64_t right = tree(kind, d - kind, mix(seed ^ (kind == 2 ? 1 : 3)));
    pool_join(&left.task);
    return mix(left.value ^ mix(right ^ d));
}

// Every child except the inline child is forked, so forks = leaves - 1.
static uint64_t forks(size_t kind, size_t depth) {
    if (kind == 4) {
        uint64_t leaves = 1;
        for (size_t d = 0; d < depth; d++) leaves *= 4;
        return leaves - 1;
    }
    uint64_t leaves[3] = {1, 1, 1};
    for (size_t d = kind; d <= depth; d++) {
        leaves[d % 3] = leaves[(d - 1) % 3] + leaves[(d - kind) % 3];
    }
    return leaves[depth % 3] - 1;
}

result_t s2(int width, const char *arg) {
    char mode[8];
    size_t depth, kind;
    split_mode(arg, mode, &depth);
    if (!strcmp(mode, "bal")) kind = 2;
    else if (!strcmp(mode, "unbal")) kind = 3;
    else if (!strcmp(mode, "fan4")) kind = 4;
    else usage();
    uint64_t seed = kind == 2 ? 1 : kind == 3 ? 7 : 3;
    result_t r = {.ops = forks(kind, depth)};
    pool_start(width);
    span_t start = region_begin();
    r.checksum = tree(kind, depth, seed);
    r.took = region_end(start);
    pool_stop();
    return r;
}

typedef struct {
    pthread_mutex_t mu;
    uint64_t n, acc;
} shard_t;

typedef struct {
    pthread_t thread;
    shard_t *shard;
    size_t steps;
} contender_t;

static void *contend(void *arg) {
    contender_t *job = arg;
    shard_t *s = job->shard;
    for (int i = 0; i < 10000; i++) {
        pthread_mutex_lock(&s->mu);
        s->acc ^= spin(++s->n, job->steps);
        pthread_mutex_unlock(&s->mu);
    }
    return NULL;
}

result_t s3(int width, const char *arg) {
    (void)width;
    size_t a[3];
    split_colon(arg, a, 3);
    size_t n = a[0], shards = a[1], steps = a[2];
    if (!n || !shards) usage();
    shard_t *c = allocate(shards, sizeof *c);
    contender_t *jobs = allocate(n, sizeof *jobs);
    for (size_t i = 0; i < shards; i++) pthread_mutex_init(&c[i].mu, NULL);
    result_t r = {.ops = n * 10000};
    span_t start = region_begin();
    for (size_t i = 0; i < n; i++) {
        jobs[i].shard = &c[i % shards];
        jobs[i].steps = steps;
        spawn(&jobs[i].thread, contend, &jobs[i]);
    }
    for (size_t i = 0; i < n; i++) pthread_join(jobs[i].thread, NULL);
    for (size_t s = 0; s < shards; s++) {
        r.checksum = fold(r.checksum, mix(c[s].acc ^ c[s].n));
    }
    r.took = region_end(start);
    for (size_t i = 0; i < shards; i++) pthread_mutex_destroy(&c[i].mu);
    free(jobs);
    free(c);
    return r;
}

typedef struct {
    pthread_t thread;
    chan_t *in, *out;
    size_t id, count;
    int close_out;
    tally_t tally;
} peer_t;

static void *produce(void *arg) {
    peer_t *p = arg;
    for (size_t i = 0; i < p->count; i++) {
        uint64_t v = p->id * 100000 + i + 1;
        chan_send(p->out, &v);
    }
    if (p->close_out) chan_close(p->out);
    return NULL;
}

static void *stage(void *arg) {
    peer_t *p = arg;
    uint64_t v;
    while (chan_recv(p->in, &v)) {
        v = mix(v ^ p->id);
        chan_send(p->out, &v);
    }
    chan_close(p->out);
    return NULL;
}

static void *consume(void *arg) {
    peer_t *p = arg;
    uint64_t v;
    tally_t t = {0};
    for (size_t i = 0; !p->count || i < p->count; i++) {
        if (!chan_recv(p->in, &v)) break;
        tally_add(&t, v);
    }
    p->tally = t;
    return NULL;
}

result_t s4(int width, const char *arg) {
    (void)width;
    char mode[8];
    size_t value;
    split_mode(arg, mode, &value);
    int pipe = !strcmp(mode, "pipe");
    int drain = pipe || !strcmp(mode, "spmc");
    size_t senders = 1, receivers = 1;
    if (!strcmp(mode, "mpmc")) senders = receivers = 4;
    else if (!strcmp(mode, "mpsc")) senders = 4;
    else if (!strcmp(mode, "spmc")) receivers = 4;
    else if (!pipe && strcmp(mode, "spsc")) usage();
    size_t depth = pipe ? value : 0, cap = pipe ? 64 : value;
    if (!cap) usage();
    size_t total = pipe ? 20000 : 40000;
    chan_t *ch = allocate(depth + 1, sizeof *ch);
    for (size_t i = 0; i <= depth; i++) chan_init(&ch[i], cap, sizeof(uint64_t));
    peer_t producers[4] = {0}, consumers[4] = {0};
    peer_t *stages = allocate(depth, sizeof *stages);

    span_t start = region_begin();
    for (size_t k = 0; k < depth; k++) {
        stages[k] = (peer_t){.id = k, .in = &ch[k], .out = &ch[k + 1]};
        spawn(&stages[k].thread, stage, &stages[k]);
    }
    for (size_t i = 0; i < receivers; i++) {
        consumers[i].in = &ch[depth];
        consumers[i].count = drain ? 0 : total / receivers;
        spawn(&consumers[i].thread, consume, &consumers[i]);
    }
    for (size_t i = 0; i < senders; i++) {
        producers[i] = (peer_t){.id = i, .out = ch, .count = total / senders, .close_out = drain};
        spawn(&producers[i].thread, produce, &producers[i]);
    }
    for (size_t i = 0; i < senders; i++) pthread_join(producers[i].thread, NULL);
    for (size_t k = 0; k < depth; k++) pthread_join(stages[k].thread, NULL);
    tally_t t = {0};
    for (size_t i = 0; i < receivers; i++) {
        pthread_join(consumers[i].thread, NULL);
        t.sum += consumers[i].tally.sum;
        t.xor ^= consumers[i].tally.xor;
    }
    result_t r = {.ops = total, .checksum = digest(t)};
    r.took = region_end(start);
    for (size_t i = 0; i <= depth; i++) chan_destroy(&ch[i]);
    free(ch);
    free(stages);
    return r;
}

typedef struct {
    task_t task;
    uint64_t seed, steps, value;
} item_t;

static void run_item(task_t *t) {
    item_t *item = (item_t *)t;
    item->value = spin(item->seed, item->steps);
}

static uint64_t batch(uint64_t acc, size_t n, uint64_t base, size_t steps,
                      size_t heavy, size_t heavy_steps) {
    item_t *items = allocate(n, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        items[i].seed = base + i + 1;
        items[i].steps = i < heavy ? heavy_steps : steps;
        pool_fork(&items[i].task, run_item);
    }
    for (size_t i = 0; i < n; i++) {
        pool_join(&items[i].task);
        acc = fold(acc, items[i].value);
    }
    free(items);
    return acc;
}

result_t s5(int width, const char *arg) {
    size_t a[2];
    split_colon(arg, a, 2);
    size_t idle_ms = a[0], bursts = a[1];
    if (!bursts) usage();
    uint64_t *times = allocate(bursts, sizeof *times);
    result_t r = {.ops = bursts * 10000};
    pool_start(width);
    for (size_t b = 0; b < bursts; b++) {
        span_t start = region_begin();
        r.checksum = batch(r.checksum, 10000, b * 100000, 64, 0, 0);
        span_t took = region_end(start);
        times[b] = took.wall;
        r.took.wall += took.wall;
        r.took.cpu += took.cpu;
        if (b + 1 < bursts) {
            uint64_t cpu = cpu_ns();
            sleep_ns(idle_ms * MS);
            r.idle_cpu_ns += cpu_ns() - cpu;
        }
    }
    pool_stop();
    sort_u64(times, bursts);
    r.p50 = pct(times, bursts, 500);
    r.max = pct(times, bursts, 1000);
    free(times);
    return r;
}

static void run_parent(task_t *t) {
    item_t *parent = (item_t *)t;
    parent->value = batch(0, 256, parent->seed, 4096, 0, 0);
}

static uint64_t all_to_all(void) {
    item_t parents[16];
    for (size_t p = 0; p < 16; p++) {
        parents[p].seed = p * 1000;
        pool_fork(&parents[p].task, run_parent);
    }
    uint64_t acc = 0;
    for (size_t p = 0; p < 16; p++) {
        pool_join(&parents[p].task);
        acc = fold(acc, parents[p].value);
    }
    return acc;
}

result_t s6(int width, const char *arg) {
    int sp = !strcmp(arg, "sp"), a2a = !strcmp(arg, "a2a");
    int skew99 = !strcmp(arg, "99");
    if (!sp && !a2a && !skew99 && strcmp(arg, "90")) usage();
    result_t r = {.ops = sp || a2a ? 4096 : 1024};
    pool_start(width);
    span_t start = region_begin();
    if (a2a) r.checksum = all_to_all();
    else if (sp) r.checksum = batch(0, 4096, 0, 4096, 0, 0);
    else r.checksum = batch(0, 1024, 0, 2000, skew99 ? 10 : 102, skew99 ? 2000000 : 200000);
    r.took = region_end(start);
    pool_stop();
    return r;
}
