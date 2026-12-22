#define _GNU_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum {
    MULTI_WORKERS = 4,
    TIMER_BATCH_MAX = 256,
    EPOLL_BATCH_MAX = 512,
    MAX_SHARDS = 254,
    MAX_RX_BYTES = 65536,
    INIT_RX_CAP = 256,
    INIT_MAP_CAP = 64,
    INIT_HEAP_CAP = 64
};

#define EV_WAKE_TAG UINT64_MAX

enum {
    ST_STARTED = 1,
    ST_DONE = 2,
    ST_CANCELLED = 3,
    ST_FAILED = 4
};

enum {
    WF_NEW = 0,
    WF_SLEEPING = 1,
    WF_CONNECTING = 2,
    WF_WRITING = 3,
    WF_READING = 4,
    WF_RETRY_SLEEP = 5,
    WF_DONE = 6,
    WF_CANCELLED = 7,
    WF_FAILED = 8
};

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t mix64(uint64_t x) {
    uint64_t z = x + 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static void read_proc_rss_kib(uint64_t *vm_rss, uint64_t *vm_hwm) {
    *vm_rss = 0;
    *vm_hwm = 0;
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return;
    char line[256];
    int found = 0;
    while (fgets(line, sizeof(line), f) && found < 2) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            *vm_rss = strtoull(line + 6, NULL, 10);
            found++;
        } else if (strncmp(line, "VmHWM:", 6) == 0) {
            *vm_hwm = strtoull(line + 6, NULL, 10);
            found++;
        }
    }
    fclose(f);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p) {
        fprintf(stderr, "out of memory allocating %zu bytes\n", n);
        exit(2);
    }
    return p;
}

static void *xcalloc(size_t nmemb, size_t size) {
    void *p = calloc(nmemb, size);
    if (!p) {
        fprintf(stderr, "out of memory allocating %zu x %zu bytes\n", nmemb, size);
        exit(2);
    }
    return p;
}

static void *xrealloc(void *ptr, size_t n) {
    void *p = realloc(ptr, n);
    if (!p) {
        fprintf(stderr, "out of memory reallocating %zu bytes\n", n);
        exit(2);
    }
    return p;
}

/* ---- Open-addressing hash map (uint64_t -> non-zero uint8_t) ---- */

typedef struct {
    uint64_t *keys;
    uint8_t *vals;
    size_t len;
    size_t cap;
} U64Map;

static void map_init(U64Map *m, size_t cap) {
    m->keys = xcalloc(cap, sizeof(uint64_t));
    m->vals = xcalloc(cap, sizeof(uint8_t));
    m->len = 0;
    m->cap = cap;
}

static void map_free(U64Map *m) {
    free(m->keys);
    free(m->vals);
    m->keys = NULL;
    m->vals = NULL;
    m->len = 0;
    m->cap = 0;
}

static void map_grow(U64Map *m) {
    size_t new_cap = m->cap * 2;
    uint64_t *nk = xcalloc(new_cap, sizeof(uint64_t));
    uint8_t *nv = xcalloc(new_cap, sizeof(uint8_t));
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        uint8_t v = m->vals[i];
        if (v == 0) continue;
        uint64_t k = m->keys[i];
        size_t idx = (size_t)mix64(k) & mask;
        while (nv[idx] != 0) {
            idx = (idx + 1) & mask;
        }
        nk[idx] = k;
        nv[idx] = v;
    }
    free(m->keys);
    free(m->vals);
    m->keys = nk;
    m->vals = nv;
    m->cap = new_cap;
}

static void map_put(U64Map *m, uint64_t k, uint8_t v) {
    if ((m->len + 1) * 10 > m->cap * 7) {
        map_grow(m);
    }
    size_t mask = m->cap - 1;
    size_t idx = (size_t)mix64(k) & mask;
    while (m->vals[idx] != 0) {
        if (m->keys[idx] == k) {
            m->vals[idx] = v;
            return;
        }
        idx = (idx + 1) & mask;
    }
    m->keys[idx] = k;
    m->vals[idx] = v;
    m->len++;
}

/* ---- Store (map or in-memory SQLite) ---- */

typedef struct {
    bool is_sqlite;
    pthread_mutex_t mu;
    U64Map wf_map;
    U64Map audit_map;
    sqlite3 *db;
    sqlite3_stmt *ins_wf;
    sqlite3_stmt *ins_audit;
    sqlite3_stmt *upd_done;
    sqlite3_stmt *upd_cancel;
    sqlite3_stmt *upd_fail;
} Store;

static sqlite3_stmt *must_prepare(sqlite3 *db, const char *sql) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        fprintf(stderr, "sqlite3_prepare_v2 failed (%s): %s\n", sql, sqlite3_errmsg(db));
        exit(2);
    }
    return st;
}

static void store_init(Store *s, bool is_sqlite) {
    memset(s, 0, sizeof(*s));
    s->is_sqlite = is_sqlite;
    pthread_mutex_init(&s->mu, NULL);
    if (!is_sqlite) {
        map_init(&s->wf_map, INIT_MAP_CAP);
        map_init(&s->audit_map, INIT_MAP_CAP);
        return;
    }
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX;
    if (sqlite3_open_v2(":memory:", &s->db, flags, NULL) != SQLITE_OK) {
        fprintf(stderr, "sqlite3_open_v2 failed: %s\n",
                s->db ? sqlite3_errmsg(s->db) : "oom");
        exit(2);
    }
    char *errmsg = NULL;
    const char *schema =
        "CREATE TABLE wf(id INTEGER PRIMARY KEY, state TEXT NOT NULL);"
        "CREATE TABLE audit(id INTEGER PRIMARY KEY, note TEXT NOT NULL);";
    if (sqlite3_exec(s->db, schema, NULL, NULL, &errmsg) != SQLITE_OK) {
        fprintf(stderr, "sqlite3 schema failed: %s\n", errmsg ? errmsg : "unknown");
        sqlite3_free(errmsg);
        exit(2);
    }
    s->ins_wf = must_prepare(s->db, "INSERT INTO wf(id, state) VALUES (?, 'started')");
    s->ins_audit = must_prepare(s->db, "INSERT INTO audit(id, note) VALUES (?, 'even')");
    s->upd_done = must_prepare(s->db, "UPDATE wf SET state='done' WHERE id=?");
    s->upd_cancel = must_prepare(s->db, "UPDATE wf SET state='cancelled' WHERE id=?");
    s->upd_fail = must_prepare(s->db, "UPDATE wf SET state='failed' WHERE id=?");
}

static void store_close(Store *s) {
    if (!s->is_sqlite) {
        map_free(&s->wf_map);
        map_free(&s->audit_map);
    } else {
        sqlite3_finalize(s->ins_wf);
        sqlite3_finalize(s->ins_audit);
        sqlite3_finalize(s->upd_done);
        sqlite3_finalize(s->upd_cancel);
        sqlite3_finalize(s->upd_fail);
        sqlite3_close(s->db);
    }
    pthread_mutex_destroy(&s->mu);
}

static inline void sq_exec_id(sqlite3 *db, sqlite3_stmt *st, uint64_t id) {
    int rc = sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlite3_bind_int64 failed (id=%" PRIu64 "): %s\n", id, sqlite3_errmsg(db));
        exit(2);
    }
    rc = sqlite3_step(st);
    if (rc != SQLITE_DONE) {
        fprintf(stderr, "sqlite3_step failed (id=%" PRIu64 "): %s\n", id, sqlite3_errmsg(db));
        exit(2);
    }
    rc = sqlite3_reset(st);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "sqlite3_reset failed (id=%" PRIu64 "): %s\n", id, sqlite3_errmsg(db));
        exit(2);
    }
}

static inline void store_insert_started(Store *s, uint64_t id) {
    pthread_mutex_lock(&s->mu);
    if (!s->is_sqlite) {
        map_put(&s->wf_map, id, ST_STARTED);
    } else {
        sq_exec_id(s->db, s->ins_wf, id);
    }
    pthread_mutex_unlock(&s->mu);
}

static inline void store_insert_audit(Store *s, uint64_t id) {
    pthread_mutex_lock(&s->mu);
    if (!s->is_sqlite) {
        map_put(&s->audit_map, id, 1);
    } else {
        sq_exec_id(s->db, s->ins_audit, id);
    }
    pthread_mutex_unlock(&s->mu);
}

static inline void store_update_state(Store *s, uint64_t id, uint8_t state) {
    pthread_mutex_lock(&s->mu);
    if (!s->is_sqlite) {
        map_put(&s->wf_map, id, state);
    } else {
        sqlite3_stmt *st = s->upd_fail;
        if (state == ST_DONE) st = s->upd_done;
        else if (state == ST_CANCELLED) st = s->upd_cancel;
        sq_exec_id(s->db, st, id);
    }
    pthread_mutex_unlock(&s->mu);
}

/* ---- Mutex-guarded ledger ---- */

typedef struct {
    pthread_mutex_t mu;
    uint64_t committed;
    uint64_t checksum;
} Ledger;

static void ledger_init(Ledger *l) {
    pthread_mutex_init(&l->mu, NULL);
    l->committed = 0;
    l->checksum = 0;
}

static void ledger_commit(Ledger *l, uint64_t id, uint64_t attempts) {
    uint64_t contrib = mix64(id ^ mix64(attempts));
    pthread_mutex_lock(&l->mu);
    l->committed += 1;
    l->checksum += contrib;
    pthread_mutex_unlock(&l->mu);
}

static void ledger_destroy(Ledger *l) {
    pthread_mutex_destroy(&l->mu);
}

/* ---- Binary min-heap timer ---- */

typedef struct {
    uint64_t deadline_ns;
    uint32_t wf_id;
} TimerNode;

typedef struct {
    TimerNode *nodes;
    size_t len;
    size_t cap;
} TimerHeap;

static inline bool timer_less(TimerNode a, TimerNode b) {
    if (a.deadline_ns != b.deadline_ns) return a.deadline_ns < b.deadline_ns;
    return a.wf_id < b.wf_id;
}

static void heap_init(TimerHeap *h) {
    h->nodes = xmalloc(INIT_HEAP_CAP * sizeof(TimerNode));
    h->len = 0;
    h->cap = INIT_HEAP_CAP;
}

static void heap_free(TimerHeap *h) {
    free(h->nodes);
    h->nodes = NULL;
    h->len = 0;
    h->cap = 0;
}

static void heap_push(TimerHeap *h, uint64_t deadline_ns, uint32_t wf_id) {
    if (h->len == h->cap) {
        h->cap *= 2;
        h->nodes = xrealloc(h->nodes, h->cap * sizeof(TimerNode));
    }
    TimerNode item = {deadline_ns, wf_id};
    size_t i = h->len++;
    while (i > 0) {
        size_t p = (i - 1) >> 1;
        if (!timer_less(item, h->nodes[p])) break;
        h->nodes[i] = h->nodes[p];
        i = p;
    }
    h->nodes[i] = item;
}

static TimerNode heap_pop(TimerHeap *h) {
    TimerNode top = h->nodes[0];
    size_t n = --h->len;
    if (n > 0) {
        TimerNode last = h->nodes[n];
        size_t i = 0;
        for (;;) {
            size_t l = (i << 1) + 1;
            if (l >= n) break;
            size_t r = l + 1;
            size_t c = (r < n && timer_less(h->nodes[r], h->nodes[l])) ? r : l;
            if (!timer_less(h->nodes[c], last)) break;
            h->nodes[i] = h->nodes[c];
            i = c;
        }
        h->nodes[i] = last;
    }
    return top;
}

/* ---- Workflow state machine ---- */

typedef struct {
    int32_t fd;
    uint32_t rx_len;
    uint32_t rx_cap;
    uint32_t req_len;
    uint32_t req_off;
    int32_t hdr_end;
    int64_t content_len;
    uint16_t status;
    uint8_t state;
    uint8_t attempts;
    char *req_buf;
    char *rx_buf;
} Workflow;

typedef struct Engine Engine;

typedef struct {
    _Alignas(64) Engine *e;
    uint32_t shard_idx;
    uint32_t stride;
    uint32_t local_count;
    uint32_t local_next;
    uint64_t local_waiting;
    int epfd;
    int wake_fd;
    bool local_cancelled;
    Workflow *wfs;
    TimerHeap timers;
} Worker;

struct Engine {
    uint32_t port;
    uint32_t shards;
    uint32_t count;
    uint32_t max_active;
    uint32_t n_workers;
    uint64_t sleep_ms;
    uint64_t retry_ms;
    uint64_t cancel_at_ms;
    uint64_t cancel_deadline_ns;
    bool is_sqlite;
    const char *impl;

    struct sockaddr_in shard_addrs[MAX_SHARDS];
    _Alignas(64) Store store;
    _Alignas(64) Ledger ledger;

    _Alignas(64) _Atomic uint64_t started;
    _Atomic uint64_t completed;
    _Atomic uint64_t cleaned_up;
    _Atomic uint64_t failed;
    _Atomic uint64_t retries;
    _Atomic uint64_t branches;
    _Atomic uint64_t waiting;
    _Atomic uint64_t peak_waiting;
    _Atomic uint64_t cancel_fire_ns;
    _Atomic uint32_t parked_mask;

    Worker workers[MULTI_WORKERS];
};

static inline Workflow *worker_wf(Worker *w, uint32_t id) {
    return &w->wfs[id / w->stride];
}

static inline bool is_cancelled(const Engine *e) {
    return atomic_load_explicit(&e->cancel_fire_ns, memory_order_acquire) != 0;
}

static inline void atomic_max_u64(_Atomic uint64_t *dst, uint64_t val) {
    uint64_t cur = atomic_load_explicit(dst, memory_order_relaxed);
    while (val > cur &&
           !atomic_compare_exchange_weak_explicit(
               dst, &cur, val,
               memory_order_release, memory_order_relaxed)) {
    }
}

static inline bool try_acquire_waiting(Engine *e) {
    uint64_t max_a = (uint64_t)e->max_active;
    uint64_t cur = atomic_load_explicit(&e->waiting, memory_order_relaxed);
    for (;;) {
        if (cur >= max_a) return false;
        if (atomic_compare_exchange_weak_explicit(
                &e->waiting, &cur, cur + 1,
                memory_order_acq_rel, memory_order_relaxed)) {
            atomic_max_u64(&e->peak_waiting, cur + 1);
            return true;
        }
    }
}

static void wake_fd_signal(int wfd) {
    if (wfd < 0) return;
    uint64_t one = 1;
    ssize_t r = write(wfd, &one, sizeof(one));
    (void)r;
}

static void wake_all_workers(Engine *e, uint32_t self_idx) {
    if (e->n_workers <= 1) return;
    for (uint32_t s = 0; s < e->n_workers; s++) {
        if (s == self_idx) continue;
        wake_fd_signal(e->workers[s].wake_fd);
    }
}

static void wake_parked_slot_waiters(Engine *e) {
    uint32_t mask = atomic_load_explicit(&e->parked_mask, memory_order_seq_cst);
    if (mask == 0) return;
    mask = atomic_exchange_explicit(&e->parked_mask, 0, memory_order_acq_rel);
    for (uint32_t s = 0; s < e->n_workers; s++) {
        if (mask & (1U << s)) {
            wake_fd_signal(e->workers[s].wake_fd);
        }
    }
}

static inline void release_waiting(Worker *w, uint64_t n) {
    Engine *e = w->e;
    w->local_waiting -= n;
    if (e->n_workers > 1 && e->max_active < e->count) {
        atomic_fetch_sub_explicit(&e->waiting, n, memory_order_seq_cst);
        wake_parked_slot_waiters(e);
    } else {
        atomic_fetch_sub_explicit(&e->waiting, n, memory_order_release);
    }
}

static inline void wf_release_io(Workflow *wf) {
    if (wf->fd >= 0) {
        close(wf->fd);
        wf->fd = -1;
    }
    if (wf->req_buf) {
        free(wf->req_buf);
        wf->req_buf = NULL;
    }
    if (wf->rx_buf) {
        free(wf->rx_buf);
        wf->rx_buf = NULL;
    }
    wf->req_len = 0;
    wf->req_off = 0;
    wf->rx_len = 0;
    wf->rx_cap = 0;
    wf->hdr_end = -1;
    wf->content_len = -1;
    wf->status = 0;
}

static void wf_fail(Worker *w, uint32_t id) {
    Engine *e = w->e;
    Workflow *wf = worker_wf(w, id);
    wf_release_io(wf);
    store_update_state(&e->store, id, ST_FAILED);
    wf->state = WF_FAILED;
    atomic_fetch_add_explicit(&e->failed, 1, memory_order_relaxed);
    release_waiting(w, 1);
}

static bool epoll_set(Worker *w, int op, int fd, uint32_t events, uint32_t id, uint8_t attempts) {
    struct epoll_event ev;
    ev.events = events;
    ev.data.u64 = ((uint64_t)attempts << 32) | (uint64_t)id;
    return epoll_ctl(w->epfd, op, fd, &ev) == 0;
}

static void wf_try_write(Worker *w, uint32_t id, bool in_epoll) {
    Workflow *wf = worker_wf(w, id);
    while (wf->req_off < wf->req_len) {
        ssize_t n = send(wf->fd, wf->req_buf + wf->req_off,
                         wf->req_len - wf->req_off, MSG_NOSIGNAL);
        if (n > 0) {
            wf->req_off += (uint32_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            wf_fail(w, id);
            return;
        }
    }
    if (wf->req_off < wf->req_len) {
        wf->state = WF_WRITING;
        if (!in_epoll) {
            if (!epoll_set(w, EPOLL_CTL_ADD, wf->fd, EPOLLOUT, id, wf->attempts)) {
                wf_fail(w, id);
            }
        }
        return;
    }
    free(wf->req_buf);
    wf->req_buf = NULL;
    wf->req_len = 0;
    wf->req_off = 0;
    wf->state = WF_READING;
    wf->hdr_end = -1;
    wf->content_len = -1;
    wf->status = 0;
    int op = in_epoll ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    if (!epoll_set(w, op, wf->fd, EPOLLIN, id, wf->attempts)) {
        wf_fail(w, id);
    }
}

static void wf_start_attempt(Worker *w, uint32_t id) {
    Engine *e = w->e;
    Workflow *wf = worker_wf(w, id);
    wf->attempts++;
    uint32_t shard = id % e->shards;
    uint32_t octet = shard + 1;

    char tmp[128];
    int n = snprintf(tmp, sizeof(tmp),
                     "GET /wf/%" PRIu32 " HTTP/1.1\r\n"
                     "Host: 127.0.0.%" PRIu32 ":%" PRIu32 "\r\n"
                     "Connection: close\r\n\r\n",
                     id, octet, e->port);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) {
        wf_fail(w, id);
        return;
    }

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        wf_fail(w, id);
        return;
    }
    wf->fd = fd;
    wf->req_buf = xmalloc((size_t)n);
    memcpy(wf->req_buf, tmp, (size_t)n);
    wf->req_len = (uint32_t)n;
    wf->req_off = 0;

    int rc = connect(fd, (const struct sockaddr *)&e->shard_addrs[shard],
                     sizeof(struct sockaddr_in));
    if (rc == 0) {
        wf_try_write(w, id, false);
    } else if (errno == EINPROGRESS) {
        wf->state = WF_CONNECTING;
        if (!epoll_set(w, EPOLL_CTL_ADD, fd, EPOLLOUT, id, wf->attempts)) {
            wf_fail(w, id);
        }
    } else {
        wf_fail(w, id);
    }
}

/* Returns 1 if headers parsed, 0 if incomplete, -1 if malformed. */
static int wf_parse_headers(Workflow *wf) {
    if (wf->rx_len < 4) return 0;
    const char *buf = wf->rx_buf;
    uint32_t limit = wf->rx_len - 3;
    int32_t hdr_sep = -1;
    for (uint32_t i = 0; i < limit; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            hdr_sep = (int32_t)i;
            break;
        }
    }
    if (hdr_sep < 0) return 0;

    const char *line_end = memchr(buf, '\r', (size_t)hdr_sep + 1);
    if (!line_end || line_end[1] != '\n') return -1;
    size_t slen = (size_t)(line_end - buf);
    if (slen < 12) return -1;
    if (memcmp(buf, "HTTP/1.", 7) != 0) return -1;
    if (buf[7] != '0' && buf[7] != '1') return -1;
    if (buf[8] != ' ') return -1;
    if (!isdigit((unsigned char)buf[9]) ||
        !isdigit((unsigned char)buf[10]) ||
        !isdigit((unsigned char)buf[11])) {
        return -1;
    }
    if (slen > 12 && buf[12] != ' ') return -1;
    wf->status = (uint16_t)((buf[9] - '0') * 100 +
                            (buf[10] - '0') * 10 +
                            (buf[11] - '0'));
    wf->content_len = -1;

    const char *p = line_end + 2;
    const char *end = buf + hdr_sep + 2;
    while (p < end) {
        const char *eol = memchr(p, '\r', (size_t)(end - p));
        if (!eol || eol[1] != '\n') return -1;
        size_t hlen = (size_t)(eol - p);
        if (hlen >= 15 && strncasecmp(p, "Content-Length:", 15) == 0) {
            const char *v = p + 15;
            while (v < eol && (*v == ' ' || *v == '\t')) v++;
            const char *vend = eol;
            while (vend > v && (vend[-1] == ' ' || vend[-1] == '\t')) vend--;
            if (v == vend) return -1;
            int64_t val = 0;
            for (const char *c = v; c < vend; c++) {
                if (!isdigit((unsigned char)*c)) return -1;
                if (val > (INT64_MAX - 9) / 10) return -1;
                val = val * 10 + (*c - '0');
            }
            if (wf->content_len >= 0 && wf->content_len != val) return -1;
            wf->content_len = val;
        }
        p = eol + 2;
    }

    wf->hdr_end = hdr_sep + 4;
    return 1;
}

static void wf_finish_response(Worker *w, uint32_t id, uint64_t cur_ns) {
    Engine *e = w->e;
    Workflow *wf = worker_wf(w, id);
    const char *body = wf->rx_buf + wf->hdr_end;
    size_t avail = (size_t)(wf->rx_len - (uint32_t)wf->hdr_end);
    size_t body_len = (wf->content_len >= 0) ? (size_t)wf->content_len : avail;
    uint16_t status = wf->status;
    uint8_t attempts = wf->attempts;
    bool is_ok = (status == 200 && body_len == 2 && body[0] == 'o' && body[1] == 'k');

    wf_release_io(wf);

    if (is_ok) {
        if ((id & 1U) == 0) {
            store_insert_audit(&e->store, id);
            atomic_fetch_add_explicit(&e->branches, 1, memory_order_relaxed);
        }
        store_update_state(&e->store, id, ST_DONE);
        ledger_commit(&e->ledger, id, attempts);
        wf->state = WF_DONE;
        atomic_fetch_add_explicit(&e->completed, 1, memory_order_relaxed);
        release_waiting(w, 1);
    } else if (status == 503 && attempts < 3) {
        atomic_fetch_add_explicit(&e->retries, 1, memory_order_relaxed);
        wf->state = WF_RETRY_SLEEP;
        heap_push(&w->timers, cur_ns + e->retry_ms * 1000000ULL, id);
    } else {
        wf_fail(w, id);
    }
}

static void wf_on_read(Worker *w, uint32_t id, uint64_t cur_ns) {
    Workflow *wf = worker_wf(w, id);
    if (!wf->rx_buf) {
        wf->rx_buf = xmalloc(INIT_RX_CAP);
        wf->rx_cap = INIT_RX_CAP;
        wf->rx_len = 0;
    }
    for (;;) {
        if (wf->rx_len == wf->rx_cap) {
            if (wf->rx_cap >= MAX_RX_BYTES) {
                wf_fail(w, id);
                return;
            }
            uint32_t ncap = wf->rx_cap * 2;
            if (ncap > MAX_RX_BYTES) ncap = MAX_RX_BYTES;
            wf->rx_buf = xrealloc(wf->rx_buf, ncap);
            wf->rx_cap = ncap;
        }
        ssize_t n = recv(wf->fd, wf->rx_buf + wf->rx_len,
                         wf->rx_cap - wf->rx_len, 0);
        if (n > 0) {
            wf->rx_len += (uint32_t)n;
            if (wf->hdr_end < 0) {
                int pr = wf_parse_headers(wf);
                if (pr < 0) {
                    wf_fail(w, id);
                    return;
                }
            }
            if (wf->hdr_end >= 0 && wf->content_len >= 0) {
                int64_t body_got = (int64_t)(wf->rx_len - (uint32_t)wf->hdr_end);
                if (body_got >= wf->content_len) {
                    wf_finish_response(w, id, cur_ns);
                    return;
                }
            }
        } else if (n == 0) {
            if (wf->hdr_end < 0) {
                wf_fail(w, id);
                return;
            }
            if (wf->content_len >= 0 &&
                (int64_t)(wf->rx_len - (uint32_t)wf->hdr_end) < wf->content_len) {
                wf_fail(w, id);
                return;
            }
            wf_finish_response(w, id, cur_ns);
            return;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        } else {
            wf_fail(w, id);
            return;
        }
    }
}

static void trigger_cancel(Worker *w, uint64_t cur_ns) {
    if (w->local_cancelled) return;
    Engine *e = w->e;
    w->local_cancelled = true;
    w->timers.len = 0;

    uint64_t fire_ns = (cur_ns > 0) ? cur_ns : now_ns();
    if (fire_ns == 0) fire_ns = 1ULL;
    uint64_t expected = 0;
    if (atomic_compare_exchange_strong_explicit(
            &e->cancel_fire_ns, &expected, fire_ns,
            memory_order_seq_cst, memory_order_acquire)) {
        wake_all_workers(e, w->shard_idx);
    }

    uint64_t cleaned = 0;
    for (uint32_t k = 0; k < w->local_next; k++) {
        Workflow *wf = &w->wfs[k];
        if (wf->state == WF_NEW || wf->state == WF_DONE ||
            wf->state == WF_CANCELLED || wf->state == WF_FAILED) {
            continue;
        }
        uint32_t id = w->shard_idx + k * w->stride;
        wf_release_io(wf);
        store_update_state(&e->store, id, ST_CANCELLED);
        wf->state = WF_CANCELLED;
        cleaned++;
    }
    if (cleaned > 0) {
        atomic_fetch_add_explicit(&e->cleaned_up, cleaned, memory_order_relaxed);
        atomic_fetch_sub_explicit(&e->waiting, cleaned, memory_order_relaxed);
        w->local_waiting -= cleaned;
    }
}

static void launch_more(Worker *w) {
    Engine *e = w->e;
    while (w->local_next < w->local_count && !w->local_cancelled) {
        if (e->cancel_at_ms > 0) {
            uint64_t chk_ns = now_ns();
            if (is_cancelled(e) || chk_ns >= e->cancel_deadline_ns) {
                trigger_cancel(w, chk_ns);
                return;
            }
        }
        if (!try_acquire_waiting(e)) {
            return;
        }
        uint32_t k = w->local_next++;
        uint32_t id = w->shard_idx + k * w->stride;
        store_insert_started(&e->store, id);
        uint64_t cur_ns = now_ns();
        atomic_fetch_add_explicit(&e->started, 1, memory_order_relaxed);
        w->local_waiting++;
        Workflow *wf = &w->wfs[k];
        wf->state = WF_SLEEPING;
        uint64_t due = cur_ns + e->sleep_ms * 1000000ULL;
        heap_push(&w->timers, due, id);
    }
}

static void worker_run(Worker *w) {
    Engine *e = w->e;
    struct epoll_event events[EPOLL_BATCH_MAX];
    bool bounded_multi = (e->n_workers > 1 && e->max_active < e->count);

    launch_more(w);

    while (w->local_waiting > 0 || (w->local_next < w->local_count && !w->local_cancelled)) {
        uint64_t cur = now_ns();
        if (e->cancel_at_ms > 0 && !w->local_cancelled &&
            (is_cancelled(e) || cur >= e->cancel_deadline_ns)) {
            trigger_cancel(w, cur);
            break;
        }

        int popped = 0;
        while (popped < TIMER_BATCH_MAX && w->timers.len > 0 &&
               w->timers.nodes[0].deadline_ns <= cur) {
            if (e->cancel_at_ms > 0 && is_cancelled(e)) {
                trigger_cancel(w, now_ns());
                return;
            }
            TimerNode tn = heap_pop(&w->timers);
            Workflow *wf = worker_wf(w, tn.wf_id);
            if (wf->state == WF_SLEEPING || wf->state == WF_RETRY_SLEEP) {
                wf_start_attempt(w, tn.wf_id);
            }
            popped++;
        }

        if (w->local_next < w->local_count && !w->local_cancelled) {
            launch_more(w);
            if (w->local_cancelled) break;
        }
        if (w->local_waiting == 0 && (w->local_next >= w->local_count || w->local_cancelled)) {
            break;
        }

        uint64_t next_due = UINT64_MAX;
        if (w->timers.len > 0 && w->timers.nodes[0].deadline_ns < next_due) {
            next_due = w->timers.nodes[0].deadline_ns;
        }
        if (e->cancel_at_ms > 0 && !w->local_cancelled && e->cancel_deadline_ns < next_due) {
            next_due = e->cancel_deadline_ns;
        }

        struct timespec ts;
        struct timespec *tsp = NULL;
        bool may_block = true;
        if (next_due != UINT64_MAX) {
            cur = now_ns();
            if (next_due <= cur) {
                ts.tv_sec = 0;
                ts.tv_nsec = 0;
                may_block = false;
            } else {
                uint64_t diff = next_due - cur;
                ts.tv_sec = (time_t)(diff / 1000000000ULL);
                ts.tv_nsec = (long)(diff % 1000000000ULL);
            }
            tsp = &ts;
        }

        bool parked = false;
        if (may_block && bounded_multi && w->local_next < w->local_count && !w->local_cancelled) {
            atomic_fetch_or_explicit(&e->parked_mask, 1U << w->shard_idx, memory_order_seq_cst);
            if ((e->cancel_at_ms > 0 && is_cancelled(e)) ||
                atomic_load_explicit(&e->waiting, memory_order_seq_cst) < (uint64_t)e->max_active) {
                atomic_fetch_and_explicit(&e->parked_mask, ~(1U << w->shard_idx), memory_order_relaxed);
                continue;
            }
            parked = true;
        } else if (may_block && e->cancel_at_ms > 0 && is_cancelled(e)) {
            trigger_cancel(w, now_ns());
            break;
        }

        int n = epoll_pwait2(w->epfd, events, EPOLL_BATCH_MAX, tsp, NULL);
        if (parked) {
            atomic_fetch_and_explicit(&e->parked_mask, ~(1U << w->shard_idx), memory_order_relaxed);
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("epoll_pwait2");
            exit(2);
        }

        for (int i = 0; i < n; i++) {
            if (events[i].data.u64 == EV_WAKE_TAG) {
                uint64_t dummy;
                while (read(w->wake_fd, &dummy, sizeof(dummy)) > 0) {}
            }
        }

        cur = now_ns();
        if (e->cancel_at_ms > 0 && !w->local_cancelled &&
            (is_cancelled(e) || cur >= e->cancel_deadline_ns)) {
            trigger_cancel(w, cur);
            break;
        }

        for (int i = 0; i < n; i++) {
            uint64_t tag = events[i].data.u64;
            if (tag == EV_WAKE_TAG) continue;
            if (e->cancel_at_ms > 0 && is_cancelled(e)) {
                trigger_cancel(w, now_ns());
                return;
            }
            uint32_t id = (uint32_t)(tag & 0xffffffffULL);
            uint8_t att = (uint8_t)(tag >> 32);
            Workflow *wf = worker_wf(w, id);
            if (wf->attempts != att || wf->fd < 0) continue;

            uint32_t ev = events[i].events;
            if (wf->state == WF_CONNECTING) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(wf->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 ||
                    so_err != 0) {
                    wf_fail(w, id);
                    continue;
                }
                wf_try_write(w, id, true);
            } else if (wf->state == WF_WRITING) {
                if (ev & (EPOLLERR | EPOLLHUP)) {
                    wf_fail(w, id);
                    continue;
                }
                wf_try_write(w, id, true);
            } else if (wf->state == WF_READING) {
                if ((ev & EPOLLERR) && !(ev & EPOLLIN)) {
                    wf_fail(w, id);
                    continue;
                }
                wf_on_read(w, id, cur);
            }
        }

        if (w->local_next < w->local_count && !w->local_cancelled) {
            launch_more(w);
        }
    }
}

static void *worker_thread(void *arg) {
    worker_run((Worker *)arg);
    return NULL;
}

/* ---- CLI parsing ---- */

static bool parse_u64(const char *s, uint64_t *out) {
    if (!s || !*s || *s == '-' || *s == '+') return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return false;
    *out = (uint64_t)v;
    return true;
}

static const char *match_flag(int argc, char **argv, int *i, const char *name) {
    size_t nlen = strlen(name);
    const char *arg = argv[*i];
    if (strcmp(arg, name) == 0) {
        if (*i + 1 >= argc) {
            fprintf(stderr, "missing value for %s\n", name);
            exit(2);
        }
        (*i)++;
        return argv[*i];
    }
    if (strncmp(arg, name, nlen) == 0 && arg[nlen] == '=') {
        return arg + nlen + 1;
    }
    return NULL;
}

static void print_json_escaped(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
            case '"': fputs("\\\"", stdout); break;
            case '\\': fputs("\\\\", stdout); break;
            case '\b': fputs("\\b", stdout); break;
            case '\f': fputs("\\f", stdout); break;
            case '\n': fputs("\\n", stdout); break;
            case '\r': fputs("\\r", stdout); break;
            case '\t': fputs("\\t", stdout); break;
            default:
                if (c < 0x20) {
                    fprintf(stdout, "\\u%04x", c);
                } else {
                    putchar(c);
                }
        }
    }
}

static void usage(void) {
    fprintf(stderr,
            "usage: c-wf [--port P] [--shards S] [--count C] [--store map|sqlite]\n"
            "            [--sleep-ms D] [--retry-ms R] [--cancel-at-ms K]\n"
            "            [--impl NAME] [--concurrency N] [--rt multi|current]\n");
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    uint64_t rss0_kib = 0, hwm0_kib = 0;
    read_proc_rss_kib(&rss0_kib, &hwm0_kib);
    (void)hwm0_kib;

    uint64_t port = 18080;
    uint64_t shards = 4;
    uint64_t count = 10000;
    uint64_t sleep_ms = 10;
    uint64_t retry_ms = 5;
    uint64_t cancel_at_ms = 0;
    uint64_t concurrency = 0;
    const char *store_name = "map";
    const char *impl_override = NULL;
    const char *rt_name = "current";

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage();
            return 0;
        } else if ((val = match_flag(argc, argv, &i, "--port")) != NULL) {
            if (!parse_u64(val, &port)) { fprintf(stderr, "invalid --port\n"); return 2; }
        } else if ((val = match_flag(argc, argv, &i, "--shards")) != NULL) {
            if (!parse_u64(val, &shards)) { fprintf(stderr, "invalid --shards\n"); return 2; }
        } else if ((val = match_flag(argc, argv, &i, "--count")) != NULL) {
            if (!parse_u64(val, &count)) { fprintf(stderr, "invalid --count\n"); return 2; }
        } else if ((val = match_flag(argc, argv, &i, "--sleep-ms")) != NULL) {
            if (!parse_u64(val, &sleep_ms)) { fprintf(stderr, "invalid --sleep-ms\n"); return 2; }
        } else if ((val = match_flag(argc, argv, &i, "--retry-ms")) != NULL) {
            if (!parse_u64(val, &retry_ms)) { fprintf(stderr, "invalid --retry-ms\n"); return 2; }
        } else if ((val = match_flag(argc, argv, &i, "--cancel-at-ms")) != NULL) {
            if (!parse_u64(val, &cancel_at_ms)) { fprintf(stderr, "invalid --cancel-at-ms\n"); return 2; }
        } else if ((val = match_flag(argc, argv, &i, "--concurrency")) != NULL) {
            if (!parse_u64(val, &concurrency)) { fprintf(stderr, "invalid --concurrency\n"); return 2; }
        } else if ((val = match_flag(argc, argv, &i, "--store")) != NULL) {
            store_name = val;
        } else if ((val = match_flag(argc, argv, &i, "--impl")) != NULL) {
            impl_override = val;
        } else if ((val = match_flag(argc, argv, &i, "--rt")) != NULL) {
            rt_name = val;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            usage();
            return 2;
        }
    }

    if (port < 1 || port > 65535) {
        fprintf(stderr, "--port must be 1..65535\n");
        return 2;
    }
    if (shards < 1 || shards > MAX_SHARDS) {
        fprintf(stderr, "--shards must be 1..%d\n", MAX_SHARDS);
        return 2;
    }
    if (count > UINT32_MAX) {
        fprintf(stderr, "--count too large\n");
        return 2;
    }
    bool is_sqlite = false;
    if (strcmp(store_name, "map") == 0) {
        is_sqlite = false;
    } else if (strcmp(store_name, "sqlite") == 0) {
        is_sqlite = true;
    } else {
        fprintf(stderr, "--store must be map or sqlite\n");
        return 2;
    }
    bool is_multi = false;
    if (strcmp(rt_name, "current") == 0) {
        is_multi = false;
    } else if (strcmp(rt_name, "multi") == 0) {
        is_multi = true;
    } else {
        fprintf(stderr, "--rt must be multi or current\n");
        return 2;
    }
    const char *impl_name = impl_override ? impl_override
                                          : (is_multi ? "c-epoll-sm-4c" : "c-epoll-sm");

    uint32_t max_active = (uint32_t)count;
    if (concurrency > 0 && concurrency < count) {
        max_active = (uint32_t)concurrency;
    }

    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rlim_t want = (rlim_t)max_active + 4096;
        if (want > rl.rlim_cur) {
            rl.rlim_cur = (want <= rl.rlim_max) ? want : rl.rlim_max;
            (void)setrlimit(RLIMIT_NOFILE, &rl);
        }
    }

    Engine e;
    memset(&e, 0, sizeof(e));
    e.port = (uint32_t)port;
    e.shards = (uint32_t)shards;
    e.count = (uint32_t)count;
    e.max_active = max_active;
    e.n_workers = is_multi ? MULTI_WORKERS : 1U;
    e.sleep_ms = sleep_ms;
    e.retry_ms = retry_ms;
    e.cancel_at_ms = cancel_at_ms;
    e.is_sqlite = is_sqlite;
    e.impl = impl_name;

    atomic_init(&e.started, 0);
    atomic_init(&e.completed, 0);
    atomic_init(&e.cleaned_up, 0);
    atomic_init(&e.failed, 0);
    atomic_init(&e.retries, 0);
    atomic_init(&e.branches, 0);
    atomic_init(&e.waiting, 0);
    atomic_init(&e.peak_waiting, 0);
    atomic_init(&e.cancel_fire_ns, 0);
    atomic_init(&e.parked_mask, 0);

    for (uint32_t s = 0; s < e.shards; s++) {
        memset(&e.shard_addrs[s], 0, sizeof(struct sockaddr_in));
        e.shard_addrs[s].sin_family = AF_INET;
        e.shard_addrs[s].sin_port = htons((uint16_t)e.port);
        e.shard_addrs[s].sin_addr.s_addr = htonl(0x7f000000U | (s + 1U));
    }

    for (uint32_t s = 0; s < e.n_workers; s++) {
        Worker *w = &e.workers[s];
        w->e = &e;
        w->shard_idx = s;
        w->stride = e.n_workers;
        w->local_count = (e.count > s) ? (1U + (e.count - 1U - s) / e.n_workers) : 0U;
        w->local_next = 0;
        w->local_waiting = 0;
        w->local_cancelled = false;
        w->epfd = epoll_create1(EPOLL_CLOEXEC);
        if (w->epfd < 0) {
            perror("epoll_create1");
            return 2;
        }
        w->wake_fd = -1;
        if (e.n_workers > 1) {
            w->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (w->wake_fd < 0) {
                perror("eventfd");
                return 2;
            }
            struct epoll_event ev;
            ev.events = EPOLLIN;
            ev.data.u64 = EV_WAKE_TAG;
            if (epoll_ctl(w->epfd, EPOLL_CTL_ADD, w->wake_fd, &ev) != 0) {
                perror("epoll_ctl(wake_fd)");
                return 2;
            }
        }
        if (w->local_count > 0) {
            w->wfs = xcalloc(w->local_count, sizeof(Workflow));
            for (uint32_t k = 0; k < w->local_count; k++) {
                w->wfs[k].fd = -1;
                w->wfs[k].hdr_end = -1;
                w->wfs[k].content_len = -1;
            }
        }
        heap_init(&w->timers);
    }

    store_init(&e.store, e.is_sqlite);
    ledger_init(&e.ledger);

    uint64_t t0 = now_ns();
    e.cancel_deadline_ns = (e.cancel_at_ms > 0)
                               ? (t0 + e.cancel_at_ms * 1000000ULL)
                               : UINT64_MAX;

    if (e.n_workers == 1) {
        worker_run(&e.workers[0]);
    } else {
        pthread_t threads[MULTI_WORKERS];
        for (uint32_t s = 0; s < e.n_workers; s++) {
            int rc = pthread_create(&threads[s], NULL, worker_thread, &e.workers[s]);
            if (rc != 0) {
                fprintf(stderr, "pthread_create failed: %s\n", strerror(rc));
                return 2;
            }
        }
        for (uint32_t s = 0; s < e.n_workers; s++) {
            pthread_join(threads[s], NULL);
        }
    }

    uint64_t t1 = now_ns();
    uint64_t wall_ms = (t1 >= t0) ? (t1 - t0) / 1000000ULL : 0;

    uint64_t started = atomic_load_explicit(&e.started, memory_order_acquire);
    uint64_t completed = atomic_load_explicit(&e.completed, memory_order_acquire);
    uint64_t cleaned_up = atomic_load_explicit(&e.cleaned_up, memory_order_acquire);
    uint64_t failed = atomic_load_explicit(&e.failed, memory_order_acquire);
    uint64_t retries = atomic_load_explicit(&e.retries, memory_order_acquire);
    uint64_t branches = atomic_load_explicit(&e.branches, memory_order_acquire);
    uint64_t peak_waiting = atomic_load_explicit(&e.peak_waiting, memory_order_acquire);
    uint64_t cancel_fire_ns = atomic_load_explicit(&e.cancel_fire_ns, memory_order_acquire);
    uint64_t cancel_done_ns = (e.cancel_at_ms > 0 && cancel_fire_ns > 0) ? t1 : 0;
    uint64_t cancel_delay_us = (cancel_done_ns > cancel_fire_ns)
                                   ? (cancel_done_ns - cancel_fire_ns) / 1000ULL
                                   : 0;
    uint64_t cancel_from_deadline_us = (cancel_done_ns > e.cancel_deadline_ns)
                                           ? (cancel_done_ns - e.cancel_deadline_ns) / 1000ULL
                                           : 0;

    uint64_t rss_end = 0, rss_kib = 0;
    read_proc_rss_kib(&rss_end, &rss_kib);
    if (rss_end > rss_kib) rss_kib = rss_end;
    uint64_t rss_delta_kib = (rss_kib > rss0_kib) ? (rss_kib - rss0_kib) : 0;

    printf("{\"suite\":\"workflows\",\"impl\":\"");
    print_json_escaped(e.impl);
    printf("\",\"store\":\"%s\",\"count\":%" PRIu32
           ",\"started\":%" PRIu64 ",\"completed\":%" PRIu64
           ",\"cleaned_up\":%" PRIu64 ",\"failed\":%" PRIu64
           ",\"retries\":%" PRIu64 ",\"branches\":%" PRIu64
           ",\"peak_waiting\":%" PRIu64 ",\"wall_ms\":%" PRIu64
           ",\"cancel_delay_us\":%" PRIu64 ",\"cancel_from_deadline_us\":%" PRIu64
           ",\"rss_delta_kib\":%" PRIu64 ",\"rss_kib\":%" PRIu64
           ",\"checksum\":%" PRIu64 "}\n",
           store_name, e.count, started, completed, cleaned_up,
           failed, retries, branches, peak_waiting, wall_ms,
           cancel_delay_us, cancel_from_deadline_us, rss_delta_kib, rss_kib, e.ledger.checksum);
    fflush(stdout);

    bool ok = (failed == 0) &&
              (e.cancel_at_ms == 0
                   ? (completed == (uint64_t)e.count)
                   : (completed + cleaned_up == started));

    for (uint32_t s = 0; s < e.n_workers; s++) {
        Worker *w = &e.workers[s];
        for (uint32_t k = 0; k < w->local_count; k++) {
            wf_release_io(&w->wfs[k]);
        }
        free(w->wfs);
        heap_free(&w->timers);
        if (w->wake_fd >= 0) close(w->wake_fd);
        close(w->epfd);
    }
    store_close(&e.store);
    ledger_destroy(&e.ledger);

    return ok ? 0 : 1;
}