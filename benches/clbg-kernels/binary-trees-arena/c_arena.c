/* Matched flat-arena C rival for CLBG `binary-trees` (idiomatic-safe comparison).
 *
 * Uses the exact same 8-byte `Node { uint32_t left; uint32_t right; }` layout,
 * `NONE = 0xFFFFFFFFu` leaf sentinel, 1 `malloc` allocation of `2^(depth+1)-1`
 * nodes per tree (no leaf elision), post-order recursive build, recursive
 * `item_check`, and 1 `free` per tree as `main.blood`.
 */
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define NONE 0xFFFFFFFFu
#define MIN_DEPTH 4ULL
#define DEFAULT_N 16ULL
#define MAX_N 30ULL

typedef struct {
    uint32_t left;
    uint32_t right;
} Node;

_Static_assert(sizeof(Node) == 8, "Node must be 8 bytes");
_Static_assert(_Alignof(Node) == 4, "Node alignment must be 4 bytes");

typedef struct {
    Node *nodes;
    size_t len;
    size_t cap;
} Arena;

static uint32_t build_node(Arena *a, uint64_t depth) {
    if (depth == 0) {
        uint32_t idx = (uint32_t)a->len++;
        a->nodes[idx].left = NONE;
        a->nodes[idx].right = NONE;
        return idx;
    }
    uint64_t d = depth - 1;
    uint32_t left = build_node(a, d);
    uint32_t right = build_node(a, d);
    uint32_t idx = (uint32_t)a->len++;
    a->nodes[idx].left = left;
    a->nodes[idx].right = right;
    return idx;
}

static Arena bottom_up_tree(uint64_t depth, uint32_t *out_root) {
    size_t count = (size_t)((1ULL << (depth + 1)) - 1ULL);
    Node *nodes = (Node *)malloc(count * sizeof(Node));
    if (!nodes) {
        fprintf(stderr, "error: out of memory allocating %zu nodes\n", count);
        exit(1);
    }
    Arena a = { nodes, 0, count };
    *out_root = build_node(&a, depth);
    return a;
}

static uint64_t item_check(const Node *nodes, uint32_t idx) {
    if (nodes[idx].left == NONE) return 1;
    return 1 + item_check(nodes, nodes[idx].left) + item_check(nodes, nodes[idx].right);
}

static int parse_u64_strict(const char *s, uint64_t *out) {
    if (!s || s[0] < '0' || s[0] > '9') return 0;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0') return 0;
    *out = (uint64_t)v;
    return 1;
}

int main(int argc, char **argv) {
    uint64_t n = DEFAULT_N;
    if (argc > 1) {
        if (!parse_u64_strict(argv[1], &n)) {
            fprintf(stderr, "error: invalid N: %s\n", argv[1]);
            return 2;
        }
        if (n > MAX_N) {
            fprintf(stderr, "error: N out of range (max 30): %llu\n", (unsigned long long)n);
            return 2;
        }
    }

    uint64_t min_depth = MIN_DEPTH;
    uint64_t max_depth = (min_depth + 2 > n) ? (min_depth + 2) : n;
    uint64_t stretch_depth = max_depth + 1;

    uint32_t stretch_root = 0;
    Arena stretch = bottom_up_tree(stretch_depth, &stretch_root);
    printf("stretch tree of depth %llu\t check: %llu\n",
           (unsigned long long)stretch_depth,
           (unsigned long long)item_check(stretch.nodes, stretch_root));
    free(stretch.nodes);

    uint32_t long_root = 0;
    Arena long_lived = bottom_up_tree(max_depth, &long_root);

    for (uint64_t depth = min_depth; depth <= max_depth; depth += 2) {
        uint64_t iterations = 1ULL << (max_depth - depth + min_depth);
        uint64_t check = 0;
        for (uint64_t i = 0; i < iterations; i++) {
            uint32_t root = 0;
            Arena t = bottom_up_tree(depth, &root);
            check += item_check(t.nodes, root);
            free(t.nodes);
        }
        printf("%llu\t trees of depth %llu\t check: %llu\n",
               (unsigned long long)iterations,
               (unsigned long long)depth,
               (unsigned long long)check);
    }

    printf("long lived tree of depth %llu\t check: %llu\n",
           (unsigned long long)max_depth,
           (unsigned long long)item_check(long_lived.nodes, long_root));
    free(long_lived.nodes);
    return 0;
}
