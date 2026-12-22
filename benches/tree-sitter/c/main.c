#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tree_sitter/api.h>

#if defined(TS_ALLOC_MIMALLOC)
#  include <mimalloc.h>
static inline void ts_alloc_init(void) {
    ts_set_allocator(mi_malloc, mi_calloc, mi_realloc, mi_free);
}
static inline void ts_alloc_free(void *p) { mi_free(p); }
static inline void ts_alloc_destroy(void) {}
#elif defined(TS_ALLOC_BUMP)
#  include "arena.h"
static inline void ts_alloc_init(void) {
    ts_set_allocator(bump_malloc, bump_calloc, bump_realloc, bump_free);
}
static inline void ts_alloc_free(void *p) { bump_free(p); }
static inline void ts_alloc_reset(void) { bump_reset(); }
static inline void ts_alloc_destroy(void) { bump_destroy(); }
#else
static inline void ts_alloc_init(void) {}
static inline void ts_alloc_free(void *p) { free(p); }
static inline void ts_alloc_destroy(void) {}
#endif

const TSLanguage *tree_sitter_json(void);

static char *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "error: cannot open %s\n", path);
        exit(1);
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); exit(1); }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); exit(1); }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); exit(1); }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); exit(1); }
    size_t n = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    buf[n] = '\0';
    *out_len = n;
    return buf;
}

static uint64_t count_nodes_named(TSNode root, uint64_t *out_total) {
    TSTreeCursor cur = ts_tree_cursor_new(root);
    uint64_t total = 0;
    uint64_t named = 0;
    bool visited_children = false;
    for (;;) {
        if (!visited_children) {
            TSNode n = ts_tree_cursor_current_node(&cur);
            total++;
            if (ts_node_is_named(n)) named++;
            if (ts_tree_cursor_goto_first_child(&cur)) {
                continue;
            }
        }
        if (ts_tree_cursor_goto_next_sibling(&cur)) {
            visited_children = false;
        } else if (ts_tree_cursor_goto_parent(&cur)) {
            visited_children = true;
        } else {
            break;
        }
    }
    ts_tree_cursor_delete(&cur);
    *out_total = total;
    return named;
}

static void print_points(TSNode root) {
    TSTreeCursor cur = ts_tree_cursor_new(root);
    bool visited_children = false;
    for (;;) {
        if (!visited_children) {
            TSNode n = ts_tree_cursor_current_node(&cur);
            if (ts_node_is_named(n)) {
                TSPoint sp = ts_node_start_point(n);
                TSPoint ep = ts_node_end_point(n);
                printf("%s %u:%u-%u:%u\n", ts_node_type(n), sp.row, sp.column, ep.row, ep.column);
            }
            if (ts_tree_cursor_goto_first_child(&cur)) {
                continue;
            }
        }
        if (ts_tree_cursor_goto_next_sibling(&cur)) {
            visited_children = false;
        } else if (ts_tree_cursor_goto_parent(&cur)) {
            visited_children = true;
        } else {
            break;
        }
    }
    ts_tree_cursor_delete(&cur);
}

static TSPoint point_for_offset(const char *buf, size_t len, size_t offset) {
    uint32_t row = 0, col = 0;
    if (offset > len) offset = len;
    for (size_t i = 0; i < offset; i++) {
        if (buf[i] == '\n') {
            row++;
            col = 0;
        } else {
            col++;
        }
    }
    return (TSPoint){row, col};
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: ts_bench <sexp|stats|points|fresh|inc|edit-sexp|edit-points> <grammar> <file> [args...]\n");
        return 2;
    }
    const char *mode = argv[1];
    (void)argv[2]; // grammar path (C links tree_sitter_json directly)
    const char *file = argv[3];

    ts_alloc_init();
    TSParser *parser = ts_parser_new();
    if (!ts_parser_set_language(parser, tree_sitter_json())) {
        fprintf(stderr, "error: failed to set language\n");
        return 1;
    }

    size_t len = 0;
    char *src = read_file(file, &len);

    if (strcmp(mode, "sexp") == 0) {
        TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)len);
        TSNode root = ts_tree_root_node(tree);
        char *s = ts_node_string(root);
        fwrite(s, 1, strlen(s), stdout);
        fputc('\n', stdout);
        ts_alloc_free(s);
        ts_tree_delete(tree);
    } else if (strcmp(mode, "stats") == 0) {
        TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)len);
        TSNode root = ts_tree_root_node(tree);
        uint64_t total = 0;
        uint64_t named = count_nodes_named(root, &total);
        printf("root=%s start=%u end=%u visible=%llu named=%llu has_error=%d\n",
               ts_node_type(root),
               ts_node_start_byte(root),
               ts_node_end_byte(root),
               (unsigned long long)total,
               (unsigned long long)named,
               ts_node_has_error(root) ? 1 : 0);
        ts_tree_delete(tree);
    } else if (strcmp(mode, "points") == 0) {
        TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)len);
        print_points(ts_tree_root_node(tree));
        ts_tree_delete(tree);
    } else if (strcmp(mode, "fresh") == 0) {
        if (argc < 5) return 2;
        uint64_t iters = strtoull(argv[4], NULL, 10);
        uint64_t checksum = 0;
        uint32_t rstart = 0, rend = 0;
        int herr = 0;
        const char *rtype = "";
#if defined(TS_ALLOC_BUMP)
        ts_parser_delete(parser);
        parser = NULL;
        ts_alloc_reset();
        for (uint64_t i = 0; i < iters; i++) {
            TSParser *p = ts_parser_new();
            if (!ts_parser_set_language(p, tree_sitter_json())) {
                fprintf(stderr, "error: failed to set language\n");
                ts_parser_delete(p);
                free(src);
                ts_alloc_destroy();
                return 1;
            }
            TSTree *tree = ts_parser_parse_string(p, NULL, src, (uint32_t)len);
            TSNode root = ts_tree_root_node(tree);
            rstart = ts_node_start_byte(root);
            rend = ts_node_end_byte(root);
            herr = ts_node_has_error(root) ? 1 : 0;
            rtype = ts_node_type(root);
            checksum += (uint64_t)rend + (uint64_t)ts_node_child_count(root) + (uint64_t)herr;
            ts_tree_delete(tree);
            ts_parser_delete(p);
            ts_alloc_reset();
        }
#else
        for (uint64_t i = 0; i < iters; i++) {
            TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)len);
            TSNode root = ts_tree_root_node(tree);
            rstart = ts_node_start_byte(root);
            rend = ts_node_end_byte(root);
            herr = ts_node_has_error(root) ? 1 : 0;
            rtype = ts_node_type(root);
            checksum += (uint64_t)rend + (uint64_t)ts_node_child_count(root) + (uint64_t)herr;
            ts_tree_delete(tree);
        }
#endif
        printf("fresh iters=%llu root=%s start=%u end=%u has_error=%d checksum=%llu\n",
               (unsigned long long)iters, rtype, rstart, rend, herr, (unsigned long long)checksum);
    } else if (strcmp(mode, "inc") == 0) {
        if (argc < 8) return 2;
        uint64_t iters = strtoull(argv[4], NULL, 10);
        uint32_t offset = (uint32_t)strtoul(argv[5], NULL, 10);
        char ba = argv[6][0];
        char bb = argv[7][0];
        if (offset >= len) {
            fprintf(stderr, "error: offset out of bounds\n");
            return 2;
        }
        TSPoint sp = point_for_offset(src, len, offset);
        TSPoint ep = (TSPoint){sp.row, sp.column + 1};
        src[offset] = ba;
        TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)len);
        uint64_t checksum = 0;
        uint32_t rstart = 0, rend = 0;
        int herr = 0;
        const char *rtype = "";
        for (uint64_t i = 0; i < iters; i++) {
            src[offset] = (i & 1) == 0 ? bb : ba;
            TSInputEdit edit = {
                .start_byte = offset,
                .old_end_byte = offset + 1,
                .new_end_byte = offset + 1,
                .start_point = sp,
                .old_end_point = ep,
                .new_end_point = ep,
            };
            ts_tree_edit(tree, &edit);
            TSTree *next = ts_parser_parse_string(parser, tree, src, (uint32_t)len);
            ts_tree_delete(tree);
            tree = next;
            TSNode root = ts_tree_root_node(tree);
            rstart = ts_node_start_byte(root);
            rend = ts_node_end_byte(root);
            herr = ts_node_has_error(root) ? 1 : 0;
            rtype = ts_node_type(root);
            checksum += (uint64_t)rend + (uint64_t)ts_node_child_count(root) + (uint64_t)herr;
        }
        printf("inc iters=%llu root=%s start=%u end=%u has_error=%d checksum=%llu\n",
               (unsigned long long)iters, rtype, rstart, rend, herr, (unsigned long long)checksum);
        ts_tree_delete(tree);
    } else if (strcmp(mode, "edit-sexp") == 0 || strcmp(mode, "edit-points") == 0) {
        if (argc < 8) return 2;
        uint32_t start = (uint32_t)strtoul(argv[4], NULL, 10);
        uint32_t old_end = (uint32_t)strtoul(argv[5], NULL, 10);
        uint32_t new_end = (uint32_t)strtoul(argv[6], NULL, 10);
        size_t new_len = 0;
        char *new_src = read_file(argv[7], &new_len);
        TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)len);
        TSInputEdit edit = {
            .start_byte = start,
            .old_end_byte = old_end,
            .new_end_byte = new_end,
            .start_point = point_for_offset(src, len, start),
            .old_end_point = point_for_offset(src, len, old_end),
            .new_end_point = point_for_offset(new_src, new_len, new_end),
        };
        ts_tree_edit(tree, &edit);
        TSTree *next = ts_parser_parse_string(parser, tree, new_src, (uint32_t)new_len);
        ts_tree_delete(tree);
        TSNode root = ts_tree_root_node(next);
        if (strcmp(mode, "edit-sexp") == 0) {
            char *s = ts_node_string(root);
            fwrite(s, 1, strlen(s), stdout);
            fputc('\n', stdout);
            ts_alloc_free(s);
        } else {
            print_points(root);
        }
        ts_tree_delete(next);
        free(new_src);
    } else {
        fprintf(stderr, "unknown mode: %s\n", mode);
        return 2;
    }

    free(src);
    if (parser) ts_parser_delete(parser);
    ts_alloc_destroy();
    return 0;
}