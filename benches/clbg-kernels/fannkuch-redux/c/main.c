#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int64_t checksum;
    int64_t max_flips;
} Outcome;

static Outcome fannkuch(uint64_t n) {
    Outcome zero = {0, 0};
    if (n == 0) return zero;
    uint64_t *perm = (uint64_t *)calloc(n, sizeof(uint64_t));
    uint64_t *perm1 = (uint64_t *)calloc(n, sizeof(uint64_t));
    uint64_t *count = (uint64_t *)calloc(n, sizeof(uint64_t));
    if (!perm || !perm1 || !count) exit(1);
    for (uint64_t i = 0; i < n; i++) perm1[i] = i;

    int64_t max_flips = 0;
    uint64_t perm_count = 0;
    int64_t checksum = 0;
    uint64_t r = n;

    for (;;) {
        while (r != 1) {
            count[r - 1] = r;
            r--;
        }
        for (uint64_t i = 0; i < n; i++) perm[i] = perm1[i];
        int64_t flips = 0;
        for (;;) {
            uint64_t k = perm[0];
            if (k == 0) break;
            uint64_t k2 = (k + 1) >> 1;
            for (uint64_t i = 0; i < k2; i++) {
                uint64_t tmp = perm[i];
                perm[i] = perm[k - i];
                perm[k - i] = tmp;
            }
            flips++;
        }
        if (flips > max_flips) max_flips = flips;
        if ((perm_count & 1) == 0) checksum += flips;
        else checksum -= flips;

        for (;;) {
            if (r == n) {
                free(perm);
                free(perm1);
                free(count);
                Outcome out = {checksum, max_flips};
                return out;
            }
            uint64_t perm0 = perm1[0];
            uint64_t i = 0;
            while (i < r) {
                uint64_t j = i + 1;
                perm1[i] = perm1[j];
                i = j;
            }
            perm1[r] = perm0;
            count[r]--;
            if (count[r] > 0) break;
            r++;
        }
        perm_count++;
    }
}

int main(int argc, char **argv) {
    uint64_t n = (argc > 1) ? strtoull(argv[1], NULL, 10) : 10ULL;
    Outcome res = fannkuch(n);
    printf("%lld\nPfannkuchen(%llu) = %lld\n",
           (long long)res.checksum, (unsigned long long)n, (long long)res.max_flips);
    return 0;
}