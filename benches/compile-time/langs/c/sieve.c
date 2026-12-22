#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
int main(void) {
    const size_t N = 10000000;
    uint8_t *is_comp = calloc(N + 1, 1);
    if (!is_comp) return 1;
    for (size_t i = 2; i * i <= N; i++) {
        if (!is_comp[i]) {
            for (size_t j = i * i; j <= N; j += i) is_comp[j] = 1;
        }
    }
    uint64_t count = 0, sum = 0;
    for (size_t i = 2; i <= N; i++) {
        if (!is_comp[i]) { count++; sum += i; }
    }
    printf("%llu %llu\n", (unsigned long long)count, (unsigned long long)sum);
    free(is_comp);
    return 0;
}