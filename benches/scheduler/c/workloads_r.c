#include "common.h"
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/epoll.h>
#else
#include <sys/event.h>
#endif

// Each connection carries just one outstanding eight-byte token per round.
typedef struct {
    int tx, rx;
    uint64_t token;
    size_t used;
} connection_t;

static int check_fd(int fd, const char *op) {
    if (fd >= 0) return fd;
    if (errno == EMFILE || errno == ENFILE) {
        fprintf(stderr, "r1: %s: %s; need ulimit -n >= 2*N + 64\n", op, strerror(errno));
        exit(3);
    }
    die(op);
}

static int tcp_socket(void) {
    return check_fd(socket(AF_INET, SOCK_STREAM, 0), "socket");
}

static void configure(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) die("fcntl");
    int yes = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes)) die("TCP_NODELAY");
}

static int listener(struct sockaddr_in *addr) {
    int fd = tcp_socket();
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)addr, sizeof *addr)) die("bind");
    if (listen(fd, SOMAXCONN)) die("listen");
    socklen_t len = sizeof *addr;
    if (getsockname(fd, (struct sockaddr *)addr, &len)) die("getsockname");
    return fd;
}

static void subscribe(int mux, connection_t *c) {
#ifdef __linux__
    struct epoll_event ev = {.events = EPOLLIN, .data.ptr = c};
    if (epoll_ctl(mux, EPOLL_CTL_ADD, c->rx, &ev)) die("epoll_ctl");
#else
    struct kevent ev;
    EV_SET(&ev, c->rx, EVFILT_READ, EV_ADD, 0, 0, c);
    if (kevent(mux, &ev, 1, NULL, 0, NULL) < 0) die("kevent add");
#endif
}

static void send_token(int fd, uint64_t token) {
    size_t sent = 0;
    while (sent < sizeof token) {
        ssize_t n = write(fd, (char *)&token + sent, sizeof token - sent);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            if (poll(&p, 1, -1) < 0 && errno != EINTR) die("poll");
        } else if (!n || errno != EINTR) {
            die("write");
        }
    }
}

// Both readiness APIs are level-triggered. Retain partial TCP reads until
// the rest of that token arrives, without blocking any of the other sockets.
static size_t receive_ready(int mux, tally_t *t) {
    enum { BATCH = 256 };
#ifdef __linux__
    struct epoll_event events[BATCH];
    int n = epoll_wait(mux, events, BATCH, -1);
#else
    struct kevent events[BATCH];
    int n = kevent(mux, NULL, 0, events, BATCH, NULL);
#endif
    if (n < 0 && errno != EINTR) die("wait for readiness");
    size_t complete = 0;
    for (int i = 0; i < n; i++) {
#ifdef __linux__
        connection_t *c = events[i].data.ptr;
#else
        connection_t *c = events[i].udata;
#endif
        ssize_t got = read(c->rx, (char *)&c->token + c->used, sizeof c->token - c->used);
        if (got < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (!got) errno = ECONNRESET;
        if (got <= 0) die("read");
        c->used += (size_t)got;
        if (c->used == sizeof c->token) {
            tally_add(t, c->token);
            c->used = 0;
            complete++;
        }
    }
    return complete;
}

result_t r1(int width, const char *arg) {
    (void)width;
    size_t a[2];
    split_colon(arg, a, 2);
    size_t n = a[0], rounds = a[1];
    if (!n || !rounds) usage();
    connection_t *pairs = allocate(n, sizeof *pairs);
    struct sockaddr_in addr = {0};
    int server = listener(&addr);
#ifdef __linux__
    int mux = check_fd(epoll_create1(EPOLL_CLOEXEC), "epoll_create1");
#else
    int mux = check_fd(kqueue(), "kqueue");
#endif
    // Establish 127.0.0.1:0 connections before timing the readiness rounds.
    for (size_t i = 0; i < n; i++) {
        connection_t *c = &pairs[i];
        c->tx = tcp_socket();
        if (connect(c->tx, (struct sockaddr *)&addr, sizeof addr)) die("connect");
        c->rx = check_fd(accept(server, NULL, NULL), "accept");
        configure(c->tx);
        configure(c->rx);
        subscribe(mux, c);
    }
    close(server);
    tally_t t = {0};
    span_t start = region_begin();
    for (size_t r = 0; r < rounds; r++) {
        for (size_t i = 0; i < n; i++) send_token(pairs[i].tx, r * n + i + 1);
        for (size_t left = n; left;) left -= receive_ready(mux, &t);
    }
    result_t result = {.ops = n * rounds, .checksum = digest(t)};
    result.took = region_end(start);
    close(mux);
    for (size_t i = 0; i < n; i++) {
        close(pairs[i].tx);
        close(pairs[i].rx);
    }
    free(pairs);
    return result;
}

typedef struct {
    pthread_t thread;
    size_t wave, index;
    uint64_t value, *latency;
} rpc_t;

static void *rpc(void *arg) {
    rpc_t *job = arg;
    uint64_t start = now_ns();
    job->value = spin(job->wave * 10000 + job->index + 1, 2000);
    sleep_ns((job->wave * 31 + job->index) % 100 == 0 ? 5000000 : 500000);
    *job->latency = now_ns() - start;
    return NULL;
}

result_t r2(int width, const char *arg) {
    (void)width;
    size_t a[2];
    split_colon(arg, a, 2);
    size_t n = a[0], waves = a[1];
    if (!n || !waves) usage();
    rpc_t *jobs = allocate(n, sizeof *jobs);
    uint64_t *latencies = allocate(n * waves, sizeof *latencies);
    result_t r = {.ops = n * waves};
    span_t start = region_begin();
    for (size_t w = 0; w < waves; w++) {
        for (size_t i = 0; i < n; i++) {
            jobs[i].wave = w;
            jobs[i].index = i;
            jobs[i].latency = &latencies[w * n + i];
            spawn(&jobs[i].thread, rpc, &jobs[i]);
        }
        for (size_t i = 0; i < n; i++) {
            pthread_join(jobs[i].thread, NULL);
            r.checksum = fold(r.checksum, jobs[i].value);
        }
    }
    r.took = region_end(start);
    percentiles(&r, latencies, r.ops);
    free(latencies);
    free(jobs);
    return r;
}

typedef struct {
    pthread_t thread;
    uint64_t value, epoch, *lags;
    size_t iters;
} peer_t;

static void *hog(void *arg) {
    peer_t *p = arg;
    p->value = spin(p->value, p->iters);
    return NULL;
}

static void *probe(void *arg) {
    peer_t *p = arg;
    uint64_t x = p->value;
    for (size_t k = 0; k < p->iters; k++) {
        p->lags[k] = sleep_until(p->epoch + (k + 1) * MS);
        x = spin(x, 15000);
    }
    p->value = x;
    return NULL;
}

result_t r3(int width, const char *arg) {
    (void)width;
    size_t a[4];
    split_colon(arg, a, 4);
    size_t hogs = a[0], steps = a[1], probes = a[2], iters = a[3];
    if (!probes || !iters) usage();
    peer_t *jobs = allocate(hogs + probes, sizeof *jobs);
    uint64_t *lags = allocate(probes * iters, sizeof *lags);
    result_t r = {.ops = probes * iters};
    span_t start = region_begin();
    for (size_t h = 0; h < hogs; h++) {
        jobs[h].value = 1000 + h;
        jobs[h].iters = steps;
        spawn(&jobs[h].thread, hog, &jobs[h]);
    }
    for (size_t p = 0; p < probes; p++) {
        peer_t *job = &jobs[hogs + p];
        job->value = p + 1;
        job->epoch = start.wall;
        job->lags = lags + p * iters;
        job->iters = iters;
        spawn(&job->thread, probe, job);
    }
    for (size_t i = 0; i < hogs + probes; i++) {
        pthread_join(jobs[i].thread, NULL);
        r.checksum = fold(r.checksum, jobs[i].value);
    }
    r.took = region_end(start);
    percentiles(&r, lags, r.ops);
    free(lags);
    free(jobs);
    return r;
}

typedef struct {
    task_t task;
    uint64_t value;
} tiny_t;

static void run_tiny(task_t *t) {
    tiny_t *item = (tiny_t *)t;
    item->value = spin(item->value, 32);
}

result_t r4(int width, const char *arg) {
    size_t n = number(arg);
    if (!n) usage();
    tiny_t *items = allocate(n, sizeof *items);
    uint64_t *samples = allocate(n, sizeof *samples);
    result_t r = {.ops = n};
    pool_start(width);
    span_t start = region_begin();
    for (size_t i = 0; i < n; i++) {
        items[i].value = i + 1;
        uint64_t before = now_ns();
        pool_fork(&items[i].task, run_tiny);
        samples[i] = now_ns() - before;
    }
    for (size_t i = 0; i < n; i++) {
        pool_join(&items[i].task);
        r.checksum = fold(r.checksum, items[i].value);
    }
    r.took = region_end(start);
    pool_stop();
    percentiles(&r, samples, n);
    free(samples);
    free(items);
    return r;
}

enum { PROBES = 4 };

typedef struct {
    pthread_t thread;
    uint64_t epoch, deadline, seed;
    _Atomic uint64_t *ops;
    volatile uint64_t sink;
} worker_t;

static void *compute(void *arg) {
    worker_t *w = arg;
    uint64_t x = w->seed;
    while (now_ns() < w->deadline) {
        x = spin(x, 50000);
        atomic_fetch_add_explicit(w->ops, 1, memory_order_relaxed);
    }
    w->sink = x;
    return NULL;
}

typedef struct {
    worker_t worker;
    uint64_t *lags;
    _Atomic size_t ready;
    size_t consumed;
} monitor_t;

static void *monitor(void *arg) {
    monitor_t *m = arg;
    worker_t *w = &m->worker;
    // Read the same seed each tick, keeping the work inside the timed loop.
    volatile uint64_t seed = w->seed;
    uint64_t due = w->epoch + MS;
    for (size_t k = 0; due <= w->deadline && now_ns() < w->deadline; k++, due += MS) {
        m->lags[k] = sleep_until(due);
        atomic_store_explicit(&m->ready, k + 1, memory_order_release);
        w->sink = spin(seed, 5000);
    }
    return NULL;
}

// Each probe publishes an immutable prefix. Append new samples once, so
// printing a window never races with the next wake or loses overall samples.
static size_t collect(monitor_t *probes, uint64_t *out) {
    size_t count = 0;
    for (size_t p = 0; p < PROBES; p++) {
        monitor_t *m = &probes[p];
        size_t ready = atomic_load_explicit(&m->ready, memory_order_acquire);
        size_t n = ready - m->consumed;
        memcpy(out + count, m->lags + m->consumed, n * sizeof *out);
        count += n;
        m->consumed = ready;
    }
    return count;
}

static void window(size_t sec, uint64_t ops, int width, uint64_t *lags, size_t n) {
    sort_u64(lags, n);
    printf("WINDOW sec=%zu ops=%" PRIu64 " width=%d lag_p50_ns=%" PRIu64 " lag_p99_ns=%" PRIu64 "\n",
           sec, ops, width, pct(lags, n, 500), pct(lags, n, 990));
    fflush(stdout);
}

result_t steady(int width, const char *arg) {
    size_t a[2];
    split_colon(arg, a, 2);
    size_t ms = a[0], workers = a[1];
    if (!ms) usage();
    worker_t *jobs = allocate(workers, sizeof *jobs);
    monitor_t probes[PROBES] = {0};
    uint64_t *lags = allocate(ms * PROBES, sizeof *lags);
    for (size_t p = 0; p < PROBES; p++) probes[p].lags = allocate(ms, sizeof *lags);

    _Atomic uint64_t ops = 0;
    span_t start = region_begin();
    uint64_t deadline = start.wall + ms * MS;
    for (size_t i = 0; i < workers; i++) {
        jobs[i].deadline = deadline;
        jobs[i].seed = i + 1;
        jobs[i].ops = &ops;
        spawn(&jobs[i].thread, compute, &jobs[i]);
    }
    for (size_t p = 0; p < PROBES; p++) {
        worker_t *w = &probes[p].worker;
        w->epoch = start.wall;
        w->deadline = deadline;
        w->seed = p + 1;
        spawn(&w->thread, monitor, &probes[p]);
    }

    size_t count = 0;
    uint64_t prev = 0;
    for (size_t sec = 1; sec * 1000 < ms; sec++) {
        sleep_until(start.wall + sec * SECOND);
        uint64_t current = atomic_load(&ops);
        size_t n = collect(probes, lags + count);
        window(sec, current - prev, width, lags + count, n);
        count += n;
        prev = current;
    }
    for (size_t i = 0; i < workers; i++) pthread_join(jobs[i].thread, NULL);
    for (size_t p = 0; p < PROBES; p++) pthread_join(probes[p].worker.thread, NULL);
    result_t r = {.took = region_end(start), .ops = atomic_load(&ops)};
    size_t n = collect(probes, lags + count);
    if (ms % 1000 == 0) window(ms / 1000, r.ops - prev, width, lags + count, n);
    percentiles(&r, lags, count + n);
    for (size_t p = 0; p < PROBES; p++) free(probes[p].lags);
    free(lags);
    free(jobs);
    return r;
}
