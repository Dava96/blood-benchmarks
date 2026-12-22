// Linux: cc -O2 -std=c11 -D_GNU_SOURCE -fPIC -shared thread_count.c -o thread_count.so -ldl -pthread
// Keep this interposer out of the benchmark when compiling *.c as an executable.
#if defined(__linux__) && defined(__PIC__) && !defined(__PIE__)
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    void *(*fn)(void *);
    void *arg;
} job_t;

static int (*create_thread)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
static pthread_once_t once = PTHREAD_ONCE_INIT;
static _Atomic int created, live, peak;

static void resolve(void) {
    create_thread = dlsym(RTLD_NEXT, "pthread_create");
    if (!create_thread) abort();
}

static void finish(void *unused) {
    (void)unused;
    atomic_fetch_sub(&live, 1);
}

static void *start(void *arg) {
    job_t job = *(job_t *)arg;
    free(arg);
    int count = atomic_fetch_add(&live, 1) + 1;
    int old = atomic_load(&peak);
    while (old < count && !atomic_compare_exchange_weak(&peak, &old, count)) {}
    void *out;
    pthread_cleanup_push(finish, NULL);
    out = job.fn(job.arg);
    pthread_cleanup_pop(1);
    return out;
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    pthread_once(&once, resolve);
    job_t *job = malloc(sizeof *job);
    if (!job) return ENOMEM;
    *job = (job_t){fn, arg};
    int rc = create_thread(thread, attr, start, job);
    if (rc) free(job);
    else atomic_fetch_add(&created, 1);
    return rc;
}

// Counts successful pthread_create calls and simultaneously running children.
__attribute__((destructor)) static void report(void) {
    fprintf(stderr, "THREADS created=%d peak=%d\n", atomic_load(&created), atomic_load(&peak));
}
#endif
