#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "md4c-html.h"

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int oom;
} Buf;

static void append_cb(const MD_CHAR *chunk, MD_SIZE size, void *ud) {
    Buf *b = (Buf *)ud;
    if (b->oom || size == 0) return;
    size_t n = (size_t)size;
    if (n > b->cap - b->len) {
        size_t need = b->len + n;
        size_t next = b->cap ? b->cap : 64;
        while (next < need) {
            if (next > ((size_t)-1) / 2) { next = need; break; }
            next *= 2;
        }
        char *p = (char *)realloc(b->data, next);
        if (!p) { b->oom = 1; return; }
        b->data = p;
        b->cap = next;
    }
    memcpy(b->data + b->len, chunk, n);
    b->len += n;
}

static int write_all(int fd, const char *p, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: md_md4c <commonmark|gfm> <file>\n");
        return 2;
    }
    unsigned pflags = 0;
    if (strcmp(argv[1], "commonmark") == 0) {
        pflags = MD_DIALECT_COMMONMARK;
    } else if (strcmp(argv[1], "gfm") == 0) {
        /* Match pkg/md Options.gfm(): tables, strikethrough, tasklists, extended autolinks.
           Exclude MD_FLAG_ADMONITIONS and MD_FLAG_FOOTNOTES added to MD_DIALECT_GITHUB in v0.6.0.
           Note: md4c has no GFM tagfilter flag. */
        pflags = MD_FLAG_PERMISSIVEAUTOLINKS
               | MD_FLAG_TABLES
               | MD_FLAG_STRIKETHROUGH
               | MD_FLAG_TASKLISTS;
    } else {
        fprintf(stderr, "usage: md_md4c <commonmark|gfm> <file>\n");
        return 2;
    }

    int fd = open(argv[2], O_RDONLY);
    if (fd < 0) { perror(argv[2]); return 1; }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "md_md4c: %s: not a regular file\n", argv[2]);
        close(fd);
        return 1;
    }
    size_t sz = (size_t)st.st_size;
    char *in_buf = (char *)malloc(sz ? sz : 1);
    if (!in_buf) { fprintf(stderr, "md_md4c: oom\n"); close(fd); return 1; }
    size_t got = 0;
    while (got < sz) {
        ssize_t r = read(fd, in_buf + got, sz - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror(argv[2]); free(in_buf); close(fd); return 1;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);

    size_t init_cap = got + (got >> 1) + 64;
    Buf out = { (char *)malloc(init_cap), 0, init_cap, 0 };
    if (!out.data) { fprintf(stderr, "md_md4c: oom\n"); free(in_buf); return 1; }

    unsigned rflags = MD_HTML_FLAG_XHTML | MD_HTML_FLAG_SKIP_UTF8_BOM;
    int rc = md_html(in_buf, (MD_SIZE)got, append_cb, &out, pflags, rflags);
    if (rc != 0 || out.oom) {
        fprintf(stderr, "md_md4c: render failed (rc=%d oom=%d)\n", rc, out.oom);
        free(out.data); free(in_buf); return 1;
    }
    if (write_all(STDOUT_FILENO, out.data, out.len) != 0) {
        perror("stdout"); free(out.data); free(in_buf); return 1;
    }
    free(out.data);
    free(in_buf);
    return 0;
}
