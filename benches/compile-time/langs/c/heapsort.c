#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
static void sift_down(uint64_t *a, size_t start, size_t end) {
    size_t root = start;
    while (root * 2 + 1 <= end) {
        size_t child = root * 2 + 1;
        size_t sw = root;
        if (a[sw] < a[child]) sw = child;
        if (child + 1 <= end && a[sw] < a[child + 1]) sw = child + 1;
        if (sw == root) return;
        uint64_t tmp = a[root]; a[root] = a[sw]; a[sw] = tmp;
        root = sw;
    }
}
int main(void) {
    const size_t N = 500000;
    uint64_t *a = malloc(N * sizeof(uint64_t));
    if (!a) return 1;
    uint64_t s = 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < N; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        a[i] = s;
    }
    for (size_t i = N / 2; i > 0; i--) sift_down(a, i - 1, N - 1);
    for (size_t end = N - 1; end > 0; end--) {
        uint64_t tmp = a[end]; a[end] = a[0]; a[0] = tmp;
        sift_down(a, 0, end - 1);
    }
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < N; i++) { h ^= a[i]; h *= 1099511628211ULL; }
    printf("%llu\n", (unsigned long long)h);
    free(a);
    return 0;
}