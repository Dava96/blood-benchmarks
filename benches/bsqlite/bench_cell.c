#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * bench_cell.c: minimal single-workload bbench driver for bsqlite vs SQLite 3.
 *
 * Strictly matched pragmas on BOTH engines:
 *   PRAGMA cache_size=-65536 (64 MiB; override via 4th CLI arg)
 *   PRAGMA mmap_size=0
 *   PRAGMA temp_store=0 (default on both; SQLite uses file-backed temp/sorter)
 *   WAL reads/writes: PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL (or OFF);
 *                     PRAGMA wal_autocheckpoint=0
 *   DELETE-mode writes: PRAGMA synchronous=NORMAL
 *
 * Matches bench/bsqlite/bench_v2.c fixture generators, SQL queries, and digest mix.
 * Build:
 *   clang-23 -std=c11 -O3 -march=x86-64-v3 -DMODE_BSQLITE ...
 *   clang-23 -std=c11 -O3 -march=x86-64-v3 -DMODE_SQLITE  ...
 *
 * Usage:
 *   bench_cell <fixture_dir> <work_dir> <workload> [cache_size]
 *   Env: BENCH_SQ_MUTEX=nomutex|fullmutex (default: nomutex)
 */

#define BP_MAX 4096

static void die_msg(const char *msg) {
    fprintf(stderr, "bench_cell: %s\n", msg);
    exit(2);
}

static void path_join(char *dst, size_t cap, const char *a, const char *b) {
    int n = snprintf(dst, cap, "%s/%s", a, b);
    if (n < 0 || (size_t)n >= cap) die_msg("path too long");
}

static void rm_db(const char *path) {
    char buf[BP_MAX];
    unlink(path);
    snprintf(buf, sizeof(buf), "%s-wal", path);
    unlink(buf);
    snprintf(buf, sizeof(buf), "%s-shm", path);
    unlink(buf);
    snprintf(buf, sizeof(buf), "%s-journal", path);
    unlink(buf);
}

/* ---------------- fixture formulas (identical to bench_v2.c) ---------------- */

static inline int64_t item_kind(int64_t id) { return (id - 1) % 100; }
static inline int64_t item_score(int64_t id) { return ((id * 48271LL) % 100003LL) - 50000; }
static inline int64_t item_val(int64_t id) { return (id * 1103515245LL + 12345LL) & 0x7fffffffLL; }

static inline uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *s = x;
    return x;
}

static void make_keys_scatter(int64_t *out, int n, int64_t max_id, uint64_t seed) {
    uint64_t s = seed;
    for (int i = 0; i < n; i++) out[i] = (int64_t)(xorshift64(&s) % (uint64_t)max_id) + 1;
}

static void make_keys_adj(int64_t *out, int n, int64_t max_id) {
    for (int i = 0; i < n; i++) out[i] = (i % max_id) + 1;
}

static void make_perm(int64_t *out, int n, uint64_t seed) {
    uint64_t s = seed;
    for (int i = 0; i < n; i++) out[i] = i + 1;
    for (int i = n - 1; i > 0; i--) {
        int j = (int)(xorshift64(&s) % (uint64_t)(i + 1));
        int64_t tmp = out[i];
        out[i] = out[j];
        out[j] = tmp;
    }
}

/* ---------------- digests ---------------- */

#define DG_BASIS 0xcbf29ce484222325ULL
#define DG_PRIME 0x100000001b3ULL
#define DG_DONE  0x444f4e45ULL

static inline uint64_t dg_mix(uint64_t h, uint64_t v) { return (h ^ v) * DG_PRIME; }
static inline uint64_t dg_fmix(uint64_t k) {
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}
static inline uint64_t dg_final(uint64_t h, uint64_t rows) {
    return dg_fmix(dg_mix(dg_mix(h, rows), DG_DONE));
}

/* ---------------- engine abstraction ---------------- */

static int64_t g_cache_size = -65536;

#if defined(MODE_BSQLITE)
#include "blood_sqlite.h"
typedef uint64_t Db;
typedef uint64_t Stmt;

static void bdie(const char *w, int32_t rc, uint64_t h) {
    char msg[512] = {0};
    if (rc == BSQLITE_TRAP) {
        fprintf(stderr, "BSQLITE TRAP at %s: code=%d msg=%s\n", w,
                blood_last_trap_code(), blood_last_trap_msg() ? blood_last_trap_msg() : "");
    } else {
        if (h) {
            uint64_t need = 0;
            if (bsqlite_errmsg(h, (uint8_t *)msg, sizeof(msg) - 1, &need) == BSQLITE_OK) {
                if (need >= sizeof(msg)) need = sizeof(msg) - 1;
                msg[need] = 0;
            }
        }
        fprintf(stderr, "BSQLITE ERR at %s: rc=%d msg=%s\n", w, rc, msg);
    }
    exit(2);
}

static void eng_init(void) {
    if (blood_thread_enter() != 0) die_msg("blood_thread_enter failed");
    if (bsqlite_abi_version() != 1) die_msg("unexpected bsqlite abi version");
}
static void eng_fini(void) { blood_thread_leave(); }
static void eng_exec(Db db, const char *sql) {
    int32_t rc = bsqlite_exec(db, (const uint8_t *)sql, strlen(sql));
    if (rc != BSQLITE_OK) bdie(sql, rc, db);
}
static void apply_matched_pragmas(Db db) {
    char q[64];
    snprintf(q, sizeof(q), "PRAGMA cache_size=%" PRId64, g_cache_size);
    eng_exec(db, q);
    eng_exec(db, "PRAGMA mmap_size=0");
}
static void eng_open(const char *path, bool ro, Db *db) {
    int32_t rc = bsqlite_open((const uint8_t *)path, strlen(path),
                              ro ? BSQLITE_OPEN_READONLY : BSQLITE_OPEN_WRITER, db);
    if (rc != BSQLITE_OK) bdie(path, rc, 0);
    if (strcmp(path, ":memory:") != 0) apply_matched_pragmas(*db);
}
static void eng_open_image_ro(const uint8_t *img, size_t len, Db *db) {
    int32_t rc = bsqlite_open_image(img, len, BSQLITE_OPEN_READONLY, db);
    if (rc != BSQLITE_OK) bdie("open_image", rc, 0);
}
static void eng_close(Db db) {
    int32_t rc = bsqlite_close(db);
    if (rc != BSQLITE_OK) bdie("close", rc, db);
}
static void eng_prep(Db db, const char *sql, Stmt *st) {
    int32_t rc = bsqlite_prepare(db, (const uint8_t *)sql, strlen(sql), st);
    if (rc != BSQLITE_OK) bdie(sql, rc, db);
}
static void eng_fin(Stmt st) {
    int32_t rc = bsqlite_finalize(st);
    if (rc != BSQLITE_OK) bdie("finalize", rc, 0);
}
static inline void eng_bind_i64(Stmt st, int idx, int64_t v) {
    int32_t rc = bsqlite_bind_int64(st, (uint32_t)idx, v);
    if (rc != BSQLITE_OK) bdie("bind_i64", rc, 0);
}
static inline int eng_step(Stmt st) {
    int32_t rc = bsqlite_step(st);
    if (rc == BSQLITE_ROW) return 1;
    if (rc == BSQLITE_DONE) return 0;
    bdie("step", rc, 0);
    return -1;
}
static inline void eng_reset(Stmt st) {
    int32_t rc = bsqlite_reset(st);
    if (rc != BSQLITE_OK) bdie("reset", rc, 0);
}
static inline int64_t eng_col_i64(Stmt st, int col) {
    int64_t v = 0;
    int32_t rc = bsqlite_column_int64(st, (uint32_t)col, &v);
    if (rc != BSQLITE_OK) bdie("col_i64", rc, 0);
    return v;
}
static inline int eng_col_count(Stmt st) {
    uint32_t n = 0;
    int32_t rc = bsqlite_column_count(st, &n);
    if (rc != BSQLITE_OK) bdie("column_count", rc, 0);
    return (int)n;
}

#elif defined(MODE_SQLITE)
#include <sqlite3.h>
typedef sqlite3 *Db;
typedef sqlite3_stmt *Stmt;
static int g_sq_mutex = SQLITE_OPEN_NOMUTEX;
static bool g_sq_temp_mem = false;
static bool g_sq_mmap = false;

static void sdie(const char *w, int rc, sqlite3 *db) {
    fprintf(stderr, "SQLITE ERR at %s: rc=%d msg=%s\n", w, rc,
            db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
    exit(2);
}
static void eng_init(void) {
    const char *m = getenv("BENCH_SQ_MUTEX");
    if (m && strcmp(m, "fullmutex") == 0) g_sq_mutex = SQLITE_OPEN_FULLMUTEX;
    const char *ts = getenv("BENCH_SQ_TEMP_MEM");
    if (ts && strcmp(ts, "1") == 0) g_sq_temp_mem = true;
    const char *mm = getenv("BENCH_SQ_MMAP");
    if (mm && strcmp(mm, "1") == 0) g_sq_mmap = true;
}
static void eng_fini(void) {}
static void eng_exec(Db db, const char *sql) {
    int rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    if (rc != SQLITE_OK) sdie(sql, rc, db);
}
static void apply_matched_pragmas(Db db) {
    char q[64];
    snprintf(q, sizeof(q), "PRAGMA cache_size=%" PRId64 ";", g_cache_size);
    eng_exec(db, q);
    eng_exec(db, g_sq_mmap ? "PRAGMA mmap_size=268435456;" : "PRAGMA mmap_size=0;");
    if (g_sq_temp_mem) eng_exec(db, "PRAGMA temp_store=MEMORY;");
}
static void eng_open(const char *path, bool ro, Db *db) {
    int flags = (ro ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)) | g_sq_mutex;
    int rc = sqlite3_open_v2(path, db, flags, NULL);
    if (rc != SQLITE_OK) sdie(path, rc, *db);
    if (strcmp(path, ":memory:") != 0) apply_matched_pragmas(*db);
}
static void eng_open_image_ro(const uint8_t *img, size_t len, Db *db) {
    int rc = sqlite3_open_v2(":memory:", db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | g_sq_mutex, NULL);
    if (rc != SQLITE_OK) sdie("open_mem_deser", rc, *db);
    unsigned char *copy = sqlite3_malloc64((sqlite3_uint64)len);
    if (!copy) abort();
    memcpy(copy, img, len);
    rc = sqlite3_deserialize(*db, "main", copy, (sqlite3_int64)len, (sqlite3_int64)len,
                             SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY);
    if (rc != SQLITE_OK) sdie("deserialize", rc, *db);
}
static void eng_close(Db db) {
    int rc = sqlite3_close(db);
    if (rc != SQLITE_OK) sdie("close", rc, db);
}
static void eng_prep(Db db, const char *sql, Stmt *st) {
    int rc = sqlite3_prepare_v2(db, sql, -1, st, NULL);
    if (rc != SQLITE_OK) sdie(sql, rc, db);
}
static void eng_fin(Stmt st) {
    int rc = sqlite3_finalize(st);
    if (rc != SQLITE_OK) sdie("finalize", rc, NULL);
}
static inline void eng_bind_i64(Stmt st, int idx, int64_t v) {
    int rc = sqlite3_bind_int64(st, idx, (sqlite3_int64)v);
    if (rc != SQLITE_OK) sdie("bind_i64", rc, NULL);
}
static inline int eng_step(Stmt st) {
    int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) return 1;
    if (rc == SQLITE_DONE) return 0;
    sdie("step", rc, NULL);
    return -1;
}
static inline void eng_reset(Stmt st) {
    int rc = sqlite3_reset(st);
    if (rc != SQLITE_OK) sdie("reset", rc, NULL);
}
static inline int64_t eng_col_i64(Stmt st, int col) {
    return (int64_t)sqlite3_column_int64(st, col);
}
static inline int eng_col_count(Stmt st) {
    return sqlite3_column_count(st);
}
#else
#error "Define MODE_BSQLITE or MODE_SQLITE"
#endif

static void populate_mem_items(Db db, int n) {
    eng_exec(db, "CREATE TABLE items(id INTEGER PRIMARY KEY, kind INT, score INT, val INT)");
    eng_exec(db, "BEGIN");
    Stmt st;
    eng_prep(db, "INSERT INTO items VALUES(?1, ?2, ?3, ?4)", &st);
    for (int64_t id = 1; id <= n; id++) {
        eng_bind_i64(st, 1, id);
        eng_bind_i64(st, 2, item_kind(id));
        eng_bind_i64(st, 3, item_score(id));
        eng_bind_i64(st, 4, item_val(id));
        if (eng_step(st) != 0) die_msg("expected DONE in populate");
        eng_reset(st);
    }
    eng_fin(st);
    eng_exec(db, "COMMIT");
}

static uint64_t run_pk1(Db db, const int64_t *keys, int n) {
    Stmt st;
    eng_prep(db, "SELECT val FROM items WHERE id = ?1", &st);
    uint64_t h = DG_BASIS, rows = 0;
    for (int i = 0; i < n; i++) {
        eng_bind_i64(st, 1, keys[i]);
        while (eng_step(st) == 1) {
            h = dg_mix(h, (uint64_t)eng_col_i64(st, 0));
            rows++;
        }
        eng_reset(st);
    }
    eng_fin(st);
    return dg_final(h, rows);
}

static uint64_t run_pk3(Db db, const int64_t *keys, int n) {
    Stmt st;
    eng_prep(db, "SELECT kind, score, val FROM items WHERE id = ?1", &st);
    uint64_t h = DG_BASIS, rows = 0;
    for (int i = 0; i < n; i++) {
        eng_bind_i64(st, 1, keys[i]);
        while (eng_step(st) == 1) {
            h = dg_mix(h, (uint64_t)eng_col_i64(st, 0));
            h = dg_mix(h, (uint64_t)eng_col_i64(st, 1));
            h = dg_mix(h, (uint64_t)eng_col_i64(st, 2));
            rows++;
        }
        eng_reset(st);
    }
    eng_fin(st);
    return dg_final(h, rows);
}

static uint64_t run_scan(Db db, const char *sql, int reps, bool unordered) {
    Stmt st;
    eng_prep(db, sql, &st);
    int nc = eng_col_count(st);
    uint64_t d0 = 0;
    for (int r = 0; r < reps; r++) {
        uint64_t h = unordered ? 0 : DG_BASIS;
        uint64_t rows = 0;
        while (eng_step(st) == 1) {
            uint64_t rh = dg_mix(DG_BASIS, (uint64_t)nc);
            for (int c = 0; c < nc; c++) rh = dg_mix(rh, (uint64_t)eng_col_i64(st, c));
            if (unordered) h += dg_fmix(rh);
            else h = dg_mix(h, rh);
            rows++;
        }
        uint64_t d = dg_final(h, rows);
        if (r == 0) d0 = d;
        else if (d != d0) die_msg("inconsistent digest across scan reps");
        eng_reset(st);
    }
    eng_fin(st);
    return d0;
}

static uint64_t table_checksum(Db db, const char *tbl) {
    char q[160];
    snprintf(q, sizeof(q), "SELECT COUNT(*), SUM(id), SUM(kind), SUM(score), SUM(val) FROM %s", tbl);
    Stmt st;
    eng_prep(db, q, &st);
    if (eng_step(st) != 1) die_msg("checksum expected row");
    uint64_t h = DG_BASIS;
    for (int c = 0; c < 5; c++) h = dg_mix(h, (uint64_t)eng_col_i64(st, c));
    if (eng_step(st) != 0) die_msg("checksum expected DONE");
    eng_fin(st);
    return dg_final(h, 5);
}

static void wal_setup(Db db, bool fresh, const char *sync, bool excl) {
    char q[64];
    if (fresh) {
        eng_exec(db, "PRAGMA page_size=4096");
        eng_exec(db, "PRAGMA journal_mode=WAL");
    }
    snprintf(q, sizeof(q), "PRAGMA synchronous=%s", sync);
    eng_exec(db, q);
    eng_exec(db, "PRAGMA wal_autocheckpoint=0");
    if (excl) eng_exec(db, "PRAGMA locking_mode=EXCLUSIVE");
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <fixture_dir> <work_dir> <workload> [cache_size]\n", argv[0]);
        return 2;
    }
    const char *fdir = argv[1];
    const char *wdir = argv[2];
    const char *wl = argv[3];
    if (argc >= 5) g_cache_size = strtoll(argv[4], NULL, 10);

    eng_init();
    uint64_t digest = 0;
    char fp[BP_MAX], wp[BP_MAX];

    if (strcmp(wl, "noop") == 0) {
        digest = 1;
    } else if (strcmp(wl, "mem_pk_scatter_1") == 0 || strcmp(wl, "mem_pk_adj_1") == 0 ||
               strcmp(wl, "mem_pk_scatter_3") == 0 || strcmp(wl, "prep_pk_1") == 0) {
        Db db;
        eng_open(":memory:", false, &db);
        populate_mem_items(db, 10000);
        if (strcmp(wl, "prep_pk_1") == 0) {
            const char *sql = "SELECT val FROM items WHERE id = ?1";
            for (int i = 0; i < 80000; i++) {
                Stmt s;
                eng_prep(db, sql, &s);
                eng_fin(s);
            }
            int64_t k = 42;
            digest = run_pk1(db, &k, 1);
        } else {
            const int N = 200000;
            int64_t *keys = malloc((size_t)N * sizeof(int64_t));
            if (!keys) abort();
            if (strcmp(wl, "mem_pk_adj_1") == 0) make_keys_adj(keys, N, 10000);
            else make_keys_scatter(keys, N, 10000, 101);
            digest = (strcmp(wl, "mem_pk_scatter_3") == 0) ? run_pk3(db, keys, N) : run_pk1(db, keys, N);
            free(keys);
        }
        eng_close(db);
    } else if (strcmp(wl, "img_pk_scatter_1") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_10k.db");
        FILE *f = fopen(fp, "rb");
        if (!f) die_msg("cannot open fix_10k.db");
        fseek(f, 0, SEEK_END);
        long flen = ftell(f);
        fseek(f, 0, SEEK_SET);
        size_t len = (size_t)flen;
        uint8_t *img = malloc(len);
        if (!img || fread(img, 1, len, f) != len) die_msg("read fix_10k.db failed");
        fclose(f);
        Db db;
        eng_open_image_ro(img, len, &db);
        const int N = 200000;
        int64_t *keys = malloc((size_t)N * sizeof(int64_t));
        make_keys_scatter(keys, N, 10000, 101);
        digest = run_pk1(db, keys, N);
        free(keys);
        eng_close(db);
        free(img);
    } else if (strcmp(wl, "del_ro_count") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_del.db");
        Db db; eng_open(fp, true, &db);
        digest = run_scan(db, "SELECT COUNT(*) FROM items", 5000, false);
        eng_close(db);
    } else if (strcmp(wl, "del_ro_sum") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_del.db");
        Db db; eng_open(fp, true, &db);
        digest = run_scan(db, "SELECT SUM(val) FROM items", 40, false);
        eng_close(db);
    } else if (strcmp(wl, "del_ro_filt_agg") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_del.db");
        Db db; eng_open(fp, true, &db);
        digest = run_scan(db, "SELECT COUNT(*), SUM(val) FROM items WHERE kind=3 AND score>50", 40, false);
        eng_close(db);
    } else if (strcmp(wl, "del_ro_group_by") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_del.db");
        Db db; eng_open(fp, true, &db);
        digest = run_scan(db, "SELECT kind, COUNT(*), SUM(val) FROM items GROUP BY kind", 10, true);
        eng_close(db);
    } else if (strcmp(wl, "top10") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_del.db");
        Db db; eng_open(fp, true, &db);
        digest = run_scan(db, "SELECT id, val FROM items WHERE kind=3 ORDER BY score DESC LIMIT 10", 30, false);
        eng_close(db);
    } else if (strcmp(wl, "order_by_10k") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_del.db");
        Db db; eng_open(fp, true, &db);
        digest = run_scan(db, "SELECT id, val FROM items WHERE id <= 10000 ORDER BY score", 30, false);
        eng_close(db);
    } else if (strcmp(wl, "in_subq_100k") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_del.db");
        Db db; eng_open(fp, true, &db);
        digest = run_scan(db, "SELECT COUNT(*) FROM items WHERE kind IN (SELECT k FROM keys)", 20, false);
        eng_close(db);
    } else if (strcmp(wl, "join_10k_1k") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_del.db");
        Db db; eng_open(fp, true, &db);
        digest = run_scan(db, "SELECT COUNT(*), SUM(a.val) FROM a JOIN b ON a.kind = b.k", 50, false);
        eng_close(db);
    } else if (strcmp(wl, "indexed_eq_100") == 0) {
        path_join(fp, sizeof(fp), fdir, "fix_100k_idx.db");
        Db db; eng_open(fp, true, &db);
        Stmt st; eng_prep(db, "SELECT id, val FROM items_idx WHERE kind = ?1", &st);
        const int N = 2000;
        uint64_t h = DG_BASIS;
        for (int i = 0; i < N; i++) {
            eng_bind_i64(st, 1, (i * 37) % 1000);
            uint64_t acc = 0, nr = 0;
            while (eng_step(st) == 1) {
                acc += dg_fmix(dg_mix(dg_mix(DG_BASIS, (uint64_t)eng_col_i64(st, 0)),
                                      (uint64_t)eng_col_i64(st, 1)));
                nr++;
            }
            h = dg_mix(dg_mix(h, acc), nr);
            eng_reset(st);
        }
        eng_fin(st);
        eng_close(db);
        digest = dg_final(h, N);
    } else if (strcmp(wl, "wal_ac_pk_scatter_1") == 0 || strcmp(wl, "wal_tx_pk_scatter_1") == 0 ||
               strcmp(wl, "wal_tx_range100_sum") == 0 || strcmp(wl, "wal_tx_range100_rows") == 0) {
        /* Prepared copy at <wdir>/wal_100k.db with 1 uncheckpointed WAL frame */
        path_join(wp, sizeof(wp), wdir, "wal_100k.db");
        Db db; eng_open(wp, false, &db);
        wal_setup(db, false, "NORMAL", false);
        const int NK = 200000;
        int64_t *keys = malloc((size_t)NK * sizeof(int64_t));
        make_keys_scatter(keys, NK, 100000, 202);
        if (strcmp(wl, "wal_ac_pk_scatter_1") == 0) {
            digest = run_pk1(db, keys, 40000);
        } else {
            eng_exec(db, "BEGIN");
            if (strcmp(wl, "wal_tx_pk_scatter_1") == 0) {
                digest = run_pk1(db, keys, 200000);
            } else if (strcmp(wl, "wal_tx_range100_sum") == 0) {
                Stmt st; eng_prep(db, "SELECT SUM(val) FROM items WHERE id BETWEEN ?1 AND ?2", &st);
                const int N = 20000;
                uint64_t h = DG_BASIS, rows = 0;
                for (int i = 0; i < N; i++) {
                    int64_t a = (keys[i] % 99000) + 1;
                    eng_bind_i64(st, 1, a); eng_bind_i64(st, 2, a + 99);
                    while (eng_step(st) == 1) { h = dg_mix(h, (uint64_t)eng_col_i64(st, 0)); rows++; }
                    eng_reset(st);
                }
                eng_fin(st);
                digest = dg_final(h, rows);
            } else {
                Stmt st; eng_prep(db, "SELECT id, val FROM items WHERE id BETWEEN ?1 AND ?2", &st);
                const int N = 5000;
                uint64_t h = DG_BASIS;
                for (int i = 0; i < N; i++) {
                    int64_t a = (keys[i] % 99000) + 1;
                    eng_bind_i64(st, 1, a); eng_bind_i64(st, 2, a + 99);
                    uint64_t acc = 0, nr = 0;
                    while (eng_step(st) == 1) {
                        acc += dg_fmix(dg_mix(dg_mix(DG_BASIS, (uint64_t)eng_col_i64(st, 0)),
                                              (uint64_t)eng_col_i64(st, 1)));
                        nr++;
                    }
                    h = dg_mix(dg_mix(h, acc), nr);
                    eng_reset(st);
                }
                eng_fin(st);
                digest = dg_final(h, N);
            }
            eng_exec(db, "COMMIT");
        }
        free(keys);
        eng_close(db);
    } else if (strcmp(wl, "mem_ins50k_app") == 0 || strcmp(wl, "mem_ins50k_rnd") == 0) {
        const int N = 50000;
        int64_t *perm = NULL;
        if (strcmp(wl, "mem_ins50k_rnd") == 0) {
            perm = malloc((size_t)N * sizeof(int64_t));
            make_perm(perm, N, 303);
        }
        Db db; eng_open(":memory:", false, &db);
        eng_exec(db, "CREATE TABLE w(id INTEGER PRIMARY KEY, kind INT, score INT, val INT)");
        Stmt st; eng_prep(db, "INSERT INTO w VALUES(?1, ?2, ?3, ?4)", &st);
        eng_exec(db, "BEGIN");
        for (int i = 0; i < N; i++) {
            int64_t id = perm ? perm[i] : (i + 1);
            eng_bind_i64(st, 1, id); eng_bind_i64(st, 2, id % 100);
            eng_bind_i64(st, 3, item_score(id)); eng_bind_i64(st, 4, item_val(id));
            if (eng_step(st) != 0) die_msg("expected DONE");
            eng_reset(st);
        }
        eng_exec(db, "COMMIT");
        eng_fin(st);
        digest = table_checksum(db, "w");
        eng_close(db);
        free(perm);
    } else if (strcmp(wl, "wal_ins50k_app") == 0 || strcmp(wl, "wal_ins50k_rnd") == 0) {
        const int N = 50000;
        int64_t *perm = NULL;
        if (strcmp(wl, "wal_ins50k_rnd") == 0) {
            perm = malloc((size_t)N * sizeof(int64_t));
            make_perm(perm, N, 303);
        }
        path_join(wp, sizeof(wp), wdir, "work_w.db");
        rm_db(wp);
        Db db; eng_open(wp, false, &db);
        wal_setup(db, true, "NORMAL", false);
        eng_exec(db, "CREATE TABLE w(id INTEGER PRIMARY KEY, kind INT, score INT, val INT)");
        Stmt st; eng_prep(db, "INSERT INTO w VALUES(?1, ?2, ?3, ?4)", &st);
        eng_exec(db, "BEGIN");
        for (int i = 0; i < N; i++) {
            int64_t id = perm ? perm[i] : (i + 1);
            eng_bind_i64(st, 1, id); eng_bind_i64(st, 2, id % 100);
            eng_bind_i64(st, 3, item_score(id)); eng_bind_i64(st, 4, item_val(id));
            if (eng_step(st) != 0) die_msg("expected DONE");
            eng_reset(st);
        }
        eng_exec(db, "COMMIT");
        eng_fin(st);
        digest = table_checksum(db, "w");
        eng_close(db);
        free(perm);
    } else if (strcmp(wl, "wal_upd10k_plain") == 0 || strcmp(wl, "wal_upd10k_add") == 0) {
        int64_t *perm = malloc(10000 * sizeof(int64_t));
        make_perm(perm, 10000, 303);
        path_join(wp, sizeof(wp), wdir, "work_w.db");
        Db db; eng_open(wp, false, &db);
        wal_setup(db, false, "NORMAL", false);
        bool add = (strcmp(wl, "wal_upd10k_add") == 0);
        Stmt st;
        eng_prep(db, add ? "UPDATE w SET val = val + 1 WHERE id = ?1"
                         : "UPDATE w SET val = ?2 WHERE id = ?1", &st);
        eng_exec(db, "BEGIN");
        for (int i = 0; i < 10000; i++) {
            eng_bind_i64(st, 1, perm[i]);
            if (!add) eng_bind_i64(st, 2, perm[i] * 7 + 3);
            if (eng_step(st) != 0) die_msg("expected DONE");
            eng_reset(st);
        }
        eng_exec(db, "COMMIT");
        eng_fin(st);
        digest = table_checksum(db, "w");
        eng_close(db);
        free(perm);
    } else if (strcmp(wl, "wal_del10k") == 0) {
        int64_t *perm = malloc(20000 * sizeof(int64_t));
        make_perm(perm, 20000, 404);
        path_join(wp, sizeof(wp), wdir, "work_w.db");
        Db db; eng_open(wp, false, &db);
        wal_setup(db, false, "NORMAL", false);
        Stmt st; eng_prep(db, "DELETE FROM w WHERE id = ?1", &st);
        eng_exec(db, "BEGIN");
        for (int i = 0; i < 10000; i++) {
            eng_bind_i64(st, 1, perm[i]);
            if (eng_step(st) != 0) die_msg("expected DONE");
            eng_reset(st);
        }
        eng_exec(db, "COMMIT");
        eng_fin(st);
        digest = table_checksum(db, "w");
        eng_close(db);
        free(perm);
    } else if (strcmp(wl, "wal_ac_ins1k") == 0 || strcmp(wl, "wal_ac_ins1k_sync_off") == 0 ||
               strcmp(wl, "wal_ac_ins1k_excl") == 0) {
        const char *sync = (strcmp(wl, "wal_ac_ins1k_sync_off") == 0) ? "OFF" : "NORMAL";
        bool excl = (strcmp(wl, "wal_ac_ins1k_excl") == 0);
        path_join(wp, sizeof(wp), wdir, "work_w.db");
        rm_db(wp);
        Db db; eng_open(wp, false, &db);
        wal_setup(db, true, sync, excl);
        eng_exec(db, "CREATE TABLE w(id INTEGER PRIMARY KEY, kind INT, score INT, val INT)");
        Stmt st; eng_prep(db, "INSERT INTO w VALUES(?1, ?2, ?3, ?4)", &st);
        for (int i = 1; i <= 1020; i++) {
            eng_bind_i64(st, 1, i); eng_bind_i64(st, 2, i % 100);
            eng_bind_i64(st, 3, item_score(i)); eng_bind_i64(st, 4, item_val(i));
            if (eng_step(st) != 0) die_msg("expected DONE");
            eng_reset(st);
        }
        eng_fin(st);
        digest = table_checksum(db, "w");
        eng_close(db);
    } else if (strcmp(wl, "vacuum_delete_40k") == 0) {
        path_join(wp, sizeof(wp), wdir, "work_w.db");
        Db db; eng_open(wp, false, &db);
        eng_exec(db, "PRAGMA synchronous=NORMAL");
        eng_exec(db, "VACUUM MAIN");
        digest = table_checksum(db, "v");
        eng_close(db);
    } else if (strcmp(wl, "create_index_50k") == 0) {
        path_join(wp, sizeof(wp), wdir, "work_w.db");
        Db db; eng_open(wp, false, &db);
        eng_exec(db, "PRAGMA synchronous=NORMAL");
        eng_exec(db, "CREATE INDEX idx_score ON items(score)");
        uint64_t h = table_checksum(db, "items");
        Stmt st;
        eng_prep(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_score'", &st);
        if (eng_step(st) != 1 || eng_col_i64(st, 0) != 1) die_msg("idx_score missing");
        eng_fin(st);
        eng_prep(db, "SELECT COUNT(*), SUM(id), SUM(score) FROM items WHERE score BETWEEN -2000 AND 2000", &st);
        if (eng_step(st) != 1) die_msg("idx range expected row");
        for (int c = 0; c < 3; c++) h = dg_mix(h, (uint64_t)eng_col_i64(st, c));
        eng_fin(st);
        digest = dg_final(h, 4);
        eng_close(db);
    } else if (strcmp(wl, "upd_20k_spilled") == 0) {
        path_join(wp, sizeof(wp), wdir, "work_w.db");
        Db db; eng_open(wp, false, &db);
        wal_setup(db, false, "NORMAL", false);
        eng_exec(db, "UPDATE w SET val = val + 7");
        digest = table_checksum(db, "w");
        eng_close(db);
    } else {
        fprintf(stderr, "unknown workload: %s\n", wl);
        return 2;
    }

    eng_fini();
    printf("workload=%s digest=%016" PRIx64 "\n", wl, digest);
    return 0;
}