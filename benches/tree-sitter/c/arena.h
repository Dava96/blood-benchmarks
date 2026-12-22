#ifndef TS_BENCH_ARENA_H
#define TS_BENCH_ARENA_H

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define TS_BUMP_HAS_ASAN 1
#  endif
#elif defined(__SANITIZE_ADDRESS__)
#  define TS_BUMP_HAS_ASAN 1
#endif

#if defined(TS_BUMP_HAS_ASAN)
#  include <sanitizer/asan_interface.h>
#  define TS_BUMP_POISON(addr, sz)   ASAN_POISON_MEMORY_REGION((addr), (sz))
#  define TS_BUMP_UNPOISON(addr, sz) ASAN_UNPOISON_MEMORY_REGION((addr), (sz))
#  define TS_BUMP_REDZONE            ((size_t)16)
#else
#  define TS_BUMP_POISON(addr, sz)   ((void)0)
#  define TS_BUMP_UNPOISON(addr, sz) ((void)0)
#  define TS_BUMP_REDZONE            ((size_t)0)
#endif

#define TS_BUMP_ALIGN       ((size_t)16)
#define TS_BUMP_INIT_CHUNK  ((size_t)4 * 1024 * 1024)
#define TS_BUMP_MAX_CHUNK   ((size_t)64 * 1024 * 1024)

typedef struct BumpHdr {
    size_t size;
    size_t cap;
} BumpHdr;

typedef struct BumpChunk {
    struct BumpChunk *next;
    size_t cap;
    size_t used;
    alignas(16) unsigned char data[];
} BumpChunk;

_Static_assert(sizeof(BumpHdr) == TS_BUMP_ALIGN, "BumpHdr must be 16 bytes");
_Static_assert(offsetof(BumpChunk, data) % TS_BUMP_ALIGN == 0, "BumpChunk.data must be 16-byte aligned");

typedef struct BumpArena {
    BumpChunk *head;
    BumpChunk *tail;
    BumpChunk *cur;
    BumpChunk *last_chunk;
    void *last_ptr;
    size_t next_cap;
} BumpArena;

static BumpArena g_ts_bump = {0};

static inline size_t bump_align_up(size_t n) {
    return (n + (TS_BUMP_ALIGN - 1)) & ~(TS_BUMP_ALIGN - 1);
}

static BumpChunk *bump_grow(size_t min_bytes) {
    size_t cap = g_ts_bump.next_cap ? g_ts_bump.next_cap : TS_BUMP_INIT_CHUNK;
    if (cap < min_bytes) {
        cap = min_bytes;
    }
    if (cap > SIZE_MAX - sizeof(BumpChunk) - (TS_BUMP_ALIGN - 1)) {
        return NULL;
    }
    cap = bump_align_up(cap);
    BumpChunk *c = (BumpChunk *)malloc(sizeof(BumpChunk) + cap);
    if (!c) {
        return NULL;
    }
    c->next = NULL;
    c->cap = cap;
    c->used = 0;
    TS_BUMP_POISON(c->data, c->cap);
    if (!g_ts_bump.head) {
        g_ts_bump.head = c;
        g_ts_bump.tail = c;
    } else {
        g_ts_bump.tail->next = c;
        g_ts_bump.tail = c;
    }
    size_t next = cap <= TS_BUMP_MAX_CHUNK / 2 ? cap * 2 : TS_BUMP_MAX_CHUNK;
    if (next < g_ts_bump.next_cap) {
        next = g_ts_bump.next_cap;
    }
    g_ts_bump.next_cap = next;
    return c;
}

static void *bump_malloc(size_t size) {
    size_t req = size == 0 ? 1 : size;
    if (req > SIZE_MAX - (TS_BUMP_ALIGN - 1) - sizeof(BumpHdr) - TS_BUMP_REDZONE) {
        return NULL;
    }
    size_t aligned = bump_align_up(req);
    size_t need = sizeof(BumpHdr) + aligned + TS_BUMP_REDZONE;

    BumpChunk *c = g_ts_bump.cur;
    while (c && need > c->cap - c->used) {
        c = c->next;
    }
    if (!c) {
        c = bump_grow(need);
        if (!c) {
            return NULL;
        }
    }
    g_ts_bump.cur = c;

    unsigned char *base = c->data + c->used;
    c->used += need;

    TS_BUMP_UNPOISON(base, sizeof(BumpHdr) + size);
    BumpHdr *hdr = (BumpHdr *)base;
    hdr->size = size;
    hdr->cap = aligned;
    void *ptr = base + sizeof(BumpHdr);
    TS_BUMP_POISON(base, sizeof(BumpHdr));

    g_ts_bump.last_chunk = c;
    g_ts_bump.last_ptr = ptr;
    return ptr;
}

static void *bump_calloc(size_t count, size_t size) {
    if (count != 0 && size > SIZE_MAX / count) {
        return NULL;
    }
    size_t total = count * size;
    void *ptr = bump_malloc(total);
    if (ptr && total > 0) {
        memset(ptr, 0, total);
    }
    return ptr;
}

static void bump_free(void *ptr) {
    if (!ptr) {
        return;
    }
    if (ptr == g_ts_bump.last_ptr) {
        g_ts_bump.last_ptr = NULL;
        g_ts_bump.last_chunk = NULL;
    }
#if defined(TS_BUMP_HAS_ASAN)
    unsigned char *base = (unsigned char *)ptr - sizeof(BumpHdr);
    TS_BUMP_UNPOISON(base, sizeof(BumpHdr));
    size_t cap = ((BumpHdr *)base)->cap;
    TS_BUMP_POISON(base, sizeof(BumpHdr) + cap + TS_BUMP_REDZONE);
#endif
}

static void *bump_realloc(void *ptr, size_t new_size) {
    if (!ptr) {
        return bump_malloc(new_size);
    }
    if (new_size == 0) {
        bump_free(ptr);
        return NULL;
    }

    unsigned char *base = (unsigned char *)ptr - sizeof(BumpHdr);
    TS_BUMP_UNPOISON(base, sizeof(BumpHdr));
    BumpHdr *hdr = (BumpHdr *)base;
    size_t old_size = hdr->size;
    size_t old_cap = hdr->cap;

    if (new_size <= old_cap) {
        if (new_size > old_size) {
            TS_BUMP_UNPOISON((unsigned char *)ptr + old_size, new_size - old_size);
        } else if (new_size < old_size) {
            TS_BUMP_POISON((unsigned char *)ptr + new_size, old_size - new_size);
        }
        hdr->size = new_size;
        TS_BUMP_POISON(base, sizeof(BumpHdr));
        return ptr;
    }

    if (new_size <= SIZE_MAX - (TS_BUMP_ALIGN - 1)) {
        size_t new_aligned = bump_align_up(new_size);
        if (ptr == g_ts_bump.last_ptr && g_ts_bump.last_chunk != NULL) {
            BumpChunk *c = g_ts_bump.last_chunk;
            size_t extra = new_aligned - old_cap;
            if (extra <= c->cap - c->used) {
                c->used += extra;
                TS_BUMP_UNPOISON((unsigned char *)ptr + old_size, new_size - old_size);
                TS_BUMP_POISON((unsigned char *)ptr + new_size, new_aligned - new_size + TS_BUMP_REDZONE);
                hdr->size = new_size;
                hdr->cap = new_aligned;
                TS_BUMP_POISON(base, sizeof(BumpHdr));
                return ptr;
            }
        }
    }
    TS_BUMP_POISON(base, sizeof(BumpHdr));

    void *np = bump_malloc(new_size);
    if (!np) {
        return NULL;
    }
    if (old_size > 0) {
        memcpy(np, ptr, old_size);
    }
    bump_free(ptr);
    return np;
}

static void bump_reset(void) {
    for (BumpChunk *c = g_ts_bump.head; c != NULL; c = c->next) {
        TS_BUMP_UNPOISON(c->data, c->cap);
        TS_BUMP_POISON(c->data, c->cap);
        c->used = 0;
    }
    g_ts_bump.cur = g_ts_bump.head;
    g_ts_bump.last_chunk = NULL;
    g_ts_bump.last_ptr = NULL;
}

static void bump_destroy(void) {
    BumpChunk *c = g_ts_bump.head;
    while (c != NULL) {
        BumpChunk *next = c->next;
        TS_BUMP_UNPOISON(c->data, c->cap);
        free(c);
        c = next;
    }
    memset(&g_ts_bump, 0, sizeof(g_ts_bump));
}

#endif /* TS_BENCH_ARENA_H */
