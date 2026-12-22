#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "lz4.h"
#include "lz4frame.h"

static uint64_t fnv_bytes(uint64_t h, const uint8_t *p, size_t n) {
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

static void write_file(const char *path, const uint8_t *p, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(5); }
    if (n > 0 && fwrite(p, 1, n, f) != n) exit(5);
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: lz4-c MODE ITERS DUMP FILE...\n");
        return 1;
    }
    const char *mode = argv[1];
    int iters = atoi(argv[2]);
    const char *dump = argv[3];
    int nf = argc - 4;
    uint8_t **files = malloc(sizeof(uint8_t *) * (size_t)nf);
    size_t *lens = malloc(sizeof(size_t) * (size_t)nf);
    size_t raw_total = 0, max_in = 0;
    for (int i = 0; i < nf; i++) {
        files[i] = read_file(argv[4 + i], &lens[i]);
        raw_total += lens[i];
        if (lens[i] > max_in) max_in = lens[i];
    }

    if (strcmp(mode, "dump_c") == 0) {
        size_t cap = (size_t)LZ4_compressBound((int)max_in) + 65536;
        uint8_t *out = malloc(cap);
        LZ4F_preferences_t prefs = LZ4F_INIT_PREFERENCES;
        prefs.frameInfo.blockSizeID = LZ4F_max4MB;
        prefs.frameInfo.blockMode = LZ4F_blockIndependent;
        prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
        size_t fcap = LZ4F_compressFrameBound(max_in, &prefs);
        uint8_t *fout = malloc(fcap);
        LZ4F_cctx *cctx = NULL;
        LZ4F_createCompressionContext(&cctx, LZ4F_VERSION);
        for (int i = 0; i < nf; i++) {
            int w = LZ4_compress_default((const char *)files[i], (char *)out, (int)lens[i], (int)cap);
            if (w < 0) return 4;
            char fn[512];
            snprintf(fn, sizeof(fn), "%s/cb%d.lz4b", dump, i);
            write_file(fn, out, (size_t)w);
            prefs.frameInfo.contentSize = lens[i];
            size_t fw = LZ4F_compressFrame_usingCDict(cctx, fout, fcap, files[i], lens[i], NULL, &prefs);
            if (LZ4F_isError(fw)) return 4;
            snprintf(fn, sizeof(fn), "%s/cf%d.lz4", dump, i);
            write_file(fn, fout, fw);
        }
        return 0;
    }

    if (strcmp(mode, "gen_linked") == 0) {
        LZ4F_preferences_t prefs = LZ4F_INIT_PREFERENCES;
        prefs.frameInfo.blockSizeID = LZ4F_max64KB;
        prefs.frameInfo.blockMode = LZ4F_blockLinked;
        prefs.frameInfo.blockChecksumFlag = LZ4F_blockChecksumEnabled;
        prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
        size_t fcap = LZ4F_compressFrameBound(max_in, &prefs);
        uint8_t *fout = malloc(fcap);
        for (int i = 0; i < nf; i++) {
            prefs.frameInfo.contentSize = lens[i];
            size_t fw = LZ4F_compressFrame(fout, fcap, files[i], lens[i], &prefs);
            if (LZ4F_isError(fw)) return 4;
            char fn[512]; snprintf(fn, sizeof(fn), "%s/lnk%d.lz4", dump, i);
            write_file(fn, fout, fw);
        }
        fprintf(stderr, "gen_linked ok=%d\n", nf);
        return 0;
    }

    if (strcmp(mode, "bd_pre") == 0) {
        uint8_t **comp = malloc(sizeof(uint8_t *) * (size_t)nf);
        size_t *clens = malloc(sizeof(size_t) * (size_t)nf);
        for (int i = 0; i < nf; i++) {
            char fn[512]; snprintf(fn, sizeof(fn), "%s/cb%d.lz4b", dump, i);
            comp[i] = read_file(fn, &clens[i]);
        }
        uint8_t *dec = malloc(max_in + 64);
        memset(dec, 1, max_in);
        uint64_t digest = 14695981039346656037ULL;
        for (int it = 0; it < iters; it++) {
            for (int i = 0; i < nf; i++) {
                int w = LZ4_decompress_safe((const char *)comp[i], (char *)dec, (int)clens[i], (int)lens[i]);
                if (w != (int)lens[i]) return 6;
                if (it == 0) digest = fnv_bytes(digest, dec, (size_t)w);
            }
        }
        printf("ok in=%zu out=%zu fnv=%016llx\n", raw_total, raw_total, (unsigned long long)digest);
        return 0;
    }

    if (strcmp(mode, "fd_pre") == 0) {
        uint8_t **comp = malloc(sizeof(uint8_t *) * (size_t)nf);
        size_t *clens = malloc(sizeof(size_t) * (size_t)nf);
        for (int i = 0; i < nf; i++) {
            char fn[512]; snprintf(fn, sizeof(fn), "%s/cf%d.lz4", dump, i);
            comp[i] = read_file(fn, &clens[i]);
        }
        uint8_t *dec = malloc(max_in + 64);
        memset(dec, 1, max_in);
        LZ4F_dctx *dctx = NULL;
        LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION);
        uint64_t digest = 14695981039346656037ULL;
        for (int it = 0; it < iters; it++) {
            for (int i = 0; i < nf; i++) {
                size_t dst_sz = lens[i] + 64, src_sz = clens[i];
                size_t r = LZ4F_decompress(dctx, dec, &dst_sz, comp[i], &src_sz, NULL);
                if (LZ4F_isError(r) || r != 0 || dst_sz != lens[i] || src_sz != clens[i]) return 8;
                if (it == 0) digest = fnv_bytes(digest, dec, dst_sz);
            }
        }
        printf("ok in=%zu out=%zu fnv=%016llx\n", raw_total, raw_total, (unsigned long long)digest);
        return 0;
    }

    if (strcmp(mode, "bc") == 0) {
        size_t cap = (size_t)LZ4_compressBound((int)max_in) + 65536;
        uint8_t *out = malloc(cap);
        memset(out, 1, cap);
        LZ4_stream_t *st = LZ4_createStream();
        size_t out_total = 0;
        for (int it = 0; it < iters; it++) {
            out_total = 0;
            for (int i = 0; i < nf; i++) {
                LZ4_resetStream_fast(st);
                int w = LZ4_compress_fast_continue(st, (const char *)files[i], (char *)out, (int)lens[i], (int)cap, 1);
                if (w < 0) return 4;
                out_total += (size_t)w;
            }
        }
        fprintf(stderr, "mode=bc_c in=%zu out=%zu\n", raw_total, out_total);
        printf("ok in=%zu\n", raw_total);
        return 0;
    }

    if (strcmp(mode, "fc") == 0) {
        LZ4F_preferences_t prefs = LZ4F_INIT_PREFERENCES;
        prefs.frameInfo.blockSizeID = LZ4F_max4MB;
        prefs.frameInfo.blockMode = LZ4F_blockIndependent;
        prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
        size_t fcap = LZ4F_compressFrameBound(max_in, &prefs);
        uint8_t *fout = malloc(fcap);
        memset(fout, 1, fcap);
        LZ4F_cctx *cctx = NULL;
        LZ4F_createCompressionContext(&cctx, LZ4F_VERSION);
        size_t out_total = 0;
        for (int it = 0; it < iters; it++) {
            out_total = 0;
            for (int i = 0; i < nf; i++) {
                prefs.frameInfo.contentSize = lens[i];
                size_t w = LZ4F_compressFrame_usingCDict(cctx, fout, fcap, files[i], lens[i], NULL, &prefs);
                if (LZ4F_isError(w)) return 4;
                out_total += w;
            }
        }
        fprintf(stderr, "mode=fc_c in=%zu out=%zu\n", raw_total, out_total);
        printf("ok in=%zu\n", raw_total);
        return 0;
    }

    if (strcmp(mode, "verify_b") == 0) {
        uint8_t *dec = malloc(max_in + 64);
        int fails = 0;
        for (int i = 0; i < nf; i++) {
            char p[512]; snprintf(p, sizeof(p), "%s/b%d.lz4b", dump, i);
            size_t cl = 0; uint8_t *cb = read_file(p, &cl);
            int w = LZ4_decompress_safe((const char *)cb, (char *)dec, (int)cl, (int)lens[i]);
            if (w != (int)lens[i] || memcmp(dec, files[i], lens[i]) != 0) {
                fprintf(stderr, "FAIL block %d\n", i); fails++;
            }
            free(cb);
        }
        fprintf(stderr, "verify_b fails=%d/%d\n", fails, nf);
        return fails ? 1 : 0;
    }

    if (strcmp(mode, "verify_f") == 0) {
        LZ4F_dctx *dctx = NULL;
        LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION);
        uint8_t *dec = malloc(max_in + 64);
        int fails = 0;
        for (int i = 0; i < nf; i++) {
            char p[512]; snprintf(p, sizeof(p), "%s/f%d.lz4", dump, i);
            size_t cl = 0; uint8_t *cb = read_file(p, &cl);
            size_t dst_sz = lens[i] + 64, src_sz = cl;
            size_t r = LZ4F_decompress(dctx, dec, &dst_sz, cb, &src_sz, NULL);
            if (LZ4F_isError(r) || r != 0 || dst_sz != lens[i] || src_sz != cl || memcmp(dec, files[i], lens[i]) != 0) {
                fprintf(stderr, "FAIL frame %d\n", i); fails++;
                LZ4F_resetDecompressionContext(dctx);
            }
            free(cb);
        }
        fprintf(stderr, "verify_f fails=%d/%d\n", fails, nf);
        return fails ? 1 : 0;
    }
    return 1;
}