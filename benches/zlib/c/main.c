#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#ifdef USE_SYSTEM_ZLIB
#include <zlib.h>
#else
#include "libdeflate.h"
#endif

static uint64_t fnv1a_bytes(uint64_t h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)sz + 1);
    if (!buf) exit(2);
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) exit(2);
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: czlib MODE ITERS LEVEL DUMP_DIR FILE...\n");
        return 1;
    }
    const char *mode = argv[1];
    int iters = atoi(argv[2]);
    int level = atoi(argv[3]);
    const char *dump = argv[4];
    int nf = argc - 5;
    uint8_t **files = malloc(sizeof(uint8_t *) * nf);
    size_t *lens = malloc(sizeof(size_t) * nf);
    size_t raw_total = 0;
    for (int i = 0; i < nf; i++) {
        files[i] = read_file(argv[5 + i], &lens[i]);
        raw_total += lens[i];
    }
    size_t room = 67108864ULL;
    uint8_t *out = malloc(room);
    if (!out) return 2;
    memset(out, 1, room); // identical pre-faulting to Blood

    int is_zlib = (strcmp(mode, "zc") == 0 || strcmp(mode, "zd") == 0 || strcmp(mode, "vz") == 0);
    const char *ext = is_zlib ? "zz" : "def";
    int is_comp = (strcmp(mode, "zc") == 0 || strcmp(mode, "rc") == 0);
    int is_ver = (strcmp(mode, "vz") == 0 || strcmp(mode, "vr") == 0);

#ifndef USE_SYSTEM_ZLIB
    if (is_comp) {
        struct libdeflate_compressor *c = libdeflate_alloc_compressor(level);
        if (!c) return 3;
        size_t out_total = 0;
        for (int it = 0; it < iters; it++) {
            out_total = 0;
            for (int i = 0; i < nf; i++) {
                size_t w = is_zlib
                    ? libdeflate_zlib_compress(c, files[i], lens[i], out, room)
                    : libdeflate_deflate_compress(c, files[i], lens[i], out, room);
                if (w == 0) return 4;
                out_total += w;
                if (it == 0 && strcmp(dump, "-") != 0) {
                    char p[512]; snprintf(p, sizeof(p), "%s/in%d.%s", dump, i, ext);
                    FILE *f = fopen(p, "wb"); if (!f) return 5;
                    fwrite(out, 1, w, f); fclose(f);
                }
            }
        }
        libdeflate_free_compressor(c);
        fprintf(stderr, "mode=%s lvl=%d in=%zu out=%zu\n", mode, level, raw_total, out_total);
        printf("ok in=%zu\n", raw_total);
        return 0;
    }
    struct libdeflate_decompressor *d = libdeflate_alloc_decompressor();
    if (is_ver) {
        int fails = 0;
        for (int i = 0; i < nf; i++) {
            char p[512]; snprintf(p, sizeof(p), "%s/b%d.%s", dump, i, ext);
            size_t cl = 0, got = 0;
            uint8_t *cb = read_file(p, &cl);
            enum libdeflate_result r = is_zlib
                ? libdeflate_zlib_decompress(d, cb, cl, out, room, &got)
                : libdeflate_deflate_decompress(d, cb, cl, out, room, &got);
            if (r != LIBDEFLATE_SUCCESS || got != lens[i] || memcmp(out, files[i], lens[i]) != 0) {
                fprintf(stderr, "FAIL %s r=%d got=%zu want=%zu\n", p, (int)r, got, lens[i]);
                fails++;
            }
            free(cb);
        }
        libdeflate_free_decompressor(d);
        fprintf(stderr, "verify(%s) fails=%d/%d\n", ext, fails, nf);
        return fails ? 1 : 0;
    }
    uint8_t **comp = malloc(sizeof(uint8_t *) * nf);
    size_t *clens = malloc(sizeof(size_t) * nf);
    for (int i = 0; i < nf; i++) {
        char p[512]; snprintf(p, sizeof(p), "%s/in%d.%s", dump, i, ext);
        comp[i] = read_file(p, &clens[i]);
    }
    uint64_t digest = 14695981039346656037ULL;
    size_t out_total = 0;
    for (int it = 0; it < iters; it++) {
        out_total = 0;
        for (int i = 0; i < nf; i++) {
            size_t got = 0;
            enum libdeflate_result r = is_zlib
                ? libdeflate_zlib_decompress(d, comp[i], clens[i], out, room, &got)
                : libdeflate_deflate_decompress(d, comp[i], clens[i], out, room, &got);
            if (r != LIBDEFLATE_SUCCESS || got != lens[i]) return 6;
            out_total += got;
            if (it == 0) digest = fnv1a_bytes(digest, out, got);
        }
    }
    libdeflate_free_decompressor(d);
    printf("ok in=%zu out=%zu fnv=%016llx\n", raw_total, out_total, (unsigned long long)digest);
    return 0;
#else
    (void)is_ver;
    if (is_comp) {
        size_t out_total = 0;
        for (int it = 0; it < iters; it++) {
            out_total = 0;
            for (int i = 0; i < nf; i++) {
                uLongf dlen = (uLongf)room;
                z_stream st; memset(&st, 0, sizeof(st));
                if (deflateInit2(&st, level, Z_DEFLATED, is_zlib ? 15 : -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return 3;
                st.next_in = files[i]; st.avail_in = (uInt)lens[i];
                st.next_out = out; st.avail_out = (uInt)dlen;
                int r = deflate(&st, Z_FINISH);
                deflateEnd(&st);
                if (r != Z_STREAM_END) return 4;
                out_total += st.total_out;
            }
        }
        fprintf(stderr, "mode=%s_sysz lvl=%d in=%zu out=%zu\n", mode, level, raw_total, out_total);
        printf("ok in=%zu\n", raw_total);
        return 0;
    }
    uint8_t **comp = malloc(sizeof(uint8_t *) * nf);
    size_t *clens = malloc(sizeof(size_t *) * nf);
    for (int i = 0; i < nf; i++) {
        char p[512]; snprintf(p, sizeof(p), "%s/in%d.%s", dump, i, ext);
        comp[i] = read_file(p, &clens[i]);
    }
    uint64_t digest = 14695981039346656037ULL;
    size_t out_total = 0;
    for (int it = 0; it < iters; it++) {
        out_total = 0;
        for (int i = 0; i < nf; i++) {
            z_stream st; memset(&st, 0, sizeof(st));
            if (inflateInit2(&st, is_zlib ? 15 : -15) != Z_OK) return 3;
            st.next_in = comp[i]; st.avail_in = (uInt)clens[i];
            st.next_out = out; st.avail_out = (uInt)room;
            int r = inflate(&st, Z_FINISH);
            inflateEnd(&st);
            if (r != Z_STREAM_END || st.total_out != lens[i]) return 6;
            out_total += st.total_out;
            if (it == 0) digest = fnv1a_bytes(digest, out, st.total_out);
        }
    }
    printf("ok in=%zu out=%zu fnv=%016llx\n", raw_total, out_total, (unsigned long long)digest);
    return 0;
#endif
}