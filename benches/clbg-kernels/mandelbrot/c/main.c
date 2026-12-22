#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define ITER 50
#define LIMIT_SQ 4.0

int main(int argc, char **argv) {
    uint64_t n = (argc > 1) ? strtoull(argv[1], NULL, 10) : 4000ULL;
    uint64_t row_bytes = (n + 7) >> 3;
    uint64_t total_bytes = row_bytes * n;
    uint8_t *buf = (uint8_t *)malloc(total_bytes ? total_bytes : 1);
    if (!buf) return 1;

    double nf = (double)n;
    double inv_n = 2.0 / nf;
    uint64_t tail_shift = 8 - (n & 7);
    uint64_t pos = 0;

    for (uint64_t y = 0; y < n; y++) {
        double ci = (double)y * inv_n - 1.0;
        uint64_t byte_acc = 0;
        uint64_t bit_num = 0;
        for (uint64_t x = 0; x < n; x++) {
            double cr = (double)x * inv_n - 1.5;
            double zr = 0.0, zi = 0.0, tr = 0.0, ti = 0.0;
            for (int i = 0; i < ITER && (tr + ti <= LIMIT_SQ); i++) {
                zi = 2.0 * zr * zi + ci;
                zr = tr - ti + cr;
                tr = zr * zr;
                ti = zi * zi;
            }
            byte_acc <<= 1;
            if (tr + ti <= LIMIT_SQ) byte_acc |= 1;
            bit_num++;
            if (bit_num == 8) {
                buf[pos++] = (uint8_t)byte_acc;
                byte_acc = 0;
                bit_num = 0;
            } else if (x == n - 1) {
                byte_acc <<= tail_shift;
                buf[pos++] = (uint8_t)byte_acc;
                byte_acc = 0;
                bit_num = 0;
            }
        }
    }

    printf("P4\n%llu %llu\n", (unsigned long long)n, (unsigned long long)n);
    if (total_bytes > 0) fwrite(buf, 1, total_bytes, stdout);
    free(buf);
    return 0;
}