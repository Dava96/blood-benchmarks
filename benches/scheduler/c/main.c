#include "common.h"

static const struct {
    const char *name, *default_arg;
    workload_fn *run;
} workloads[] = {
    {"s1", "128", s1},
    {"s2", "bal:24", s2},
    {"s3", "64:1:8", s3},
    {"s4", "mpmc:64", s4},
    {"s5", "200:3", s5},
    {"s6", "99", s6},
    {"r1", "256:8", r1},
    {"r2", "64:4", r2},
    {"r3", "4:15000000:16:50", r3},
    {"r4", "50000", r4},
    {"steady", "4000:4", steady},
};

int main(int argc, char **argv) {
    if (argc < 3 || argc > 4) usage();
    int threads = !strcmp(argv[2], "auto") ? 0 : (int)number(argv[2]);
    int width = pool_width(threads);
    const char *arg = argc == 4 ? argv[3] : "";
    for (size_t i = 0; i < sizeof workloads / sizeof *workloads; i++) {
        if (strcmp(argv[1], workloads[i].name)) continue;
        result_t r = workloads[i].run(width, *arg ? arg : workloads[i].default_arg);
        emit_result(argv[1], threads, width, arg, r);
        return 0;
    }
    usage();
}
