#include <stdio.h>
#include <stdint.h>
int main(void) {
    const int size = 2000;
    const double inv = 2.0 / (double)size;
    uint64_t h = 14695981039346656037ULL;
    uint64_t inside = 0;
    for (int y = 0; y < size; y++) {
        double ci = (double)y * inv - 1.0;
        for (int x = 0; x < size; x++) {
            double cr = (double)x * inv - 1.5;
            double zr = 0.0, zi = 0.0;
            int ok = 1;
            for (int i = 0; i < 50; i++) {
                double tr = zr * zr - zi * zi + cr;
                double ti = 2.0 * zr * zi + ci;
                zr = tr; zi = ti;
                if (zr * zr + zi * zi > 4.0) { ok = 0; break; }
            }
            if (ok) inside++;
            h ^= (uint64_t)ok;
            h *= 1099511628211ULL;
        }
    }
    printf("%llu %llu\n", (unsigned long long)inside, (unsigned long long)h);
    return 0;
}