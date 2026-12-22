#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_valid_utf8(const uint8_t *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c < 0x80) { i++; continue; }
        if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= n || (s[i + 1] & 0xC0) != 0x80 || c < 0xC2) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= n || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80) return false;
            if (c == 0xE0 && s[i + 1] < 0xA0) return false;
            if (c == 0xED && s[i + 1] >= 0xA0) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= n || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80) return false;
            if (c == 0xF0 && s[i + 1] < 0x90) return false;
            if (c > 0xF4 || (c == 0xF4 && s[i + 1] >= 0x90)) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

static size_t next_utf8(const uint8_t *s, size_t n, size_t i) {
    if (i >= n) return n + 1;
    i++;
    while (i < n && (s[i] & 0xC0) == 0x80) i++;
    return i;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: regex-bench-pcre2 <mode> <pattern> <file> [iters]\n");
        return 2;
    }
    const char *mode = argv[1];
    const char *pat = argv[2];
    const char *path = argv[3];
    uint64_t iters = (argc >= 5) ? strtoull(argv[4], NULL, 10) : 1;

    FILE *f = fopen(path, "rb");
    if (!f) { perror("fopen"); return 2; }
    if (fseek(f, 0, SEEK_END) != 0) { perror("fseek"); return 2; }
    long sz = ftell(f);
    if (sz < 0) { perror("ftell"); return 2; }
    if (fseek(f, 0, SEEK_SET) != 0) { perror("fseek"); return 2; }
    uint8_t *buf = malloc((size_t)sz + 1);
    if (!buf) { fprintf(stderr, "oom\n"); return 2; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) { perror("fread"); return 2; }
    fclose(f);
    buf[sz] = 0;
    size_t len = (size_t)sz;
    if (!is_valid_utf8(buf, len)) { fprintf(stderr, "utf8 error\n"); return 2; }

    bool use_jit = (strncmp(mode, "jit_", 4) == 0);
    const char *submode = use_jit ? mode + 4 : mode;
    bool bytes_mode = (strncmp(submode, "bytes_", 6) == 0);
    bool is_match = (strcmp(submode, "is_match") == 0 || strcmp(submode, "bytes_is_match") == 0);

    uint32_t copts = bytes_mode ? 0u : (PCRE2_UTF | PCRE2_UCP);
    int errcode = 0;
    PCRE2_SIZE erroff = 0;
    pcre2_code *re = pcre2_compile((PCRE2_SPTR)pat, PCRE2_ZERO_TERMINATED, copts, &errcode, &erroff, NULL);
    if (!re) {
        PCRE2_UCHAR msg[256];
        pcre2_get_error_message(errcode, msg, sizeof(msg));
        fprintf(stderr, "pcre2 compile error at %zu: %s\n", (size_t)erroff, (char *)msg);
        return 2;
    }
    if (use_jit) {
        int jrc = pcre2_jit_compile(re, PCRE2_JIT_COMPLETE);
        if (jrc != 0) {
            fprintf(stderr, "pcre2 jit compile failed: %d\n", jrc);
            return 2;
        }
    }
    pcre2_match_data *md = pcre2_match_data_create_from_pattern(re, NULL);
    pcre2_match_context *mctx = pcre2_match_context_create(NULL);
    pcre2_jit_stack *jstack = NULL;
    if (use_jit) {
        jstack = pcre2_jit_stack_create(32 * 1024, 1024 * 1024, NULL);
        pcre2_jit_stack_assign(mctx, NULL, jstack);
    }
    uint32_t newline = 0;
    pcre2_pattern_info(re, PCRE2_INFO_NEWLINE, &newline);
    bool crlf_is_newline = (newline == PCRE2_NEWLINE_ANY ||
                            newline == PCRE2_NEWLINE_CRLF ||
                            newline == PCRE2_NEWLINE_ANYCRLF);
    uint32_t mopts_base = PCRE2_NO_UTF_CHECK;

    uint64_t total_count = 0, total_lo = 0, total_hi = 0;
    for (uint64_t it = 0; it < iters; it++) {
        if (is_match) {
            int rc = use_jit
                ? pcre2_jit_match(re, buf, len, 0, mopts_base, md, mctx)
                : pcre2_match(re, buf, len, 0, mopts_base, md, mctx);
            if (rc >= 0) total_count++;
            else if (rc != PCRE2_ERROR_NOMATCH) { fprintf(stderr, "pcre2 error %d\n", rc); return 3; }
        } else {
            /* Standard PCRE2 pcre2demo.c global matching loop: only retry with
             * PCRE2_NOTEMPTY_ATSTART | PCRE2_ANCHORED after an empty match
             * (ov[0] == ov[1]). Use pcre2_match for the anchored retry because
             * pcre2_jit_match rejects PCRE2_ANCHORED on unanchored patterns. */
            int rc = use_jit
                ? pcre2_jit_match(re, buf, len, 0, mopts_base, md, mctx)
                : pcre2_match(re, buf, len, 0, mopts_base, md, mctx);
            if (rc == PCRE2_ERROR_NOMATCH) continue;
            if (rc < 0) { fprintf(stderr, "pcre2 error %d\n", rc); return 3; }
            for (;;) {
                PCRE2_SIZE *ov = pcre2_get_ovector_pointer(md);
                total_count++;
                total_lo += (uint64_t)ov[0];
                total_hi += (uint64_t)ov[1];
                size_t start_offset = ov[1];
                if (ov[0] == ov[1]) {
                    if (start_offset >= len) break;
                    uint32_t retry_opts = mopts_base | PCRE2_NOTEMPTY_ATSTART | PCRE2_ANCHORED;
                    rc = pcre2_match(re, buf, len, start_offset, retry_opts, md, mctx);
                    if (rc == PCRE2_ERROR_NOMATCH) {
                        if (crlf_is_newline && start_offset + 1 < len &&
                            buf[start_offset] == '\r' && buf[start_offset + 1] == '\n') {
                            start_offset += 2;
                        } else if (bytes_mode) {
                            start_offset += 1;
                        } else {
                            start_offset = next_utf8(buf, len, start_offset);
                        }
                        if (start_offset > len) break;
                        rc = use_jit
                            ? pcre2_jit_match(re, buf, len, start_offset, mopts_base, md, mctx)
                            : pcre2_match(re, buf, len, start_offset, mopts_base, md, mctx);
                    }
                } else {
                    rc = use_jit
                        ? pcre2_jit_match(re, buf, len, start_offset, mopts_base, md, mctx)
                        : pcre2_match(re, buf, len, start_offset, mopts_base, md, mctx);
                }
                if (rc == PCRE2_ERROR_NOMATCH) break;
                if (rc < 0) { fprintf(stderr, "pcre2 error %d\n", rc); return 3; }
            }
        }
    }
    printf("%llu %llu %llu\n", (unsigned long long)total_count, (unsigned long long)total_lo, (unsigned long long)total_hi);
    if (jstack) pcre2_jit_stack_free(jstack);
    pcre2_match_context_free(mctx);
    pcre2_match_data_free(md);
    pcre2_code_free(re);
    free(buf);
    return 0;
}
