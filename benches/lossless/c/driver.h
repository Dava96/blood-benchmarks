/* Test drivers for trusted local benchmark inputs. The timer covers conversion
   from one in-memory buffer to the other. File I/O stays outside both timers. */
#ifndef LOSSLESS_DRIVER_H
#define LOSSLESS_DRIVER_H
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #condition); exit(1); \
} } while (0)

typedef struct {
    uint8_t *data;
    size_t len;
} Buffer;

static uint64_t now_ns(void) {
    struct timespec t;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec;
}

static unsigned number(const char *s) {
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    CHECK(!errno && end != s && !*end && n > 0 && n < (1u << 20));
    return (unsigned)n;
}

static Buffer read_file(const char *name, size_t padding) {
    FILE *f = fopen(name, "rb");
    CHECK(f && fseek(f, 0, SEEK_END) == 0);
    long bytes = ftell(f);
    CHECK(bytes > 0 && bytes <= 100000000 && fseek(f, 0, SEEK_SET) == 0);
    uint8_t *data = calloc((size_t)bytes + padding, 1);
    CHECK(data && fread(data, 1, bytes, f) == (size_t)bytes);
    CHECK(fclose(f) == 0);
    return (Buffer){data, (size_t)bytes};
}

static void write_file(const char *name, Buffer b) {
    FILE *f = fopen(name, "wb");
    CHECK(f && b.len && fwrite(b.data, 1, b.len, f) == b.len);
    CHECK(fclose(f) == 0);
}
#endif
