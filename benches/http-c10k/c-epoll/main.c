#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define IMPL_NAME "c-epoll"
#define MAX_SHARDS 63u
#define LISTEN_BACKLOG 4096
#define ACCEPT_BATCH 512u
#define ACCEPT_TRANSIENT_LIMIT 64u
#define CONNECT_BATCH 256u
#define MAX_HTTP_HEAD 16384u
#define MAX_WS_FRAME 65536u
#define EP_EVENTS_MAX 2048
#define LAT_CAP_PER_SHARD 4096u
#define LISTENER_TOK UINT64_MAX

#define EV_IN  1u
#define EV_OUT 2u

static const char WS_GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

static const uint8_t RESP_200_CLOSE[] =
    "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
static const uint8_t RESP_200_KA[] =
    "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok";
static const uint8_t RESP_503_CLOSE[] =
    "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 5\r\nConnection: close\r\n\r\nretry";

enum {
    RK_200_CLOSE = 0,
    RK_200_KA = 1,
    RK_503_CLOSE = 2,
    RK_200_STOP = 3,
};

typedef enum {
    MODE_BARRIER = 0,
    MODE_ACTIVE = 1,
    MODE_RECONNECT = 2,
    MODE_DELAY = 3,
} HttpMode;

static volatile sig_atomic_t g_sig_stop = 0;

static void on_term_signal(int sig) {
    (void)sig;
    g_sig_stop = 1;
}

/* ---------- Time & hashing ---------- */

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t make_deadline(uint64_t start, uint64_t timeout_ms) {
    if (timeout_ms == 0) return 0;
    if (timeout_ms > (UINT64_MAX - start) / 1000000ULL) return UINT64_MAX;
    return start + timeout_ms * 1000000ULL;
}

static inline uint64_t mix64(uint64_t x) {
    uint64_t z = x + 0x9e3779b97f4a7c15ULL;
    uint64_t a = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    uint64_t b = (a ^ (a >> 27)) * 0x94d049bb133111ebULL;
    return b ^ (b >> 31);
}

static inline uint64_t checksum_tag(uint64_t id, uint64_t val) {
    return mix64(id ^ mix64(val));
}

static inline uint64_t shard_share(uint64_t total, uint64_t shards, uint64_t s) {
    uint64_t base = total / shards;
    uint64_t rem = total % shards;
    return base + (s < rem ? 1ULL : 0ULL);
}

static inline uint32_t loopback_ip_host(uint64_t shard) {
    return 0x7f000001u + (uint32_t)(shard % 250u);
}

static inline size_t grow_cap(size_t cap, size_t min_need) {
    size_t nc = cap < 64 ? 64 : cap + (cap >> 1);
    if (nc < min_need) nc = min_need;
    return nc;
}

/* ---------- Inline RFC 3174 SHA-1 ---------- */

static inline uint32_t rol32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32u - n));
}

static void sha1_block(uint32_t state[5], const uint8_t blk[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24) |
               ((uint32_t)blk[i * 4 + 1] << 16) |
               ((uint32_t)blk[i * 4 + 2] << 8) |
               ((uint32_t)blk[i * 4 + 3]);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];

    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = t;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

static void sha1_compute(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t state[5] = {
        0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u
    };
    uint64_t total_bits = (uint64_t)len * 8ULL;

    while (len >= 64) {
        sha1_block(state, data);
        data += 64;
        len -= 64;
    }

    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    if (len > 0) memcpy(tail, data, len);
    tail[len] = 0x80u;

    size_t pad_blocks = (len + 1 + 8 <= 64) ? 1 : 2;
    size_t len_off = pad_blocks * 64 - 8;
    for (int i = 0; i < 8; i++) {
        tail[len_off + i] = (uint8_t)(total_bits >> (56 - i * 8));
    }
    sha1_block(state, tail);
    if (pad_blocks == 2) sha1_block(state, tail + 64);

    for (int i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(state[i]);
    }
}

/* ---------- Inline Base64 ---------- */

static size_t base64_encode(const uint8_t *in, size_t len, char *out) {
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = T[(v >> 18) & 0x3fu];
        out[o++] = T[(v >> 12) & 0x3fu];
        out[o++] = T[(v >> 6) & 0x3fu];
        out[o++] = T[v & 0x3fu];
        i += 3;
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        out[o++] = T[(v >> 18) & 0x3fu];
        out[o++] = T[(v >> 12) & 0x3fu];
        out[o++] = (i + 1 < len) ? T[(v >> 6) & 0x3fu] : '=';
        out[o++] = '=';
    }
    out[o] = '\0';
    return o;
}

static bool ws_accept_from_key(const uint8_t *key, size_t klen, char out[29]) {
    if (klen == 0 || klen > 256) return false;
    uint8_t buf[256 + 36];
    memcpy(buf, key, klen);
    memcpy(buf + klen, WS_GUID, 36);
    uint8_t digest[20];
    sha1_compute(buf, klen + 36, digest);
    base64_encode(digest, 20, out);
    return true;
}

static void ws_nonce_for(uint64_t id, uint8_t out[16]) {
    uint64_t lo = mix64(id + 0x1234ULL);
    uint64_t hi = mix64(lo ^ 0x5678ULL);
    for (int i = 0; i < 8; i++) {
        out[i] = (uint8_t)((lo >> (i * 8)) & 0xffu);
        out[8 + i] = (uint8_t)((hi >> (i * 8)) & 0xffu);
    }
}

static void ws_mask_for(uint64_t id, uint64_t round, uint8_t out[4]) {
    uint64_t m = mix64(id ^ mix64(round + 1ULL));
    out[0] = (uint8_t)(m & 0xffu);
    out[1] = (uint8_t)((m >> 8) & 0xffu);
    out[2] = (uint8_t)((m >> 16) & 0xffu);
    out[3] = (uint8_t)((m >> 24) & 0xffu);
    if ((out[0] | out[1] | out[2] | out[3]) == 0) {
        out[0] = 1;
        out[1] = 2;
        out[2] = 3;
        out[3] = 4;
    }
}

/* ---------- Compact heap buffer (freed immediately when empty) ---------- */

typedef struct {
    uint8_t *data;
    uint32_t len;
    uint32_t cap;
} Buf;

static inline void buf_free(Buf *b) {
    if (b->data) {
        free(b->data);
        b->data = NULL;
    }
    b->len = 0;
    b->cap = 0;
}

static bool buf_append(Buf *b, const uint8_t *src, size_t n) {
    if (n == 0) return true;
    if (n > (size_t)UINT32_MAX - b->len) return false;
    uint32_t need = b->len + (uint32_t)n;
    if (need > b->cap) {
        size_t nc = b->cap ? (size_t)b->cap + ((size_t)b->cap >> 1) : 64u;
        if (nc < need) nc = need;
        if (nc > UINT32_MAX) nc = UINT32_MAX;
        uint8_t *p = realloc(b->data, nc);
        if (!p) return false;
        b->data = p;
        b->cap = (uint32_t)nc;
    }
    memcpy(b->data + b->len, src, n);
    b->len = need;
    return true;
}

static inline void buf_consume(Buf *b, size_t n) {
    if (n >= b->len) {
        buf_free(b);
    } else if (n > 0) {
        memmove(b->data, b->data + n, b->len - n);
        b->len -= (uint32_t)n;
    }
}

typedef struct {
    size_t *data;
    size_t len;
    size_t cap;
} SizeVec;

static inline void svec_free(SizeVec *v) {
    free(v->data);
    v->data = NULL;
    v->len = 0;
    v->cap = 0;
}

static bool svec_push(SizeVec *v, size_t val) {
    if (v->len == v->cap) {
        size_t nc = grow_cap(v->cap, v->len + 1);
        size_t *p = realloc(v->data, nc * sizeof(size_t));
        if (!p) return false;
        v->data = p;
        v->cap = nc;
    }
    v->data[v->len++] = val;
    return true;
}

/* ---------- Indexed min-heap timer (for HTTP delay mode) ---------- */

typedef struct {
    uint64_t due_ns;
    uint32_t slot;
} TimerNode;

typedef struct {
    TimerNode *heap;
    size_t len;
    size_t cap;
    int32_t *pos; /* indexed by slot; -1 if not scheduled */
    size_t pos_cap;
} TimerHeap;

static void theap_free(TimerHeap *th) {
    free(th->heap);
    free(th->pos);
    memset(th, 0, sizeof(*th));
}

static bool theap_ensure_slot(TimerHeap *th, size_t slot) {
    if (slot < th->pos_cap) return true;
    size_t nc = grow_cap(th->pos_cap, slot + 1);
    int32_t *p = realloc(th->pos, nc * sizeof(int32_t));
    if (!p) return false;
    for (size_t i = th->pos_cap; i < nc; i++) p[i] = -1;
    th->pos = p;
    th->pos_cap = nc;
    return true;
}

static inline void theap_swap(TimerHeap *th, size_t i, size_t j) {
    TimerNode tmp = th->heap[i];
    th->heap[i] = th->heap[j];
    th->heap[j] = tmp;
    th->pos[th->heap[i].slot] = (int32_t)i;
    th->pos[th->heap[j].slot] = (int32_t)j;
}

static void theap_sift_up(TimerHeap *th, size_t i) {
    while (i > 0) {
        size_t p = (i - 1) >> 1;
        if (th->heap[p].due_ns <= th->heap[i].due_ns) break;
        theap_swap(th, i, p);
        i = p;
    }
}

static void theap_sift_down(TimerHeap *th, size_t i) {
    for (;;) {
        size_t l = i * 2 + 1;
        size_t r = l + 1;
        size_t s = i;
        if (l < th->len && th->heap[l].due_ns < th->heap[s].due_ns) s = l;
        if (r < th->len && th->heap[r].due_ns < th->heap[s].due_ns) s = r;
        if (s == i) break;
        theap_swap(th, i, s);
        i = s;
    }
}

static void theap_remove(TimerHeap *th, size_t slot) {
    if (slot >= th->pos_cap) return;
    int32_t idx = th->pos[slot];
    if (idx < 0) return;
    size_t i = (size_t)idx;
    size_t last = th->len - 1;
    th->pos[slot] = -1;
    th->len = last;
    if (i < last) {
        th->heap[i] = th->heap[last];
        th->pos[th->heap[i].slot] = (int32_t)i;
        theap_sift_up(th, i);
        theap_sift_down(th, i);
    }
}

static bool theap_set(TimerHeap *th, size_t slot, uint64_t due_ns) {
    if (slot > UINT32_MAX) return false;
    if (!theap_ensure_slot(th, slot)) return false;
    if (th->pos[slot] >= 0) {
        size_t i = (size_t)th->pos[slot];
        th->heap[i].due_ns = due_ns;
        theap_sift_up(th, i);
        theap_sift_down(th, i);
        return true;
    }
    if (th->len == th->cap) {
        size_t nc = grow_cap(th->cap, th->len + 1);
        TimerNode *p = realloc(th->heap, nc * sizeof(TimerNode));
        if (!p) return false;
        th->heap = p;
        th->cap = nc;
    }
    size_t i = th->len++;
    th->heap[i].due_ns = due_ns;
    th->heap[i].slot = (uint32_t)slot;
    th->pos[slot] = (int32_t)i;
    theap_sift_up(th, i);
    return true;
}

static bool theap_pop_due(TimerHeap *th, uint64_t now, size_t *slot_out) {
    if (th->len == 0 || th->heap[0].due_ns > now) return false;
    uint32_t slot = th->heap[0].slot;
    theap_remove(th, slot);
    *slot_out = slot;
    return true;
}

/* ---------- Global u64 hash set for delay retry-503 ---------- */

typedef struct {
    pthread_mutex_t mu;
    uint64_t *keys; /* stores id + 1; 0 means empty */
    size_t cap;
    size_t len;
    bool seen_max;
} U64Set;

static void u64set_init(U64Set *s) {
    memset(s, 0, sizeof(*s));
    pthread_mutex_init(&s->mu, NULL);
}

static void u64set_destroy(U64Set *s) {
    pthread_mutex_destroy(&s->mu);
    free(s->keys);
    s->keys = NULL;
    s->cap = 0;
    s->len = 0;
}

static bool u64set_insert_first(U64Set *s, uint64_t id) {
    pthread_mutex_lock(&s->mu);
    if (id == UINT64_MAX) {
        bool first = !s->seen_max;
        s->seen_max = true;
        pthread_mutex_unlock(&s->mu);
        return first;
    }
    uint64_t k = id + 1ULL;
    if (s->len * 10 >= s->cap * 7) {
        size_t nc = s->cap ? s->cap * 2 : 1024;
        uint64_t *nk = calloc(nc, sizeof(uint64_t));
        if (!nk) {
            pthread_mutex_unlock(&s->mu);
            return false;
        }
        size_t mask = nc - 1;
        for (size_t i = 0; i < s->cap; i++) {
            uint64_t ok = s->keys[i];
            if (ok == 0) continue;
            size_t j = (size_t)mix64(ok) & mask;
            while (nk[j] != 0) j = (j + 1) & mask;
            nk[j] = ok;
        }
        free(s->keys);
        s->keys = nk;
        s->cap = nc;
    }
    size_t mask = s->cap - 1;
    size_t j = (size_t)mix64(k) & mask;
    while (s->keys[j] != 0) {
        if (s->keys[j] == k) {
            pthread_mutex_unlock(&s->mu);
            return false;
        }
        j = (j + 1) & mask;
    }
    s->keys[j] = k;
    s->len++;
    pthread_mutex_unlock(&s->mu);
    return true;
}

/* ---------- Shared counters & startup barrier ---------- */

typedef struct {
    _Atomic uint64_t in_flight;
    _Atomic uint64_t peak;
    _Atomic uint64_t released;
    _Atomic uint64_t completed;
    _Atomic uint64_t failed;
    _Atomic uint64_t frames_ok;
    _Atomic uint64_t checksum;
    _Atomic uint64_t stop;
    _Atomic uint64_t ready_shards;
    pthread_mutex_t boot_mu;
    pthread_cond_t boot_cv;
    bool port_ready;
    uint16_t bound_port;
} Counters;

static void ctrs_init(Counters *c) {
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->boot_mu, NULL);
    pthread_cond_init(&c->boot_cv, NULL);
}

static void ctrs_destroy(Counters *c) {
    pthread_cond_destroy(&c->boot_cv);
    pthread_mutex_destroy(&c->boot_mu);
}

static inline void atomic_update_max(_Atomic uint64_t *at, uint64_t val) {
    uint64_t prev = atomic_load_explicit(at, memory_order_acquire);
    while (val > prev) {
        if (atomic_compare_exchange_weak_explicit(
                at, &prev, val, memory_order_acq_rel, memory_order_acquire)) {
            break;
        }
    }
}

static inline uint64_t ctr_enter(Counters *c) {
    uint64_t cur = atomic_fetch_add_explicit(&c->in_flight, 1ULL, memory_order_acq_rel) + 1ULL;
    atomic_update_max(&c->peak, cur);
    return cur;
}

static inline void ctr_leave(Counters *c) {
    atomic_fetch_sub_explicit(&c->in_flight, 1ULL, memory_order_acq_rel);
}

static inline void ctr_release(Counters *c) {
    atomic_store_explicit(&c->released, 1ULL, memory_order_release);
}

static inline bool ctr_is_released(Counters *c) {
    return atomic_load_explicit(&c->released, memory_order_acquire) != 0ULL;
}

static inline void ctr_stop(Counters *c) {
    atomic_store_explicit(&c->stop, 1ULL, memory_order_release);
    pthread_mutex_lock(&c->boot_mu);
    pthread_cond_broadcast(&c->boot_cv);
    pthread_mutex_unlock(&c->boot_mu);
}

static inline bool ctr_is_stopped(Counters *c) {
    return g_sig_stop || atomic_load_explicit(&c->stop, memory_order_acquire) != 0ULL;
}

static inline void ctr_mark_ready(Counters *c, uint64_t shard, uint16_t port) {
    atomic_fetch_add_explicit(&c->ready_shards, 1ULL, memory_order_acq_rel);
    pthread_mutex_lock(&c->boot_mu);
    if (shard == 0) {
        c->bound_port = port;
        c->port_ready = true;
    }
    pthread_cond_broadcast(&c->boot_cv);
    pthread_mutex_unlock(&c->boot_mu);
}

static inline void ctr_fail_boot(Counters *c, uint64_t shard) {
    atomic_fetch_add_explicit(&c->failed, 1ULL, memory_order_relaxed);
    pthread_mutex_lock(&c->boot_mu);
    if (shard == 0) {
        c->bound_port = 0;
        c->port_ready = true;
    }
    atomic_store_explicit(&c->stop, 1ULL, memory_order_release);
    pthread_cond_broadcast(&c->boot_cv);
    pthread_mutex_unlock(&c->boot_mu);
}

/* ---------- Latency collection ---------- */

typedef struct {
    pthread_mutex_t mu;
    uint64_t *data;
    size_t len;
    size_t cap;
} LatBag;

static void latbag_init(LatBag *b) {
    memset(b, 0, sizeof(*b));
    pthread_mutex_init(&b->mu, NULL);
}

static void latbag_destroy(LatBag *b) {
    pthread_mutex_destroy(&b->mu);
    free(b->data);
}

static void latbag_merge(LatBag *b, const uint64_t *src, size_t n) {
    if (n == 0) return;
    pthread_mutex_lock(&b->mu);
    if (b->len + n > b->cap) {
        size_t nc = grow_cap(b->cap, b->len + n);
        uint64_t *p = realloc(b->data, nc * sizeof(uint64_t));
        if (p) {
            b->data = p;
            b->cap = nc;
        }
    }
    if (b->len + n <= b->cap) {
        memcpy(b->data + b->len, src, n * sizeof(uint64_t));
        b->len += n;
    }
    pthread_mutex_unlock(&b->mu);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint64_t pct_sorted(const uint64_t *sorted, size_t n, uint64_t num, uint64_t den) {
    if (n == 0) return 0;
    size_t rank = (size_t)(((uint64_t)n * num + den - 1ULL) / den);
    size_t idx = (rank == 0) ? 0 : (rank >= n ? n - 1 : rank - 1);
    return sorted[idx];
}

/* ---------- Linux /proc telemetry ---------- */

static uint64_t parse_u64_prefix(const char *s, const char **end_out) {
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        uint64_t d = (uint64_t)(*s - '0');
        if (v > (UINT64_MAX - d) / 10ULL) {
            v = UINT64_MAX;
            while (*s >= '0' && *s <= '9') s++;
            break;
        }
        v = v * 10ULL + d;
        s++;
    }
    if (end_out) *end_out = s;
    return v;
}

static bool parse_u64_exact(const uint8_t *s, size_t len, uint64_t *out) {
    if (len == 0) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10ULL) return false;
        v = v * 10ULL + d;
    }
    *out = v;
    return true;
}

static uint64_t read_vm_hwm_kib(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    uint64_t val = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmHWM:", 6) == 0) {
            const char *p = line + 6;
            while (*p == ' ' || *p == '\t') p++;
            val = parse_u64_prefix(p, NULL);
            break;
        }
    }
    fclose(f);
    return val;
}

static uint64_t read_cpu_ms(void) {
    int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';

    ssize_t rp = -1;
    for (ssize_t i = n - 2; i >= 0; i--) {
        if (buf[i] == ')' && buf[i + 1] == ' ') {
            rp = i;
            break;
        }
    }
    if (rp < 0) return 0;
    const char *p = buf + rp + 2;
    uint64_t utime = 0, stime = 0;
    for (int field = 0; field <= 12; field++) {
        const char *next = p;
        if (field == 11) utime = parse_u64_prefix(p, &next);
        else if (field == 12) stime = parse_u64_prefix(p, &next);
        else {
            while (*next && *next != ' ') next++;
        }
        if (field < 12) {
            if (*next != ' ') return 0;
            p = next + 1;
        }
    }
    return (utime + stime) * 10ULL;
}

/* ---------- CLI & output helpers ---------- */

static const char *arg_str(int argc, char **argv, const char *name, const char *def) {
    size_t nlen = strlen(name);
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || a[1] != '-') continue;
        a += 2;
        if (strncmp(a, name, nlen) != 0) continue;
        if (a[nlen] == '=') return a + nlen + 1;
        if (a[nlen] == '\0' && i + 1 < argc) return argv[i + 1];
    }
    return def;
}

static uint64_t arg_u64(int argc, char **argv, const char *name, uint64_t def) {
    const char *raw = arg_str(argc, argv, name, NULL);
    if (!raw || raw[0] == '\0') return def;
    uint64_t v = 0;
    if (!parse_u64_exact((const uint8_t *)raw, strlen(raw), &v)) return def;
    return v;
}

static bool parse_http_mode(const char *s, HttpMode *out) {
    if (strcmp(s, "barrier") == 0) { *out = MODE_BARRIER; return true; }
    if (strcmp(s, "active") == 0) { *out = MODE_ACTIVE; return true; }
    if (strcmp(s, "reconnect") == 0) { *out = MODE_RECONNECT; return true; }
    if (strcmp(s, "delay") == 0) { *out = MODE_DELAY; return true; }
    return false;
}

static const char *http_mode_name(HttpMode m) {
    switch (m) {
        case MODE_BARRIER: return "barrier";
        case MODE_ACTIVE: return "active";
        case MODE_RECONNECT: return "reconnect";
        case MODE_DELAY: return "delay";
    }
    return "barrier";
}

static void write_ready_atomic(const char *path, uint16_t port, uint64_t shards) {
    if (!path || !path[0]) return;
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 32);
    if (!tmp) return;
    snprintf(tmp, plen + 32, "%s.tmp.%ld", path, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        char buf[64];
        int n = snprintf(buf, sizeof(buf), "READY port=%u shards=%" PRIu64 "\n",
                         (unsigned)port, shards);
        bool ok = (n > 0);
        size_t off = 0;
        while (ok && off < (size_t)n) {
            ssize_t w = write(fd, buf + off, (size_t)n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += (size_t)w;
        }
        if (close(fd) != 0) ok = false;
        if (!ok || rename(tmp, path) != 0) unlink(tmp);
    }
    free(tmp);
}

static void print_json_escaped(FILE *f, const char *s) {
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  fputs("\\\"", f); break;
            case '\\': fputs("\\\\", f); break;
            case '\b': fputs("\\b", f); break;
            case '\f': fputs("\\f", f); break;
            case '\n': fputs("\\n", f); break;
            case '\r': fputs("\\r", f); break;
            case '\t': fputs("\\t", f); break;
            default:
                if (*p < 0x20) fprintf(f, "\\u%04x", (unsigned)*p);
                else fputc((int)*p, f);
                break;
        }
    }
    fputc('"', f);
}

/* ---------- Socket & epoll helpers ---------- */

static inline bool is_transient_accept(int err) {
    return err == ECONNABORTED || err == EPROTO || err == ECONNRESET || err == EINVAL;
}

static int make_listener(uint64_t shard, uint16_t port, uint16_t *bound_out) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(loopback_ip_host(shard));
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, LISTEN_BACKLOG) != 0) {
        close(fd);
        return -1;
    }

    if (bound_out) {
        struct sockaddr_in sa;
        socklen_t sl = sizeof(sa);
        if (getsockname(fd, (struct sockaddr *)&sa, &sl) == 0) {
            *bound_out = ntohs(sa.sin_port);
        } else {
            *bound_out = port;
        }
    }
    return fd;
}

static inline uint32_t mask_to_epoll(uint8_t m) {
    uint32_t e = 0;
    if (m & EV_IN) e |= EPOLLIN;
    if (m & EV_OUT) e |= EPOLLOUT;
    return e;
}

static inline bool ep_add(int epfd, int fd, uint64_t tok, uint8_t *cur, uint8_t want) {
    struct epoll_event ev;
    ev.events = mask_to_epoll(want);
    ev.data.u64 = tok;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) != 0) return false;
    *cur = want;
    return true;
}

static inline void ep_set(int epfd, int fd, uint64_t tok, uint8_t *cur, uint8_t want) {
    if (*cur == want) return;
    struct epoll_event ev;
    ev.events = mask_to_epoll(want);
    ev.data.u64 = tok;
    if (epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev) == 0) {
        *cur = want;
    }
}

/* Returns >0 bytes sent, -1 on would-block, -2 on fatal error. */
static inline ssize_t send_nb(int fd, const uint8_t *data, size_t len) {
    if (len == 0) return 0;
    for (;;) {
        ssize_t n = send(fd, data, len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
        return -2;
    }
}

/* Returns >0 bytes read, 0 on EOF, -1 on would-block, -2 on fatal error. */
static inline ssize_t recv_nb(int fd, uint8_t *buf, size_t len) {
    for (;;) {
        ssize_t n = recv(fd, buf, len, MSG_DONTWAIT);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return -1;
        return -2;
    }
}

static int start_connect(uint64_t shard, uint16_t port, bool *connected_out) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(loopback_ip_host(shard));
    addr.sin_port = htons(port);

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc == 0) {
        *connected_out = true;
        return fd;
    }
    if (errno == EINPROGRESS || errno == EINTR) {
        *connected_out = false;
        return fd;
    }
    close(fd);
    return -1;
}

static inline bool finish_connect(int fd) {
    int err = 0;
    socklen_t len = sizeof(err);
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
}

/* ---------- HTTP parsing helpers ---------- */

static inline bool find_head_end(const uint8_t *data, size_t len, size_t *end_out) {
    if (len < 4) return false;
    size_t i = 0;
    size_t lim = len - 3;
    while (i < lim) {
        const uint8_t *p = memchr(data + i, '\r', lim - i);
        if (!p) return false;
        size_t off = (size_t)(p - data);
        if (data[off + 1] == '\n' && data[off + 2] == '\r' && data[off + 3] == '\n') {
            *end_out = off + 4;
            return true;
        }
        i = off + 1;
    }
    return false;
}

static bool parse_get_target(const uint8_t *head, size_t hend,
                             const uint8_t **path_out, size_t *plen_out) {
    if (hend < 6 || memcmp(head, "GET ", 4) != 0) return false;
    const uint8_t *p = head + 4;
    size_t rem = hend - 4;
    const uint8_t *sp = memchr(p, ' ', rem);
    const uint8_t *cr = memchr(p, '\r', rem);
    if (!sp || (cr && sp > cr)) return false;
    *path_out = p;
    *plen_out = (size_t)(sp - p);
    return true;
}

static bool parse_header_ci(const uint8_t *head, size_t hend, const char *name,
                            const uint8_t **val_out, size_t *vlen_out) {
    size_t nlen = strlen(name);
    size_t i = 0;
    while (i + 1 < hend && !(head[i] == '\r' && head[i + 1] == '\n')) i++;
    if (i + 1 >= hend) return false;
    i += 2;
    while (i + 1 < hend) {
        size_t ls = i;
        while (i + 1 < hend && !(head[i] == '\r' && head[i + 1] == '\n')) i++;
        size_t le = i;
        if (i + 1 < hend) i += 2; else break;
        if (le == ls) break;
        const uint8_t *col = memchr(head + ls, ':', le - ls);
        if (!col) continue;
        size_t ks = ls;
        size_t ke = (size_t)(col - head);
        while (ks < ke && (head[ks] == ' ' || head[ks] == '\t')) ks++;
        while (ke > ks && (head[ke - 1] == ' ' || head[ke - 1] == '\t')) ke--;
        if (ke - ks != nlen) continue;
        if (strncasecmp((const char *)(head + ks), name, nlen) != 0) continue;
        size_t vs = (size_t)(col - head) + 1;
        size_t ve = le;
        while (vs < ve && (head[vs] == ' ' || head[vs] == '\t')) vs++;
        while (ve > vs && (head[ve - 1] == ' ' || head[ve - 1] == '\t')) ve--;
        *val_out = head + vs;
        *vlen_out = ve - vs;
        return true;
    }
    return false;
}

static inline bool status_is(const uint8_t *head, size_t hend, const char code[3]) {
    return hend >= 12 &&
           memcmp(head, "HTTP/1.", 7) == 0 &&
           (head[7] == '1' || head[7] == '0') &&
           head[8] == ' ' &&
           head[9] == (uint8_t)code[0] &&
           head[10] == (uint8_t)code[1] &&
           head[11] == (uint8_t)code[2];
}

/* ========================================================================
 * HTTP SERVER
 * ======================================================================== */

enum {
    SRV_FREE = 0,
    SRV_READING = 1,
    SRV_HELD = 2,
    SRV_DELAYED = 3,
    SRV_WRITING = 4,
};

typedef struct {
    Buf rx;
    int fd;
    uint16_t tx_off;
    uint8_t phase;
    uint8_t resp_kind;
    uint8_t counted;
    uint8_t ev_mask;
} SrvConn;

typedef struct {
    uint64_t shard;
    uint16_t port;
    HttpMode mode;
    uint64_t target;
    uint64_t delay_ms;
    bool retry_503;
    uint64_t timeout_ms;
    Counters *ctrs;
    U64Set *seen_503;
} HttpSrvArgs;

static inline const uint8_t *resp_bytes(uint8_t kind, size_t *len_out) {
    if (kind == RK_200_KA) {
        *len_out = sizeof(RESP_200_KA) - 1;
        return RESP_200_KA;
    }
    if (kind == RK_503_CLOSE) {
        *len_out = sizeof(RESP_503_CLOSE) - 1;
        return RESP_503_CLOSE;
    }
    *len_out = sizeof(RESP_200_CLOSE) - 1;
    return RESP_200_CLOSE;
}

typedef struct {
    int epfd;
    SrvConn *conns;
    size_t len;
    size_t cap;
    SizeVec free_list;
    SizeVec held;
    TimerHeap timers;
    Counters *ctrs;
    uint64_t local_done;
} HttpSrvState;

static void http_srv_close(HttpSrvState *st, size_t slot) {
    SrvConn *c = &st->conns[slot];
    if (c->phase == SRV_DELAYED) theap_remove(&st->timers, slot);
    if (c->counted) {
        ctr_leave(st->ctrs);
        c->counted = 0;
    }
    if (c->fd >= 0) {
        epoll_ctl(st->epfd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
        c->fd = -1;
    }
    buf_free(&c->rx);
    c->phase = SRV_FREE;
    c->tx_off = 0;
    c->ev_mask = 0;
    svec_push(&st->free_list, slot);
}

static void http_srv_start_write(HttpSrvState *st, size_t slot, uint8_t kind) {
    SrvConn *c = &st->conns[slot];
    c->resp_kind = kind;
    c->tx_off = 0;
    c->phase = SRV_WRITING;

    size_t wlen = 0;
    const uint8_t *wire = resp_bytes(kind, &wlen);
    ssize_t sent = send_nb(c->fd, wire, wlen);
    if (sent == -2) {
        if (kind != RK_200_STOP) {
            atomic_fetch_add_explicit(&st->ctrs->failed, 1ULL, memory_order_relaxed);
        }
        http_srv_close(st, slot);
        return;
    }
    size_t n = (sent > 0) ? (size_t)sent : 0;
    if (n >= wlen) {
        if (kind != RK_200_STOP) {
            st->local_done++;
            if (st->local_done >= 256u) {
                atomic_fetch_add_explicit(&st->ctrs->completed, st->local_done, memory_order_relaxed);
                st->local_done = 0;
            }
        }
        if (kind == RK_200_KA) {
            c->phase = SRV_READING;
            c->tx_off = 0;
            if (c->counted) {
                ctr_leave(st->ctrs);
                c->counted = 0;
            }
            ep_set(st->epfd, c->fd, slot, &c->ev_mask, EV_IN);
        } else {
            http_srv_close(st, slot);
        }
    } else {
        c->tx_off = (uint16_t)n;
        ep_set(st->epfd, c->fd, slot, &c->ev_mask, EV_IN | EV_OUT);
    }
}

static void http_srv_flush_held(HttpSrvState *st, HttpMode mode, bool *flushed) {
    if (*flushed) return;
    if (mode != MODE_BARRIER && mode != MODE_ACTIVE) return;
    if (!ctr_is_released(st->ctrs)) return;
    *flushed = true;
    uint8_t kind = (mode == MODE_ACTIVE) ? RK_200_KA : RK_200_CLOSE;
    for (size_t i = 0; i < st->held.len; i++) {
        size_t hs = st->held.data[i];
        if (hs < st->len && st->conns[hs].phase == SRV_HELD) {
            http_srv_start_write(st, hs, kind);
        }
    }
    svec_free(&st->held);
}

static bool http_srv_alloc(HttpSrvState *st, int cfd, size_t *slot_out) {
    if (st->free_list.len > 0) {
        size_t idx = st->free_list.data[--st->free_list.len];
        SrvConn *c = &st->conns[idx];
        c->fd = cfd;
        c->tx_off = 0;
        c->phase = SRV_READING;
        c->resp_kind = 0;
        c->counted = 0;
        c->ev_mask = 0;
        *slot_out = idx;
        return true;
    }
    if (st->len == st->cap) {
        size_t nc = grow_cap(st->cap, st->len + 1);
        SrvConn *p = realloc(st->conns, nc * sizeof(SrvConn));
        if (!p) return false;
        st->conns = p;
        st->cap = nc;
    }
    size_t idx = st->len++;
    SrvConn *c = &st->conns[idx];
    memset(c, 0, sizeof(*c));
    c->fd = cfd;
    c->phase = SRV_READING;
    *slot_out = idx;
    return true;
}

static void *http_server_shard(void *arg) {
    const HttpSrvArgs *a = (const HttpSrvArgs *)arg;
    uint16_t bound = 0;
    int lfd = make_listener(a->shard, a->port, &bound);
    if (lfd < 0) {
        ctr_fail_boot(a->ctrs, a->shard);
        return NULL;
    }
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        close(lfd);
        ctr_fail_boot(a->ctrs, a->shard);
        return NULL;
    }
    uint8_t lmask = 0;
    if (!ep_add(epfd, lfd, LISTENER_TOK, &lmask, EV_IN)) {
        close(epfd);
        close(lfd);
        ctr_fail_boot(a->ctrs, a->shard);
        return NULL;
    }
    ctr_mark_ready(a->ctrs, a->shard, bound);

    HttpSrvState st;
    memset(&st, 0, sizeof(st));
    st.epfd = epfd;
    st.ctrs = a->ctrs;

    struct epoll_event *events = malloc(EP_EVENTS_MAX * sizeof(*events));
    if (!events) {
        atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
        ctr_stop(a->ctrs);
        close(epfd);
        close(lfd);
        return NULL;
    }

    bool flushed_barrier = false;
    uint64_t deadline_ns = make_deadline(now_ns(), a->timeout_ms);
    uint8_t tmp[2048];

    while (!ctr_is_stopped(a->ctrs)) {
        uint64_t now = now_ns();
        if (deadline_ns > 0 && now >= deadline_ns) {
            ctr_stop(a->ctrs);
            break;
        }

        /* Accept up to ACCEPT_BATCH pending sockets per tick. */
        size_t acc_n = 0;
        size_t acc_retries = 0;
        while (acc_n < ACCEPT_BATCH) {
            int cfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cfd < 0) {
                int err = errno;
                if (err == EINTR) continue;
                if (err == EAGAIN || err == EWOULDBLOCK) break;
                if (is_transient_accept(err)) {
                    if (++acc_retries >= ACCEPT_TRANSIENT_LIMIT) break;
                    continue;
                }
                atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                ctr_stop(a->ctrs);
                break;
            }
            size_t slot = 0;
            if (!http_srv_alloc(&st, cfd, &slot)) {
                close(cfd);
                atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                ctr_stop(a->ctrs);
                break;
            }
            if (!ep_add(epfd, cfd, slot, &st.conns[slot].ev_mask, EV_IN)) {
                atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                http_srv_close(&st, slot);
                break;
            }
            acc_n++;
        }

        http_srv_flush_held(&st, a->mode, &flushed_barrier);

        /* Fire due delay timers. */
        if (a->mode == MODE_DELAY) {
            size_t ds = 0;
            while (theap_pop_due(&st.timers, now, &ds)) {
                if (ds < st.len && st.conns[ds].phase == SRV_DELAYED) {
                    http_srv_start_write(&st, ds, st.conns[ds].resp_kind);
                }
            }
        }

        int wait_ms = 1;
        if (acc_n >= ACCEPT_BATCH) wait_ms = 0;
        else if (a->mode == MODE_DELAY && st.timers.len > 0 && st.timers.heap[0].due_ns <= now) wait_ms = 0;

        int nev = epoll_wait(epfd, events, EP_EVENTS_MAX, wait_ms);
        if (nev <= 0) continue;
        uint64_t ev_now = (a->mode == MODE_DELAY && a->delay_ms > 0) ? now_ns() : 0;

        for (int k = 0; k < nev; k++) {
            uint64_t tok = events[k].data.u64;
            if (tok == LISTENER_TOK) continue;
            size_t slot = (size_t)tok;
            if (slot >= st.len || st.conns[slot].phase == SRV_FREE) continue;

            SrvConn *c = &st.conns[slot];
            if (c->phase == SRV_WRITING) {
                size_t wlen = 0;
                const uint8_t *wire = resp_bytes(c->resp_kind, &wlen);
                ssize_t sent = send_nb(c->fd, wire + c->tx_off, wlen - c->tx_off);
                if (sent == -2) {
                    if (c->resp_kind != RK_200_STOP) {
                        atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                    }
                    http_srv_close(&st, slot);
                    continue;
                }
                if (sent > 0) {
                    c->tx_off += (uint16_t)sent;
                    if (c->tx_off >= wlen) {
                        if (c->resp_kind != RK_200_STOP) {
                            st.local_done++;
                            if (st.local_done >= 256u) {
                                atomic_fetch_add_explicit(&a->ctrs->completed, st.local_done, memory_order_relaxed);
                                st.local_done = 0;
                            }
                        }
                        if (c->resp_kind == RK_200_KA) {
                            c->phase = SRV_READING;
                            c->tx_off = 0;
                            if (c->counted) {
                                ctr_leave(a->ctrs);
                                c->counted = 0;
                            }
                            ep_set(epfd, c->fd, slot, &c->ev_mask, EV_IN);
                        } else {
                            http_srv_close(&st, slot);
                        }
                    }
                }
                continue;
            }

            ssize_t got = recv_nb(c->fd, tmp, sizeof(tmp));
            if (got == 0 || got == -2) {
                http_srv_close(&st, slot);
                continue;
            }
            if (got < 0) continue;
            if (c->phase != SRV_READING) continue;

            const uint8_t *buf;
            size_t blen;
            bool from_rx = false;
            if (c->rx.len == 0) {
                buf = tmp;
                blen = (size_t)got;
            } else {
                if (!buf_append(&c->rx, tmp, (size_t)got)) {
                    atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                    http_srv_close(&st, slot);
                    continue;
                }
                buf = c->rx.data;
                blen = c->rx.len;
                from_rx = true;
            }

            size_t consumed = 0;
            bool stop_hit = false;
            while (c->phase == SRV_READING) {
                size_t hend = 0;
                if (!find_head_end(buf + consumed, blen - consumed, &hend)) {
                    if (blen - consumed > MAX_HTTP_HEAD) {
                        atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                        http_srv_close(&st, slot);
                    }
                    break;
                }
                const uint8_t *path = (const uint8_t *)"/";
                size_t plen = 1;
                parse_get_target(buf + consumed, hend, &path, &plen);
                consumed += hend;

                if (plen == 7 && memcmp(path, "/__stop", 7) == 0) {
                    ctr_stop(a->ctrs);
                    http_srv_start_write(&st, slot, RK_200_STOP);
                    stop_hit = true;
                    break;
                }

                uint64_t cur = ctr_enter(a->ctrs);
                c->counted = 1;

                switch (a->mode) {
                    case MODE_BARRIER:
                        if (a->target == 0 || cur >= a->target) ctr_release(a->ctrs);
                        if (ctr_is_released(a->ctrs)) {
                            http_srv_start_write(&st, slot, RK_200_CLOSE);
                        } else {
                            c->phase = SRV_HELD;
                            svec_push(&st.held, slot);
                        }
                        break;
                    case MODE_ACTIVE:
                        if (a->target == 0 || cur >= a->target) ctr_release(a->ctrs);
                        if (ctr_is_released(a->ctrs)) {
                            http_srv_start_write(&st, slot, RK_200_KA);
                        } else {
                            c->phase = SRV_HELD;
                            svec_push(&st.held, slot);
                        }
                        break;
                    case MODE_RECONNECT:
                        http_srv_start_write(&st, slot, RK_200_CLOSE);
                        break;
                    case MODE_DELAY: {
                        uint8_t kind = RK_200_CLOSE;
                        if (a->retry_503 && plen > 4 && memcmp(path, "/wf/", 4) == 0) {
                            uint64_t wf_id = 1ULL;
                            parse_u64_exact(path + 4, plen - 4, &wf_id);
                            if (wf_id % 10ULL == 0ULL) {
                                if (u64set_insert_first(a->seen_503, wf_id)) {
                                    kind = RK_503_CLOSE;
                                }
                            }
                        }
                        if (a->delay_ms == 0) {
                            http_srv_start_write(&st, slot, kind);
                        } else {
                            c->phase = SRV_DELAYED;
                            c->resp_kind = kind;
                            if (!theap_set(&st.timers, slot, make_deadline(ev_now, a->delay_ms))) {
                                atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                                http_srv_close(&st, slot);
                            }
                        }
                        break;
                    }
                }
            }

            if (c->phase != SRV_FREE) {
                if (from_rx) {
                    buf_consume(&c->rx, consumed);
                } else if (consumed < blen) {
                    if (!buf_append(&c->rx, buf + consumed, blen - consumed)) {
                        atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                        http_srv_close(&st, slot);
                    }
                }
            }

            if (stop_hit) break;
        }

        http_srv_flush_held(&st, a->mode, &flushed_barrier);
    }

    if (st.local_done > 0) {
        atomic_fetch_add_explicit(&a->ctrs->completed, st.local_done, memory_order_relaxed);
    }
    for (size_t i = 0; i < st.len; i++) {
        if (st.conns[i].phase != SRV_FREE && st.conns[i].fd >= 0) close(st.conns[i].fd);
        buf_free(&st.conns[i].rx);
    }
    free(st.conns);
    svec_free(&st.free_list);
    svec_free(&st.held);
    theap_free(&st.timers);
    free(events);
    close(epfd);
    close(lfd);
    return NULL;
}

static bool wait_shard0_port(Counters *ctrs, uint16_t *port_out) {
    pthread_mutex_lock(&ctrs->boot_mu);
    while (!ctrs->port_ready && !ctr_is_stopped(ctrs)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 5000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&ctrs->boot_cv, &ctrs->boot_mu, &ts);
    }
    uint16_t p = ctrs->bound_port;
    bool ok = ctrs->port_ready && p != 0 && !ctr_is_stopped(ctrs);
    pthread_mutex_unlock(&ctrs->boot_mu);
    *port_out = p;
    return ok;
}

static bool wait_all_shards_ready(Counters *ctrs, uint64_t shards) {
    pthread_mutex_lock(&ctrs->boot_mu);
    while (atomic_load_explicit(&ctrs->ready_shards, memory_order_acquire) < shards &&
           !ctr_is_stopped(ctrs)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 5000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&ctrs->boot_cv, &ctrs->boot_mu, &ts);
    }
    bool ok = atomic_load_explicit(&ctrs->ready_shards, memory_order_acquire) >= shards &&
              !ctr_is_stopped(ctrs);
    pthread_mutex_unlock(&ctrs->boot_mu);
    return ok;
}

static int run_http_server(int argc, char **argv) {
    uint16_t port = (uint16_t)arg_u64(argc, argv, "port", 0);
    uint64_t shards = arg_u64(argc, argv, "shards", 1);
    if (shards < 1) shards = 1;
    if (shards > MAX_SHARDS) shards = MAX_SHARDS;
    const char *mode_s = arg_str(argc, argv, "mode", "barrier");
    HttpMode mode;
    if (!parse_http_mode(mode_s, &mode)) {
        fprintf(stderr, "error: unknown --mode '%s' (expected barrier, active, reconnect, delay)\n", mode_s);
        return 2;
    }
    uint64_t target = arg_u64(argc, argv, "target", 1000);
    uint64_t delay_ms = arg_u64(argc, argv, "delay-ms", 0);
    bool retry_503 = arg_u64(argc, argv, "retry-503", 0) != 0;
    uint64_t timeout_ms = arg_u64(argc, argv, "timeout-ms", 60000);
    const char *ready_file = arg_str(argc, argv, "ready-file", "");

    Counters ctrs;
    ctrs_init(&ctrs);
    if ((mode == MODE_BARRIER || mode == MODE_ACTIVE) && target == 0) {
        ctr_release(&ctrs);
    }
    U64Set seen;
    u64set_init(&seen);

    pthread_t threads[MAX_SHARDS];
    HttpSrvArgs args[MAX_SHARDS];
    bool spawned[MAX_SHARDS];
    memset(spawned, 0, sizeof(spawned));

    args[0] = (HttpSrvArgs){
        .shard = 0, .port = port, .mode = mode, .target = target,
        .delay_ms = delay_ms, .retry_503 = retry_503, .timeout_ms = timeout_ms,
        .ctrs = &ctrs, .seen_503 = &seen,
    };
    if (pthread_create(&threads[0], NULL, http_server_shard, &args[0]) != 0) {
        atomic_fetch_add_explicit(&ctrs.failed, 1ULL, memory_order_relaxed);
    } else {
        spawned[0] = true;
        uint16_t actual_port = 0;
        if (wait_shard0_port(&ctrs, &actual_port)) {
            for (uint64_t s = 1; s < shards; s++) {
                args[s] = args[0];
                args[s].shard = s;
                args[s].port = actual_port;
                if (pthread_create(&threads[s], NULL, http_server_shard, &args[s]) == 0) {
                    spawned[s] = true;
                } else {
                    atomic_fetch_add_explicit(&ctrs.failed, 1ULL, memory_order_relaxed);
                    ctr_stop(&ctrs);
                    break;
                }
            }
            if (wait_all_shards_ready(&ctrs, shards)) {
                write_ready_atomic(ready_file, actual_port, shards);
                printf("READY port=%u shards=%" PRIu64 "\n", (unsigned)actual_port, shards);
                fflush(stdout);
            }
        }
    }

    for (uint64_t s = 0; s < shards; s++) {
        if (spawned[s]) pthread_join(threads[s], NULL);
    }

    uint64_t peak = atomic_load_explicit(&ctrs.peak, memory_order_acquire);
    bool released = atomic_load_explicit(&ctrs.released, memory_order_acquire) != 0;
    uint64_t completed = atomic_load_explicit(&ctrs.completed, memory_order_acquire);
    uint64_t failed = atomic_load_explicit(&ctrs.failed, memory_order_acquire);

    printf("{\"suite\":\"http\",\"role\":\"server\",\"impl\":\"%s\",\"mode\":\"%s\","
           "\"target\":%" PRIu64 ",\"shards\":%" PRIu64 ",\"peak_open\":%" PRIu64 ","
           "\"barrier_met\":%s,\"completed\":%" PRIu64 ",\"failed\":%" PRIu64 ","
           "\"rss_kib\":%" PRIu64 ",\"cpu_ms\":%" PRIu64 "}\n",
           IMPL_NAME, http_mode_name(mode), target, shards, peak,
           released ? "true" : "false", completed, failed,
           read_vm_hwm_kib(), read_cpu_ms());
    fflush(stdout);

    u64set_destroy(&seen);
    ctrs_destroy(&ctrs);

    bool need_barrier = (mode == MODE_BARRIER || mode == MODE_ACTIVE) && target > 0;
    return (failed > 0 || (need_barrier && !released)) ? 1 : 0;
}

/* ========================================================================
 * HTTP CLIENT
 * ======================================================================== */

enum {
    CLI_DONE = 0,
    CLI_CONNECTING = 1,
    CLI_WRITING = 2,
    CLI_READING = 3,
};

typedef struct {
    Buf rx;
    uint64_t id;
    uint64_t rounds_left;
    uint64_t req_start_ns;
    int fd;
    uint16_t tx_off;
    uint8_t phase;
    uint8_t ev_mask;
} CliConn;

typedef struct {
    uint64_t shard;
    uint64_t shards;
    uint16_t port;
    HttpMode mode;
    uint64_t conc;
    uint64_t total_reqs;
    uint64_t rounds;
    uint64_t timeout_ms;
    Counters *ctrs;
    LatBag *lats;
} HttpCliArgs;

static void http_cli_close(int epfd, CliConn *c, size_t slot, SizeVec *free_list,
                           Counters *ctrs, uint64_t *active) {
    ctr_leave(ctrs);
    if (*active > 0) (*active)--;
    if (c->fd >= 0) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
        c->fd = -1;
    }
    buf_free(&c->rx);
    c->phase = CLI_DONE;
    c->tx_off = 0;
    c->ev_mask = 0;
    svec_push(free_list, slot);
}

static void *http_client_shard(void *arg) {
    const HttpCliArgs *a = (const HttpCliArgs *)arg;
    if (a->conc == 0 || a->total_reqs == 0) return NULL;

    bool ka = (a->mode == MODE_ACTIVE);
    char req_wire[128];
    int req_len_i = snprintf(req_wire, sizeof(req_wire),
                             "GET /b HTTP/1.1\r\nHost: 127.0.0.%u\r\nConnection: %s\r\n\r\n",
                             (unsigned)(1u + (a->shard % 250u)),
                             ka ? "keep-alive" : "close");
    if (req_len_i <= 0 || (size_t)req_len_i >= sizeof(req_wire)) {
        atomic_fetch_add_explicit(&a->ctrs->failed, a->total_reqs, memory_order_relaxed);
        return NULL;
    }
    size_t req_len = (size_t)req_len_i;

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        atomic_fetch_add_explicit(&a->ctrs->failed, a->total_reqs, memory_order_relaxed);
        return NULL;
    }

    size_t slot_cap = (size_t)(a->conc < a->total_reqs ? a->conc : a->total_reqs);
    CliConn *conns = calloc(slot_cap, sizeof(CliConn));
    size_t conns_len = 0;
    SizeVec free_list = {0};
    struct epoll_event *events = malloc(EP_EVENTS_MAX * sizeof(*events));
    uint64_t *local_lats = malloc(LAT_CAP_PER_SHARD * sizeof(uint64_t));
    if (!conns || !events || !local_lats) {
        atomic_fetch_add_explicit(&a->ctrs->failed, a->total_reqs, memory_order_relaxed);
        free(conns);
        free(events);
        free(local_lats);
        close(epfd);
        return NULL;
    }

    size_t local_lats_len = 0;
    uint64_t lat_total = ka ? a->total_reqs * a->rounds : a->total_reqs;
    uint64_t lat_stride = lat_total / LAT_CAP_PER_SHARD;
    if (lat_stride < 1) lat_stride = 1;

    uint64_t started = 0;
    uint64_t active = 0;
    uint64_t local_done = 0;
    uint64_t local_fail = 0;
    uint64_t local_ck = 0;
    uint64_t req_seq = 0;
    uint64_t deadline_ns = make_deadline(now_ns(), a->timeout_ms);
    uint8_t tmp[512];

    while ((started < a->total_reqs || active > 0) &&
           !g_sig_stop &&
           (deadline_ns == 0 || now_ns() < deadline_ns)) {
        size_t batch = 0;
        uint64_t now = now_ns();
        while (started < a->total_reqs && active < a->conc && batch < CONNECT_BATCH) {
            uint64_t gid = a->shard + started * a->shards;
            started++;
            batch++;

            bool connected = false;
            int fd = start_connect(a->shard, a->port, &connected);
            if (fd < 0) {
                local_fail++;
                continue;
            }
            size_t slot;
            if (free_list.len > 0) {
                slot = free_list.data[--free_list.len];
            } else {
                if (conns_len == slot_cap) {
                    size_t nc = grow_cap(slot_cap, conns_len + 1);
                    CliConn *p = realloc(conns, nc * sizeof(CliConn));
                    if (!p) {
                        close(fd);
                        local_fail++;
                        continue;
                    }
                    conns = p;
                    slot_cap = nc;
                }
                slot = conns_len++;
                memset(&conns[slot], 0, sizeof(CliConn));
            }
            CliConn *c = &conns[slot];
            c->fd = fd;
            c->id = gid;
            c->rounds_left = ka ? a->rounds : 1ULL;
            c->req_start_ns = now;
            c->tx_off = 0;
            c->ev_mask = 0;

            active++;
            ctr_enter(a->ctrs);

            if (connected) {
                c->phase = CLI_WRITING;
                ssize_t sent = send_nb(fd, (const uint8_t *)req_wire, req_len);
                if (sent == -2) {
                    local_fail++;
                    http_cli_close(epfd, c, slot, &free_list, a->ctrs, &active);
                    continue;
                }
                size_t n = (sent > 0) ? (size_t)sent : 0;
                uint8_t want;
                if (n >= req_len) {
                    c->phase = CLI_READING;
                    want = EV_IN;
                } else {
                    c->tx_off = (uint16_t)n;
                    want = EV_IN | EV_OUT;
                }
                if (!ep_add(epfd, fd, slot, &c->ev_mask, want)) {
                    local_fail++;
                    http_cli_close(epfd, c, slot, &free_list, a->ctrs, &active);
                }
            } else {
                c->phase = CLI_CONNECTING;
                if (!ep_add(epfd, fd, slot, &c->ev_mask, EV_OUT)) {
                    local_fail++;
                    http_cli_close(epfd, c, slot, &free_list, a->ctrs, &active);
                }
            }
        }

        if (active == 0 && started >= a->total_reqs) break;
        int wait_ms = (started < a->total_reqs && active < a->conc) ? 0 : 1;
        int nev = epoll_wait(epfd, events, EP_EVENTS_MAX, wait_ms);
        if (nev <= 0) continue;
        uint64_t ev_now = now_ns();

        for (int k = 0; k < nev; k++) {
            size_t slot = (size_t)events[k].data.u64;
            if (slot >= conns_len || conns[slot].phase == CLI_DONE) continue;
            CliConn *c = &conns[slot];
            bool close_err = false;

            if (c->phase == CLI_CONNECTING) {
                if (!finish_connect(c->fd)) {
                    close_err = true;
                } else {
                    c->phase = CLI_WRITING;
                    c->tx_off = 0;
                }
            }

            if (!close_err && c->phase == CLI_WRITING) {
                ssize_t sent = send_nb(c->fd, (const uint8_t *)req_wire + c->tx_off,
                                       req_len - c->tx_off);
                if (sent == -2) {
                    close_err = true;
                } else if (sent > 0) {
                    c->tx_off += (uint16_t)sent;
                    if (c->tx_off >= req_len) {
                        c->phase = CLI_READING;
                        ep_set(epfd, c->fd, slot, &c->ev_mask, EV_IN);
                    }
                }
                if (!close_err && c->phase == CLI_WRITING) {
                    ep_set(epfd, c->fd, slot, &c->ev_mask, EV_IN | EV_OUT);
                    continue;
                }
            }

            if (!close_err && c->phase == CLI_READING) {
                ssize_t got = recv_nb(c->fd, tmp, sizeof(tmp));
                if (got == 0 || got == -2) {
                    close_err = true;
                } else if (got > 0) {
                    const uint8_t *buf;
                    size_t blen;
                    bool from_rx = false;
                    if (c->rx.len == 0) {
                        buf = tmp;
                        blen = (size_t)got;
                    } else {
                        if (!buf_append(&c->rx, tmp, (size_t)got)) {
                            close_err = true;
                            buf = NULL;
                            blen = 0;
                        } else {
                            buf = c->rx.data;
                            blen = c->rx.len;
                            from_rx = true;
                        }
                    }

                    size_t consumed = 0;
                    if (!close_err) {
                        size_t hend = 0;
                        if (find_head_end(buf, blen, &hend)) {
                            if (!status_is(buf, hend, "200")) {
                                close_err = true;
                            } else if (blen >= hend + 2) {
                                if (buf[hend] == 'o' && buf[hend + 1] == 'k') {
                                    consumed = hend + 2;
                                    local_done++;
                                    local_ck += checksum_tag(c->id, c->rounds_left);
                                    if (req_seq % lat_stride == 0 && local_lats_len < LAT_CAP_PER_SHARD) {
                                        uint64_t dt = (ev_now > c->req_start_ns)
                                                          ? (ev_now - c->req_start_ns) / 1000ULL
                                                          : 0ULL;
                                        local_lats[local_lats_len++] = dt;
                                    }
                                    req_seq++;
                                    c->rounds_left--;
                                    if (c->rounds_left > 0) {
                                        c->req_start_ns = ev_now;
                                        c->tx_off = 0;
                                        c->phase = CLI_WRITING;
                                        ssize_t sent = send_nb(c->fd, (const uint8_t *)req_wire, req_len);
                                        if (sent == -2) {
                                            close_err = true;
                                        } else {
                                            size_t n = (sent > 0) ? (size_t)sent : 0;
                                            if (n >= req_len) {
                                                c->phase = CLI_READING;
                                            } else {
                                                c->tx_off = (uint16_t)n;
                                                ep_set(epfd, c->fd, slot, &c->ev_mask, EV_IN | EV_OUT);
                                            }
                                        }
                                    } else {
                                        http_cli_close(epfd, c, slot, &free_list, a->ctrs, &active);
                                    }
                                } else {
                                    close_err = true;
                                }
                            }
                        } else if (blen > MAX_HTTP_HEAD) {
                            close_err = true;
                        }
                    }

                    if (!close_err && c->phase != CLI_DONE) {
                        if (from_rx) {
                            buf_consume(&c->rx, consumed);
                        } else if (consumed < blen) {
                            if (!buf_append(&c->rx, buf + consumed, blen - consumed)) {
                                close_err = true;
                            }
                        }
                    }
                }
            }

            if (close_err) {
                local_fail++;
                http_cli_close(epfd, c, slot, &free_list, a->ctrs, &active);
            }
        }
    }

    if (active > 0) local_fail += active;
    if (started < a->total_reqs) local_fail += a->total_reqs - started;
    atomic_fetch_add_explicit(&a->ctrs->completed, local_done, memory_order_relaxed);
    atomic_fetch_add_explicit(&a->ctrs->failed, local_fail, memory_order_relaxed);
    atomic_fetch_add_explicit(&a->ctrs->checksum, local_ck, memory_order_relaxed);
    latbag_merge(a->lats, local_lats, local_lats_len);

    for (size_t i = 0; i < conns_len; i++) {
        if (conns[i].phase != CLI_DONE && conns[i].fd >= 0) close(conns[i].fd);
        buf_free(&conns[i].rx);
    }
    free(conns);
    svec_free(&free_list);
    free(events);
    free(local_lats);
    close(epfd);
    return NULL;
}

static int run_http_client(int argc, char **argv) {
    uint16_t port = (uint16_t)arg_u64(argc, argv, "port", 18080);
    uint64_t shards = arg_u64(argc, argv, "shards", 1);
    if (shards < 1) shards = 1;
    if (shards > MAX_SHARDS) shards = MAX_SHARDS;
    const char *mode_s = arg_str(argc, argv, "mode", "barrier");
    HttpMode mode;
    if (!parse_http_mode(mode_s, &mode)) {
        fprintf(stderr, "error: unknown --mode '%s' (expected barrier, active, reconnect, delay)\n", mode_s);
        return 2;
    }
    uint64_t target = arg_u64(argc, argv, "target", 1000);
    uint64_t total_in = arg_u64(argc, argv, "total", target);
    uint64_t rounds = arg_u64(argc, argv, "rounds", 1);
    if (rounds < 1) rounds = 1;
    const char *driver = arg_str(argc, argv, "driver", "epoll");
    uint64_t timeout_ms = arg_u64(argc, argv, "timeout-ms", 60000);

    uint64_t total = (mode == MODE_RECONNECT && total_in > target) ? total_in : target;

    Counters ctrs;
    ctrs_init(&ctrs);
    LatBag lats;
    latbag_init(&lats);

    pthread_t threads[MAX_SHARDS];
    HttpCliArgs args[MAX_SHARDS];
    bool spawned[MAX_SHARDS];
    memset(spawned, 0, sizeof(spawned));

    uint64_t t0 = now_ns();
    for (uint64_t s = 0; s < shards; s++) {
        args[s] = (HttpCliArgs){
            .shard = s, .shards = shards, .port = port, .mode = mode,
            .conc = shard_share(target, shards, s),
            .total_reqs = shard_share(total, shards, s),
            .rounds = rounds, .timeout_ms = timeout_ms,
            .ctrs = &ctrs, .lats = &lats,
        };
        if (pthread_create(&threads[s], NULL, http_client_shard, &args[s]) == 0) {
            spawned[s] = true;
        } else {
            atomic_fetch_add_explicit(&ctrs.failed, args[s].total_reqs, memory_order_relaxed);
        }
    }
    for (uint64_t s = 0; s < shards; s++) {
        if (spawned[s]) pthread_join(threads[s], NULL);
    }
    uint64_t t1 = now_ns();

    uint64_t wall_ns = (t1 > t0) ? (t1 - t0) : 1ULL;
    uint64_t wall_ms = wall_ns / 1000000ULL;
    if (lats.len > 1) qsort(lats.data, lats.len, sizeof(uint64_t), cmp_u64);
    uint64_t p50 = pct_sorted(lats.data, lats.len, 50, 100);
    uint64_t p99 = pct_sorted(lats.data, lats.len, 99, 100);

    uint64_t peak = atomic_load_explicit(&ctrs.peak, memory_order_acquire);
    uint64_t completed = atomic_load_explicit(&ctrs.completed, memory_order_acquire);
    uint64_t failed = atomic_load_explicit(&ctrs.failed, memory_order_acquire);
    uint64_t ck = atomic_load_explicit(&ctrs.checksum, memory_order_acquire);
    uint64_t rps = (uint64_t)((double)completed * 1e9 / (double)wall_ns);

    printf("{\"suite\":\"http\",\"role\":\"client\",\"impl\":\"%s\",\"mode\":\"%s\",\"driver\":",
           IMPL_NAME, http_mode_name(mode));
    print_json_escaped(stdout, driver);
    printf(",\"target\":%" PRIu64 ",\"total\":%" PRIu64 ",\"rounds\":%" PRIu64 ","
           "\"shards\":%" PRIu64 ",\"peak_open\":%" PRIu64 ",\"completed\":%" PRIu64 ","
           "\"failed\":%" PRIu64 ",\"wall_ms\":%" PRIu64 ",\"rps\":%" PRIu64 ","
           "\"p50_us\":%" PRIu64 ",\"p99_us\":%" PRIu64 ",\"checksum\":%" PRIu64 ","
           "\"rss_kib\":%" PRIu64 ",\"cpu_ms\":%" PRIu64 "}\n",
           target, total, rounds, shards, peak, completed, failed,
           wall_ms, rps, p50, p99, ck, read_vm_hwm_kib(), read_cpu_ms());
    fflush(stdout);

    latbag_destroy(&lats);
    ctrs_destroy(&ctrs);

    uint64_t expected = (mode == MODE_ACTIVE) ? (target * rounds) : total;
    return (failed > 0 || completed != expected) ? 1 : 0;
}

/* ========================================================================
 * STOP COMMAND
 * ======================================================================== */

static int run_stop(int argc, char **argv) {
    uint16_t port = (uint16_t)arg_u64(argc, argv, "port", 18080);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(loopback_ip_host(0));
    addr.sin_port = htons(port);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        static const char req[] =
            "GET /__stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        size_t off = 0;
        size_t len = sizeof(req) - 1;
        while (off < len) {
            ssize_t w = send(fd, req + off, len - off, MSG_NOSIGNAL);
            if (w < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (w == 0) break;
            off += (size_t)w;
        }
    }
    close(fd);
    return 0;
}

/* ========================================================================
 * WEBSOCKET HELPERS (RFC 6455)
 * ======================================================================== */

enum {
    WS_OP_TEXT = 1,
    WS_OP_BINARY = 2,
    WS_OP_CLOSE = 8,
    WS_OP_PING = 9,
    WS_OP_PONG = 10,
};

typedef enum {
    WS_DEC_INCOMPLETE = 0,
    WS_DEC_OK = 1,
    WS_DEC_ERR = 2,
} WsDecRes;

typedef struct {
    bool fin;
    bool masked;
    uint8_t opcode;
    uint8_t mask[4];
    const uint8_t *payload;
    size_t plen;
    size_t consumed;
} WsFrameView;

static WsDecRes ws_decode_frame(const uint8_t *data, size_t len, size_t max_payload,
                                bool require_masked, WsFrameView *out) {
    if (len < 2) return WS_DEC_INCOMPLETE;
    uint8_t b0 = data[0];
    uint8_t b1 = data[1];
    bool fin = (b0 & 0x80u) != 0;
    if ((b0 & 0x70u) != 0) return WS_DEC_ERR; /* RSV bits */
    uint8_t opcode = b0 & 0x0fu;
    bool masked = (b1 & 0x80u) != 0;
    if (require_masked && !masked) return WS_DEC_ERR;
    uint8_t len7 = b1 & 0x7fu;

    size_t hdr = 2;
    uint64_t plen = len7;
    if (len7 == 126u) {
        if (len < 4) return WS_DEC_INCOMPLETE;
        plen = ((uint64_t)data[2] << 8) | data[3];
        hdr = 4;
    } else if (len7 == 127u) {
        if (len < 10) return WS_DEC_INCOMPLETE;
        if (data[2] & 0x80u) return WS_DEC_ERR;
        plen = 0;
        for (int i = 0; i < 8; i++) plen = (plen << 8) | data[2 + i];
        hdr = 10;
    }
    if (plen > max_payload) return WS_DEC_ERR;
    if ((opcode & 0x08u) != 0 && (!fin || plen > 125u)) return WS_DEC_ERR;

    size_t moff = hdr;
    if (masked) hdr += 4;
    if (len < hdr + (size_t)plen) return WS_DEC_INCOMPLETE;

    out->fin = fin;
    out->masked = masked;
    out->opcode = opcode;
    if (masked) memcpy(out->mask, data + moff, 4);
    else memset(out->mask, 0, 4);
    out->payload = data + hdr;
    out->plen = (size_t)plen;
    out->consumed = hdr + (size_t)plen;
    return WS_DEC_OK;
}

static bool ws_flush_tx(int epfd, int fd, size_t slot, Buf *tx, uint32_t *tx_off, uint8_t *ev_mask) {
    while (*tx_off < tx->len) {
        ssize_t sent = send_nb(fd, tx->data + *tx_off, tx->len - *tx_off);
        if (sent == -2) return false;
        if (sent <= 0) break;
        *tx_off += (uint32_t)sent;
    }
    if (*tx_off >= tx->len) {
        buf_free(tx);
        *tx_off = 0;
        ep_set(epfd, fd, slot, ev_mask, EV_IN);
    } else {
        ep_set(epfd, fd, slot, ev_mask, EV_IN | EV_OUT);
    }
    return true;
}

static bool ws_queue_raw(int epfd, int fd, size_t slot, Buf *tx, uint32_t *tx_off,
                         uint8_t *ev_mask, const uint8_t *data, size_t len) {
    if (len == 0) return true;
    if (tx->len == 0) {
        ssize_t sent = send_nb(fd, data, len);
        if (sent == -2) return false;
        size_t n = (sent > 0) ? (size_t)sent : 0;
        if (n >= len) return true;
        if (!buf_append(tx, data + n, len - n)) return false;
        *tx_off = 0;
        ep_set(epfd, fd, slot, ev_mask, EV_IN | EV_OUT);
        return true;
    }
    if (*tx_off > 0) {
        buf_consume(tx, *tx_off);
        *tx_off = 0;
    }
    if (!buf_append(tx, data, len)) return false;
    ep_set(epfd, fd, slot, ev_mask, EV_IN | EV_OUT);
    return true;
}

static size_t ws_write_hdr(uint8_t *dst, uint8_t opcode, size_t plen, const uint8_t *mask) {
    dst[0] = (uint8_t)(0x80u | (opcode & 0x0fu));
    uint8_t mbit = mask ? 0x80u : 0u;
    size_t hlen;
    if (plen < 126u) {
        dst[1] = (uint8_t)(mbit | plen);
        hlen = 2;
    } else if (plen <= 65535u) {
        dst[1] = (uint8_t)(mbit | 126u);
        dst[2] = (uint8_t)(plen >> 8);
        dst[3] = (uint8_t)(plen & 0xffu);
        hlen = 4;
    } else {
        dst[1] = (uint8_t)(mbit | 127u);
        uint64_t l = plen;
        for (int i = 0; i < 8; i++) dst[2 + i] = (uint8_t)(l >> (56 - i * 8));
        hlen = 10;
    }
    if (mask) {
        memcpy(dst + hlen, mask, 4);
        hlen += 4;
    }
    return hlen;
}

static bool ws_queue_frame_unmasked(int epfd, int fd, size_t slot, Buf *tx, uint32_t *tx_off,
                                    uint8_t *ev_mask, uint8_t opcode,
                                    const uint8_t *payload, size_t plen,
                                    const uint8_t *src_mask) {
    if (plen <= 4096u) {
        uint8_t fbuf[10 + 4096];
        size_t hlen = ws_write_hdr(fbuf, opcode, plen, NULL);
        if (src_mask) {
            for (size_t i = 0; i < plen; i++) fbuf[hlen + i] = payload[i] ^ src_mask[i & 3u];
        } else if (plen > 0) {
            memcpy(fbuf + hlen, payload, plen);
        }
        return ws_queue_raw(epfd, fd, slot, tx, tx_off, ev_mask, fbuf, hlen + plen);
    }
    uint8_t hdr[10];
    size_t hlen = ws_write_hdr(hdr, opcode, plen, NULL);
    if (!ws_queue_raw(epfd, fd, slot, tx, tx_off, ev_mask, hdr, hlen)) return false;
    if (*tx_off > 0) {
        buf_consume(tx, *tx_off);
        *tx_off = 0;
    }
    uint32_t start = tx->len;
    if (!buf_append(tx, payload, plen)) return false;
    if (src_mask) {
        for (size_t i = 0; i < plen; i++) tx->data[start + i] ^= src_mask[i & 3u];
    }
    return ws_flush_tx(epfd, fd, slot, tx, tx_off, ev_mask);
}

static bool ws_queue_frame_masked(int epfd, int fd, size_t slot, Buf *tx, uint32_t *tx_off,
                                  uint8_t *ev_mask, uint8_t opcode,
                                  const uint8_t *payload, size_t plen,
                                  const uint8_t mask[4]) {
    uint8_t fbuf[14 + 256];
    if (plen <= 256u) {
        size_t hlen = ws_write_hdr(fbuf, opcode, plen, mask);
        for (size_t i = 0; i < plen; i++) fbuf[hlen + i] = payload[i] ^ mask[i & 3u];
        return ws_queue_raw(epfd, fd, slot, tx, tx_off, ev_mask, fbuf, hlen + plen);
    }
    uint8_t hdr[14];
    size_t hlen = ws_write_hdr(hdr, opcode, plen, mask);
    if (!ws_queue_raw(epfd, fd, slot, tx, tx_off, ev_mask, hdr, hlen)) return false;
    if (*tx_off > 0) {
        buf_consume(tx, *tx_off);
        *tx_off = 0;
    }
    uint32_t start = tx->len;
    if (!buf_append(tx, payload, plen)) return false;
    for (size_t i = 0; i < plen; i++) tx->data[start + i] ^= mask[i & 3u];
    return ws_flush_tx(epfd, fd, slot, tx, tx_off, ev_mask);
}

/* ========================================================================
 * WEBSOCKET SERVER
 * ======================================================================== */

enum {
    WS_SRV_FREE = 0,
    WS_SRV_HANDSHAKE = 1,
    WS_SRV_OPEN = 2,
};

typedef struct {
    Buf rx;
    Buf tx;
    int fd;
    uint32_t tx_off;
    uint8_t phase;
    uint8_t ev_mask;
    uint8_t counted;
    uint8_t closing;
} WsSrvConn;

typedef struct {
    uint64_t shard;
    uint16_t port;
    uint64_t target;
    uint64_t timeout_ms;
    Counters *ctrs;
} WsSrvArgs;

static void ws_srv_close(int epfd, WsSrvConn *c, size_t slot, SizeVec *free_list, Counters *ctrs) {
    if (c->counted) {
        ctr_leave(ctrs);
        c->counted = 0;
    }
    if (c->fd >= 0) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
        c->fd = -1;
    }
    buf_free(&c->rx);
    buf_free(&c->tx);
    c->tx_off = 0;
    c->phase = WS_SRV_FREE;
    c->ev_mask = 0;
    c->closing = 0;
    svec_push(free_list, slot);
}

static void *ws_server_shard(void *arg) {
    const WsSrvArgs *a = (const WsSrvArgs *)arg;
    uint16_t bound = 0;
    int lfd = make_listener(a->shard, a->port, &bound);
    if (lfd < 0) {
        ctr_fail_boot(a->ctrs, a->shard);
        return NULL;
    }
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        close(lfd);
        ctr_fail_boot(a->ctrs, a->shard);
        return NULL;
    }
    uint8_t lmask = 0;
    if (!ep_add(epfd, lfd, LISTENER_TOK, &lmask, EV_IN)) {
        close(epfd);
        close(lfd);
        ctr_fail_boot(a->ctrs, a->shard);
        return NULL;
    }
    ctr_mark_ready(a->ctrs, a->shard, bound);

    WsSrvConn *conns = NULL;
    size_t conns_len = 0, conns_cap = 0;
    SizeVec free_list = {0};
    struct epoll_event *events = malloc(EP_EVENTS_MAX * sizeof(*events));
    if (!events) {
        atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
        ctr_stop(a->ctrs);
        close(epfd);
        close(lfd);
        return NULL;
    }

    uint64_t local_done = 0;
    uint64_t local_frames = 0;
    uint64_t deadline_ns = make_deadline(now_ns(), a->timeout_ms);
    uint8_t tmp[4096];

    while (!ctr_is_stopped(a->ctrs)) {
        if (deadline_ns > 0 && now_ns() >= deadline_ns) {
            ctr_stop(a->ctrs);
            break;
        }

        size_t acc_n = 0;
        size_t acc_retries = 0;
        while (acc_n < ACCEPT_BATCH) {
            int cfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cfd < 0) {
                int err = errno;
                if (err == EINTR) continue;
                if (err == EAGAIN || err == EWOULDBLOCK) break;
                if (is_transient_accept(err)) {
                    if (++acc_retries >= ACCEPT_TRANSIENT_LIMIT) break;
                    continue;
                }
                atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                ctr_stop(a->ctrs);
                break;
            }
            size_t slot;
            if (free_list.len > 0) {
                slot = free_list.data[--free_list.len];
                WsSrvConn *c = &conns[slot];
                c->fd = cfd;
                c->tx_off = 0;
                c->phase = WS_SRV_HANDSHAKE;
                c->ev_mask = 0;
                c->counted = 0;
                c->closing = 0;
            } else {
                if (conns_len == conns_cap) {
                    size_t nc = grow_cap(conns_cap, conns_len + 1);
                    WsSrvConn *p = realloc(conns, nc * sizeof(WsSrvConn));
                    if (!p) {
                        close(cfd);
                        atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                        ctr_stop(a->ctrs);
                        break;
                    }
                    conns = p;
                    conns_cap = nc;
                }
                slot = conns_len++;
                memset(&conns[slot], 0, sizeof(WsSrvConn));
                conns[slot].fd = cfd;
                conns[slot].phase = WS_SRV_HANDSHAKE;
            }
            if (!ep_add(epfd, cfd, slot, &conns[slot].ev_mask, EV_IN)) {
                atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                ws_srv_close(epfd, &conns[slot], slot, &free_list, a->ctrs);
                break;
            }
            acc_n++;
        }

        int wait_ms = (acc_n >= ACCEPT_BATCH) ? 0 : 1;
        int nev = epoll_wait(epfd, events, EP_EVENTS_MAX, wait_ms);
        if (nev <= 0) continue;

        for (int k = 0; k < nev; k++) {
            uint64_t tok = events[k].data.u64;
            if (tok == LISTENER_TOK) continue;
            size_t slot = (size_t)tok;
            if (slot >= conns_len || conns[slot].phase == WS_SRV_FREE) continue;
            WsSrvConn *c = &conns[slot];

            if (c->tx.len > 0) {
                if (!ws_flush_tx(epfd, c->fd, slot, &c->tx, &c->tx_off, &c->ev_mask)) {
                    if (c->closing) local_done++;
                    else atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                    ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                    continue;
                }
                if (c->closing && c->tx.len == 0) {
                    local_done++;
                    ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                    continue;
                }
            }

            if (c->closing) continue;

            ssize_t got = recv_nb(c->fd, tmp, sizeof(tmp));
            if (got == 0 || got == -2) {
                if (got == -2 && !c->closing) {
                    atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                } else if (c->phase == WS_SRV_OPEN) {
                    local_done++;
                }
                ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                continue;
            }
            if (got < 0) continue;

            const uint8_t *buf;
            size_t blen;
            bool from_rx = false;
            if (c->rx.len == 0) {
                buf = tmp;
                blen = (size_t)got;
            } else {
                if (!buf_append(&c->rx, tmp, (size_t)got)) {
                    atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                    ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                    continue;
                }
                buf = c->rx.data;
                blen = c->rx.len;
                from_rx = true;
            }

            size_t consumed = 0;
            bool stop_hit = false;

            if (c->phase == WS_SRV_HANDSHAKE) {
                size_t hend = 0;
                if (find_head_end(buf, blen, &hend)) {
                    const uint8_t *path = (const uint8_t *)"/";
                    size_t plen = 1;
                    parse_get_target(buf, hend, &path, &plen);
                    if (plen == 7 && memcmp(path, "/__stop", 7) == 0) {
                        ctr_stop(a->ctrs);
                        (void)send_nb(c->fd, RESP_200_CLOSE, sizeof(RESP_200_CLOSE) - 1);
                        ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                        stop_hit = true;
                    } else {
                        const uint8_t *key = NULL;
                        size_t klen = 0;
                        char accept[29];
                        if (!parse_header_ci(buf, hend, "sec-websocket-key", &key, &klen) ||
                            !ws_accept_from_key(key, klen, accept)) {
                            atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                            ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                            continue;
                        }
                        consumed = hend;
                        char reply[256];
                        int rlen = snprintf(
                            reply, sizeof(reply),
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: %s\r\n\r\n",
                            accept);
                        c->phase = WS_SRV_OPEN;
                        uint64_t cur = ctr_enter(a->ctrs);
                        c->counted = 1;
                        if (a->target == 0 || cur >= a->target) ctr_release(a->ctrs);
                        if (!ws_queue_raw(epfd, c->fd, slot, &c->tx, &c->tx_off, &c->ev_mask,
                                          (const uint8_t *)reply, (size_t)rlen)) {
                            atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                            ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                            continue;
                        }
                    }
                } else if (blen > MAX_HTTP_HEAD) {
                    atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                    ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                    continue;
                }
            }

            if (stop_hit) break;

            if (c->phase == WS_SRV_OPEN && consumed < blen) {
                bool drop_err = false;
                while (consumed < blen) {
                    WsFrameView fv;
                    WsDecRes dr = ws_decode_frame(buf + consumed, blen - consumed,
                                                  MAX_WS_FRAME, true, &fv);
                    if (dr == WS_DEC_INCOMPLETE) break;
                    if (dr == WS_DEC_ERR) {
                        drop_err = true;
                        break;
                    }
                    consumed += fv.consumed;
                    if (fv.opcode == WS_OP_CLOSE) {
                        c->closing = 1;
                        static const uint8_t close_frame[2] = {0x88u, 0x00u};
                        if (!ws_queue_raw(epfd, c->fd, slot, &c->tx, &c->tx_off, &c->ev_mask,
                                          close_frame, 2)) {
                            local_done++;
                            ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                            goto next_srv_ev;
                        }
                        break;
                    } else if (fv.opcode == WS_OP_PING) {
                        if (!ws_queue_frame_unmasked(epfd, c->fd, slot, &c->tx, &c->tx_off,
                                                     &c->ev_mask, WS_OP_PONG,
                                                     fv.payload, fv.plen,
                                                     fv.masked ? fv.mask : NULL)) {
                            drop_err = true;
                            break;
                        }
                        local_frames++;
                    } else if (fv.opcode == WS_OP_TEXT || fv.opcode == WS_OP_BINARY) {
                        if (!ws_queue_frame_unmasked(epfd, c->fd, slot, &c->tx, &c->tx_off,
                                                     &c->ev_mask, fv.opcode,
                                                     fv.payload, fv.plen,
                                                     fv.masked ? fv.mask : NULL)) {
                            drop_err = true;
                            break;
                        }
                        local_frames++;
                    }
                }
                if (drop_err) {
                    atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                    ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                    continue;
                }
                if (c->closing && c->tx.len == 0) {
                    local_done++;
                    ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                    continue;
                }
            }

            if (c->phase != WS_SRV_FREE) {
                if (from_rx) {
                    buf_consume(&c->rx, consumed);
                } else if (consumed < blen) {
                    if (!buf_append(&c->rx, buf + consumed, blen - consumed)) {
                        atomic_fetch_add_explicit(&a->ctrs->failed, 1ULL, memory_order_relaxed);
                        ws_srv_close(epfd, c, slot, &free_list, a->ctrs);
                    }
                }
            }
        next_srv_ev:;
        }
    }

    atomic_fetch_add_explicit(&a->ctrs->completed, local_done, memory_order_relaxed);
    atomic_fetch_add_explicit(&a->ctrs->frames_ok, local_frames, memory_order_relaxed);
    for (size_t i = 0; i < conns_len; i++) {
        if (conns[i].phase != WS_SRV_FREE && conns[i].fd >= 0) close(conns[i].fd);
        buf_free(&conns[i].rx);
        buf_free(&conns[i].tx);
    }
    free(conns);
    svec_free(&free_list);
    free(events);
    close(epfd);
    close(lfd);
    return NULL;
}

static int run_ws_server(int argc, char **argv) {
    uint16_t port = (uint16_t)arg_u64(argc, argv, "port", 0);
    uint64_t shards = arg_u64(argc, argv, "shards", 1);
    if (shards < 1) shards = 1;
    if (shards > MAX_SHARDS) shards = MAX_SHARDS;
    uint64_t target = arg_u64(argc, argv, "target", 1000);
    uint64_t timeout_ms = arg_u64(argc, argv, "timeout-ms", 60000);
    const char *ready_file = arg_str(argc, argv, "ready-file", "");

    Counters ctrs;
    ctrs_init(&ctrs);
    if (target == 0) ctr_release(&ctrs);

    pthread_t threads[MAX_SHARDS];
    WsSrvArgs args[MAX_SHARDS];
    bool spawned[MAX_SHARDS];
    memset(spawned, 0, sizeof(spawned));

    args[0] = (WsSrvArgs){
        .shard = 0, .port = port, .target = target, .timeout_ms = timeout_ms, .ctrs = &ctrs,
    };
    if (pthread_create(&threads[0], NULL, ws_server_shard, &args[0]) != 0) {
        atomic_fetch_add_explicit(&ctrs.failed, 1ULL, memory_order_relaxed);
    } else {
        spawned[0] = true;
        uint16_t actual_port = 0;
        if (wait_shard0_port(&ctrs, &actual_port)) {
            for (uint64_t s = 1; s < shards; s++) {
                args[s] = args[0];
                args[s].shard = s;
                args[s].port = actual_port;
                if (pthread_create(&threads[s], NULL, ws_server_shard, &args[s]) == 0) {
                    spawned[s] = true;
                } else {
                    atomic_fetch_add_explicit(&ctrs.failed, 1ULL, memory_order_relaxed);
                    ctr_stop(&ctrs);
                    break;
                }
            }
            if (wait_all_shards_ready(&ctrs, shards)) {
                write_ready_atomic(ready_file, actual_port, shards);
                printf("READY port=%u shards=%" PRIu64 "\n", (unsigned)actual_port, shards);
                fflush(stdout);
            }
        }
    }

    for (uint64_t s = 0; s < shards; s++) {
        if (spawned[s]) pthread_join(threads[s], NULL);
    }

    uint64_t peak = atomic_load_explicit(&ctrs.peak, memory_order_acquire);
    bool released = atomic_load_explicit(&ctrs.released, memory_order_acquire) != 0;
    uint64_t closed_conns = atomic_load_explicit(&ctrs.completed, memory_order_acquire);
    uint64_t frames_ok = atomic_load_explicit(&ctrs.frames_ok, memory_order_acquire);
    uint64_t failed = atomic_load_explicit(&ctrs.failed, memory_order_acquire);

    printf("{\"suite\":\"ws\",\"role\":\"server\",\"impl\":\"%s\","
           "\"target\":%" PRIu64 ",\"shards\":%" PRIu64 ",\"peak_open\":%" PRIu64 ","
           "\"barrier_met\":%s,\"closed_conns\":%" PRIu64 ",\"frames_ok\":%" PRIu64 ","
           "\"failed\":%" PRIu64 ",\"rss_kib\":%" PRIu64 ",\"cpu_ms\":%" PRIu64 "}\n",
           IMPL_NAME, target, shards, peak, released ? "true" : "false",
           closed_conns, frames_ok, failed, read_vm_hwm_kib(), read_cpu_ms());
    fflush(stdout);

    ctrs_destroy(&ctrs);
    return (failed > 0 || (target > 0 && !released)) ? 1 : 0;
}

/* ========================================================================
 * WEBSOCKET CLIENT
 * ======================================================================== */

enum {
    WS_CLI_DONE = 0,
    WS_CLI_CONNECTING = 1,
    WS_CLI_HANDSHAKING = 2,
    WS_CLI_WAITING_BARRIER = 3,
    WS_CLI_MESSAGING = 4,
    WS_CLI_CLOSING = 5,
};

typedef struct {
    Buf rx;
    Buf tx;
    uint64_t id;
    uint64_t round_sent;
    uint64_t msg_start_ns;
    int fd;
    uint32_t tx_off;
    uint8_t phase;
    uint8_t ev_mask;
    uint8_t counted;
} WsCliConn;

typedef struct {
    uint64_t shard;
    uint64_t shards;
    uint16_t port;
    uint64_t count;
    uint64_t global_target;
    uint64_t rounds;
    uint64_t timeout_ms;
    Counters *ctrs;
    LatBag *lats;
} WsCliArgs;

static void ws_cli_close(int epfd, WsCliConn *c, Counters *ctrs, uint64_t *active) {
    if (c->counted) {
        ctr_leave(ctrs);
        c->counted = 0;
    }
    if (c->fd >= 0) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
        c->fd = -1;
    }
    buf_free(&c->rx);
    buf_free(&c->tx);
    c->tx_off = 0;
    c->phase = WS_CLI_DONE;
    c->ev_mask = 0;
    if (*active > 0) (*active)--;
}

static bool ws_cli_send_round(int epfd, WsCliConn *c, size_t slot, uint64_t round, uint64_t now) {
    char msg[64];
    int mlen = snprintf(msg, sizeof(msg), "p-%" PRIu64 "-%" PRIu64, c->id, round);
    if (mlen <= 0) return false;
    uint8_t mask[4];
    ws_mask_for(c->id, round, mask);
    c->phase = WS_CLI_MESSAGING;
    c->round_sent = round;
    c->msg_start_ns = now;
    return ws_queue_frame_masked(epfd, c->fd, slot, &c->tx, &c->tx_off, &c->ev_mask,
                                 WS_OP_TEXT, (const uint8_t *)msg, (size_t)mlen, mask);
}

static bool ws_cli_send_close(int epfd, WsCliConn *c, size_t slot, uint64_t mask_round) {
    static const uint8_t payload[2] = {0x03u, 0xe8u}; /* code 1000 */
    uint8_t mask[4];
    ws_mask_for(c->id, mask_round, mask);
    return ws_queue_frame_masked(epfd, c->fd, slot, &c->tx, &c->tx_off, &c->ev_mask,
                                 WS_OP_CLOSE, payload, 2, mask);
}

static bool ws_cli_send_upgrade(int epfd, WsCliConn *c, size_t slot, uint64_t shard) {
    uint8_t nonce[16];
    char key_b64[25];
    ws_nonce_for(c->id, nonce);
    base64_encode(nonce, 16, key_b64);
    char req[256];
    int rlen = snprintf(
        req, sizeof(req),
        "GET /ws HTTP/1.1\r\n"
        "Host: 127.0.0.%u\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n",
        (unsigned)(1u + (shard % 250u)), key_b64);
    if (rlen <= 0) return false;
    c->phase = WS_CLI_HANDSHAKING;
    if (!ws_queue_raw(epfd, c->fd, slot, &c->tx, &c->tx_off, &c->ev_mask,
                      (const uint8_t *)req, (size_t)rlen)) {
        return false;
    }
    ep_set(epfd, c->fd, slot, &c->ev_mask, c->tx.len > 0 ? (EV_IN | EV_OUT) : EV_IN);
    return true;
}

static void ws_cli_flush_waiting(int epfd, WsCliConn *conns, size_t conns_len, SizeVec *waiting,
                                 Counters *ctrs, uint64_t rounds, bool *barrier_started,
                                 uint64_t *active, uint64_t *local_done, uint64_t *local_fail,
                                 uint64_t *local_ck) {
    if (*barrier_started || !ctr_is_released(ctrs)) return;
    *barrier_started = true;
    uint64_t now = now_ns();
    for (size_t i = 0; i < waiting->len; i++) {
        size_t s = waiting->data[i];
        if (s >= conns_len || conns[s].phase != WS_CLI_WAITING_BARRIER) continue;
        WsCliConn *c = &conns[s];
        if (rounds == 0) {
            if (!ws_cli_send_close(epfd, c, s, 0)) {
                (*local_fail)++;
                ws_cli_close(epfd, c, ctrs, active);
            } else if (c->tx.len > 0) {
                c->phase = WS_CLI_CLOSING;
            } else {
                (*local_done)++;
                *local_ck += checksum_tag(c->id, 0);
                ws_cli_close(epfd, c, ctrs, active);
            }
        } else {
            if (!ws_cli_send_round(epfd, c, s, 1, now)) {
                (*local_fail)++;
                ws_cli_close(epfd, c, ctrs, active);
            }
        }
    }
    svec_free(waiting);
}

static void *ws_client_shard(void *arg) {
    const WsCliArgs *a = (const WsCliArgs *)arg;
    if (a->count == 0) return NULL;

    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        atomic_fetch_add_explicit(&a->ctrs->failed, a->count, memory_order_relaxed);
        return NULL;
    }

    WsCliConn *conns = calloc((size_t)a->count, sizeof(WsCliConn));
    size_t conns_len = 0;
    SizeVec waiting = {0};
    struct epoll_event *events = malloc(EP_EVENTS_MAX * sizeof(*events));
    uint64_t *local_lats = malloc(LAT_CAP_PER_SHARD * sizeof(uint64_t));
    if (!conns || !events || !local_lats) {
        atomic_fetch_add_explicit(&a->ctrs->failed, a->count, memory_order_relaxed);
        free(conns);
        free(events);
        free(local_lats);
        close(epfd);
        return NULL;
    }

    size_t local_lats_len = 0;
    uint64_t lat_total = a->count * (a->rounds > 0 ? a->rounds : 1ULL);
    uint64_t lat_stride = lat_total / LAT_CAP_PER_SHARD;
    if (lat_stride < 1) lat_stride = 1;

    uint64_t started = 0;
    uint64_t active = 0;
    bool barrier_started = false;
    uint64_t local_done = 0;
    uint64_t local_fail = 0;
    uint64_t local_frames = 0;
    uint64_t local_ck = 0;
    uint64_t deadline_ns = make_deadline(now_ns(), a->timeout_ms);
    uint8_t tmp[4096];

    while ((started < a->count || active > 0) &&
           !g_sig_stop &&
           (deadline_ns == 0 || now_ns() < deadline_ns)) {
        size_t batch = 0;
        while (started < a->count && batch < CONNECT_BATCH) {
            uint64_t gid = a->shard + started * a->shards;
            started++;
            batch++;

            bool connected = false;
            int fd = start_connect(a->shard, a->port, &connected);
            if (fd < 0) {
                local_fail++;
                continue;
            }
            size_t slot = conns_len++;
            WsCliConn *c = &conns[slot];
            c->fd = fd;
            c->id = gid;
            c->phase = connected ? WS_CLI_HANDSHAKING : WS_CLI_CONNECTING;
            c->ev_mask = 0;
            active++;

            if (connected) {
                if (!ep_add(epfd, fd, slot, &c->ev_mask, EV_IN)) {
                    local_fail++;
                    ws_cli_close(epfd, c, a->ctrs, &active);
                    continue;
                }
                if (!ws_cli_send_upgrade(epfd, c, slot, a->shard)) {
                    local_fail++;
                    ws_cli_close(epfd, c, a->ctrs, &active);
                }
            } else {
                if (!ep_add(epfd, fd, slot, &c->ev_mask, EV_OUT)) {
                    local_fail++;
                    ws_cli_close(epfd, c, a->ctrs, &active);
                }
            }
        }

        ws_cli_flush_waiting(epfd, conns, conns_len, &waiting, a->ctrs, a->rounds,
                             &barrier_started, &active, &local_done, &local_fail, &local_ck);

        if (active == 0 && started >= a->count) break;
        int wait_ms = (started < a->count) ? 0 : 1;
        int nev = epoll_wait(epfd, events, EP_EVENTS_MAX, wait_ms);
        if (nev <= 0) continue;
        uint64_t ev_now = now_ns();

        for (int k = 0; k < nev; k++) {
            size_t slot = (size_t)events[k].data.u64;
            if (slot >= conns_len || conns[slot].phase == WS_CLI_DONE) continue;
            WsCliConn *c = &conns[slot];

            if (c->phase == WS_CLI_CONNECTING) {
                if (!finish_connect(c->fd) || !ws_cli_send_upgrade(epfd, c, slot, a->shard)) {
                    local_fail++;
                    ws_cli_close(epfd, c, a->ctrs, &active);
                    continue;
                }
            } else if (c->tx.len > 0) {
                if (!ws_flush_tx(epfd, c->fd, slot, &c->tx, &c->tx_off, &c->ev_mask)) {
                    local_fail++;
                    ws_cli_close(epfd, c, a->ctrs, &active);
                    continue;
                }
                if (c->phase == WS_CLI_CLOSING && c->tx.len == 0) {
                    local_done++;
                    if (a->rounds == 0) local_ck += checksum_tag(c->id, 0);
                    ws_cli_close(epfd, c, a->ctrs, &active);
                    continue;
                }
            }

            if (c->phase == WS_CLI_CLOSING) continue;

            ssize_t got = recv_nb(c->fd, tmp, sizeof(tmp));
            if (got == 0 || got == -2) {
                local_fail++;
                ws_cli_close(epfd, c, a->ctrs, &active);
                continue;
            }
            if (got < 0) continue;

            const uint8_t *buf;
            size_t blen;
            bool from_rx = false;
            if (c->rx.len == 0) {
                buf = tmp;
                blen = (size_t)got;
            } else {
                if (!buf_append(&c->rx, tmp, (size_t)got)) {
                    local_fail++;
                    ws_cli_close(epfd, c, a->ctrs, &active);
                    continue;
                }
                buf = c->rx.data;
                blen = c->rx.len;
                from_rx = true;
            }

            size_t consumed = 0;
            bool errored = false;
            bool finished = false;

            if (c->phase == WS_CLI_HANDSHAKING) {
                size_t hend = 0;
                if (find_head_end(buf, blen, &hend)) {
                    const uint8_t *acc = NULL;
                    size_t alen = 0;
                    uint8_t nonce[16];
                    char key_b64[25];
                    char expected[29];
                    ws_nonce_for(c->id, nonce);
                    base64_encode(nonce, 16, key_b64);
                    ws_accept_from_key((const uint8_t *)key_b64, 24, expected);

                    if (!status_is(buf, hend, "101") ||
                        !parse_header_ci(buf, hend, "sec-websocket-accept", &acc, &alen) ||
                        alen != 28 || memcmp(acc, expected, 28) != 0) {
                        errored = true;
                    } else {
                        consumed = hend;
                        if (!c->counted) {
                            uint64_t cur = ctr_enter(a->ctrs);
                            c->counted = 1;
                            if (cur >= a->global_target) ctr_release(a->ctrs);
                        }
                        if (ctr_is_released(a->ctrs)) {
                            if (a->rounds == 0) {
                                if (!ws_cli_send_close(epfd, c, slot, 0)) errored = true;
                                else finished = true;
                            } else {
                                if (!ws_cli_send_round(epfd, c, slot, 1, ev_now)) errored = true;
                            }
                        } else {
                            c->phase = WS_CLI_WAITING_BARRIER;
                            svec_push(&waiting, slot);
                        }
                    }
                } else if (blen > MAX_HTTP_HEAD) {
                    errored = true;
                }
            }

            if (!errored && !finished && c->phase == WS_CLI_MESSAGING && consumed < blen) {
                while (consumed < blen) {
                    WsFrameView fv;
                    WsDecRes dr = ws_decode_frame(buf + consumed, blen - consumed,
                                                  MAX_WS_FRAME, false, &fv);
                    if (dr == WS_DEC_INCOMPLETE) break;
                    if (dr == WS_DEC_ERR || fv.masked || !fv.fin) {
                        errored = true;
                        break;
                    }
                    consumed += fv.consumed;
                    if (fv.opcode == WS_OP_TEXT) {
                        char exp[64];
                        int elen = snprintf(exp, sizeof(exp), "p-%" PRIu64 "-%" PRIu64,
                                            c->id, c->round_sent);
                        if (elen <= 0 || fv.plen != (size_t)elen ||
                            memcmp(fv.payload, exp, (size_t)elen) != 0) {
                            errored = true;
                            break;
                        }
                        local_frames++;
                        local_ck += checksum_tag(c->id, c->round_sent);
                        if (local_frames % lat_stride == 0 && local_lats_len < LAT_CAP_PER_SHARD) {
                            uint64_t dt = (ev_now > c->msg_start_ns)
                                              ? (ev_now - c->msg_start_ns) / 1000ULL
                                              : 0ULL;
                            local_lats[local_lats_len++] = dt;
                        }
                        if (c->round_sent >= a->rounds) {
                            if (!ws_cli_send_close(epfd, c, slot, a->rounds + 1)) errored = true;
                            else finished = true;
                            break;
                        } else {
                            if (!ws_cli_send_round(epfd, c, slot, c->round_sent + 1, ev_now)) {
                                errored = true;
                                break;
                            }
                        }
                    } else if (fv.opcode == WS_OP_CLOSE) {
                        errored = true;
                        break;
                    } else if (fv.opcode == WS_OP_PING || fv.opcode == WS_OP_PONG) {
                        /* ignore */
                    } else {
                        errored = true;
                        break;
                    }
                }
            }

            if (errored) {
                local_fail++;
                ws_cli_close(epfd, c, a->ctrs, &active);
            } else if (finished) {
                if (c->tx.len > 0) {
                    buf_free(&c->rx);
                    c->phase = WS_CLI_CLOSING;
                } else {
                    local_done++;
                    if (a->rounds == 0) local_ck += checksum_tag(c->id, 0);
                    ws_cli_close(epfd, c, a->ctrs, &active);
                }
            } else if (c->phase != WS_CLI_DONE) {
                if (from_rx) {
                    buf_consume(&c->rx, consumed);
                } else if (consumed < blen) {
                    if (!buf_append(&c->rx, buf + consumed, blen - consumed)) {
                        local_fail++;
                        ws_cli_close(epfd, c, a->ctrs, &active);
                    }
                }
            }
        }

        ws_cli_flush_waiting(epfd, conns, conns_len, &waiting, a->ctrs, a->rounds,
                             &barrier_started, &active, &local_done, &local_fail, &local_ck);
    }

    if (active > 0) local_fail += active;
    if (started < a->count) local_fail += a->count - started;
    atomic_fetch_add_explicit(&a->ctrs->completed, local_done, memory_order_relaxed);
    atomic_fetch_add_explicit(&a->ctrs->failed, local_fail, memory_order_relaxed);
    atomic_fetch_add_explicit(&a->ctrs->frames_ok, local_frames, memory_order_relaxed);
    atomic_fetch_add_explicit(&a->ctrs->checksum, local_ck, memory_order_relaxed);
    latbag_merge(a->lats, local_lats, local_lats_len);

    for (size_t i = 0; i < conns_len; i++) {
        if (conns[i].phase != WS_CLI_DONE && conns[i].fd >= 0) close(conns[i].fd);
        buf_free(&conns[i].rx);
        buf_free(&conns[i].tx);
    }
    free(conns);
    svec_free(&waiting);
    free(events);
    free(local_lats);
    close(epfd);
    return NULL;
}

static int run_ws_client(int argc, char **argv) {
    uint16_t port = (uint16_t)arg_u64(argc, argv, "port", 18080);
    uint64_t shards = arg_u64(argc, argv, "shards", 1);
    if (shards < 1) shards = 1;
    if (shards > MAX_SHARDS) shards = MAX_SHARDS;
    uint64_t target = arg_u64(argc, argv, "target", 1000);
    uint64_t rounds = arg_u64(argc, argv, "rounds", 1);
    uint64_t timeout_ms = arg_u64(argc, argv, "timeout-ms", 60000);

    Counters ctrs;
    ctrs_init(&ctrs);
    if (target == 0) ctr_release(&ctrs);
    LatBag lats;
    latbag_init(&lats);

    pthread_t threads[MAX_SHARDS];
    WsCliArgs args[MAX_SHARDS];
    bool spawned[MAX_SHARDS];
    memset(spawned, 0, sizeof(spawned));

    uint64_t t0 = now_ns();
    for (uint64_t s = 0; s < shards; s++) {
        args[s] = (WsCliArgs){
            .shard = s, .shards = shards, .port = port,
            .count = shard_share(target, shards, s),
            .global_target = target, .rounds = rounds,
            .timeout_ms = timeout_ms, .ctrs = &ctrs, .lats = &lats,
        };
        if (pthread_create(&threads[s], NULL, ws_client_shard, &args[s]) == 0) {
            spawned[s] = true;
        } else {
            atomic_fetch_add_explicit(&ctrs.failed, args[s].count, memory_order_relaxed);
        }
    }
    for (uint64_t s = 0; s < shards; s++) {
        if (spawned[s]) pthread_join(threads[s], NULL);
    }
    uint64_t t1 = now_ns();

    uint64_t wall_ns = (t1 > t0) ? (t1 - t0) : 1ULL;
    uint64_t wall_ms = wall_ns / 1000000ULL;
    if (lats.len > 1) qsort(lats.data, lats.len, sizeof(uint64_t), cmp_u64);
    uint64_t p50 = pct_sorted(lats.data, lats.len, 50, 100);
    uint64_t p99 = pct_sorted(lats.data, lats.len, 99, 100);

    uint64_t peak = atomic_load_explicit(&ctrs.peak, memory_order_acquire);
    uint64_t completed = atomic_load_explicit(&ctrs.completed, memory_order_acquire);
    uint64_t frames_ok = atomic_load_explicit(&ctrs.frames_ok, memory_order_acquire);
    uint64_t failed = atomic_load_explicit(&ctrs.failed, memory_order_acquire);
    uint64_t ck = atomic_load_explicit(&ctrs.checksum, memory_order_acquire);

    printf("{\"suite\":\"ws\",\"role\":\"client\",\"impl\":\"%s\","
           "\"target\":%" PRIu64 ",\"rounds\":%" PRIu64 ",\"shards\":%" PRIu64 ","
           "\"peak_open\":%" PRIu64 ",\"completed\":%" PRIu64 ",\"frames_ok\":%" PRIu64 ","
           "\"failed\":%" PRIu64 ",\"wall_ms\":%" PRIu64 ",\"p50_us\":%" PRIu64 ","
           "\"p99_us\":%" PRIu64 ",\"checksum\":%" PRIu64 ","
           "\"rss_kib\":%" PRIu64 ",\"cpu_ms\":%" PRIu64 "}\n",
           IMPL_NAME, target, rounds, shards, peak, completed, frames_ok,
           failed, wall_ms, p50, p99, ck, read_vm_hwm_kib(), read_cpu_ms());
    fflush(stdout);

    latbag_destroy(&lats);
    ctrs_destroy(&ctrs);

    return (failed > 0 || completed != target || frames_ok != target * rounds) ? 1 : 0;
}

/* ========================================================================
 * MAIN
 * ======================================================================== */

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    if (argc < 2) {
        fprintf(stderr, "usage: c-epoll <http-server|http-client|ws-server|ws-client|stop> [--flags]\n");
        return 2;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "http-server") == 0) return run_http_server(argc, argv);
    if (strcmp(sub, "http-client") == 0) return run_http_client(argc, argv);
    if (strcmp(sub, "ws-server") == 0) return run_ws_server(argc, argv);
    if (strcmp(sub, "ws-client") == 0) return run_ws_client(argc, argv);
    if (strcmp(sub, "stop") == 0) return run_stop(argc, argv);

    fprintf(stderr, "error: unknown subcommand '%s'\n", sub);
    return 2;
}