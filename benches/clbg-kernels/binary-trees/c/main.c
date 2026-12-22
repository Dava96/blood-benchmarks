#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct Node {
    struct Node *left;
    struct Node *right;
} Node;

static Node *bottom_up_tree(uint64_t depth) {
    Node *node = (Node *)malloc(sizeof(Node));
    if (!node) exit(1);
    if (depth > 0) {
        node->left = bottom_up_tree(depth - 1);
        node->right = bottom_up_tree(depth - 1);
    } else {
        node->left = NULL;
        node->right = NULL;
    }
    return node;
}

static uint64_t item_check(const Node *node) {
    if (node->left == NULL) return 1;
    return 1 + item_check(node->left) + item_check(node->right);
}

static void delete_tree(Node *node) {
    if (node->left != NULL) {
        delete_tree(node->left);
        delete_tree(node->right);
    }
    free(node);
}

int main(int argc, char **argv) {
    uint64_t n = (argc > 1) ? strtoull(argv[1], NULL, 10) : 16ULL;
    uint64_t min_depth = 4;
    uint64_t max_depth = (min_depth + 2 > n) ? (min_depth + 2) : n;
    uint64_t stretch_depth = max_depth + 1;

    Node *stretch = bottom_up_tree(stretch_depth);
    printf("stretch tree of depth %llu\t check: %llu\n",
           (unsigned long long)stretch_depth, (unsigned long long)item_check(stretch));
    delete_tree(stretch);

    Node *long_lived = bottom_up_tree(max_depth);

    for (uint64_t depth = min_depth; depth <= max_depth; depth += 2) {
        uint64_t iterations = 1ULL << (max_depth - depth + min_depth);
        uint64_t check = 0;
        for (uint64_t i = 0; i < iterations; i++) {
            Node *t = bottom_up_tree(depth);
            check += item_check(t);
            delete_tree(t);
        }
        printf("%llu\t trees of depth %llu\t check: %llu\n",
               (unsigned long long)iterations, (unsigned long long)depth, (unsigned long long)check);
    }

    printf("long lived tree of depth %llu\t check: %llu\n",
           (unsigned long long)max_depth, (unsigned long long)item_check(long_lived));
    delete_tree(long_lived);
    return 0;
}