#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static inline double eval_a(uint64_t i, uint64_t j) {
    uint64_t s = i + j;
    uint64_t denom = ((s * (s + 1)) >> 1) + i + 1;
    return 1.0 / (double)denom;
}

static void eval_a_times_u(uint64_t n, const double *u, double *au) {
    for (uint64_t i = 0; i < n; i++) {
        double sum = 0.0;
        for (uint64_t j = 0; j < n; j++) {
            sum += eval_a(i, j) * u[j];
        }
        au[i] = sum;
    }
}

static void eval_at_times_u(uint64_t n, const double *u, double *atu) {
    for (uint64_t i = 0; i < n; i++) {
        double sum = 0.0;
        for (uint64_t j = 0; j < n; j++) {
            sum += eval_a(j, i) * u[j];
        }
        atu[i] = sum;
    }
}

static void eval_ata_times_u(uint64_t n, const double *u, double *atau, double *tmp) {
    eval_a_times_u(n, u, tmp);
    eval_at_times_u(n, tmp, atau);
}

int main(int argc, char **argv) {
    uint64_t n = (argc > 1) ? strtoull(argv[1], NULL, 10) : 2500ULL;
    double *u = (double *)malloc(n * sizeof(double));
    double *v = (double *)malloc(n * sizeof(double));
    double *tmp = (double *)malloc(n * sizeof(double));
    if (!u || !v || !tmp) return 1;
    for (uint64_t i = 0; i < n; i++) {
        u[i] = 1.0;
        v[i] = 0.0;
        tmp[i] = 0.0;
    }
    for (int iter = 0; iter < 10; iter++) {
        eval_ata_times_u(n, u, v, tmp);
        eval_ata_times_u(n, v, u, tmp);
    }
    double vbv = 0.0, vv = 0.0;
    for (uint64_t i = 0; i < n; i++) {
        double vi = v[i];
        vbv += u[i] * vi;
        vv += vi * vi;
    }
    printf("%.9f\n", sqrt(vbv / vv));
    free(u);
    free(v);
    free(tmp);
    return 0;
}