#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rapidhash.h"

static uint8_t *make_buf(size_t len) {
  uint8_t tile[4096];
  for (size_t j = 0; j < 4096; j++) {
    tile[j] = (uint8_t)((j * 131u + 17u) & 0xffu);
  }
  uint8_t *buf = (uint8_t *)malloc(len == 0 ? 1 : len);
  if (!buf) {
    fprintf(stderr, "oom\n");
    exit(1);
  }
  size_t full = len >> 12;
  for (size_t k = 0; k < full; k++) {
    memcpy(buf + (k << 12), tile, 4096);
  }
  size_t rem = len & 4095u;
  if (rem > 0) {
    memcpy(buf + (full << 12), tile, rem);
  }
  return buf;
}

static int run_verify(void) {
  const size_t max_len = 1048576;
  uint8_t *buf = make_buf(max_len);
  const uint64_t seeds[3] = {0ull, 1ull, 0x9e3779b97f4a7c15ull};
  const size_t extras[2] = {65536, 1048576};
  uint64_t xor_all = 0;
  uint64_t sum_all = 0;

  for (int si = 0; si < 3; si++) {
    uint64_t seed = seeds[si];
    for (size_t n = 0; n <= 4096; n++) {
      uint64_t h = rapidhash_withSeed(buf, n, seed);
      xor_all ^= h;
      sum_all += h;
      if (n <= 256) {
        printf("s=%016" PRIx64 " n=%zu h=%016" PRIx64 "\n", seed, n, h);
      }
    }
    for (int ei = 0; ei < 2; ei++) {
      size_t n = extras[ei];
      uint64_t h = rapidhash_withSeed(buf, n, seed);
      xor_all ^= h;
      sum_all += h;
      printf("s=%016" PRIx64 " n=%zu h=%016" PRIx64 "\n", seed, n, h);
    }
  }
  printf("xor=%016" PRIx64 " sum=%016" PRIx64 "\n", xor_all, sum_all);
  free(buf);
  return 0;
}

static int run_bench(size_t len, uint64_t iters) {
  uint8_t *buf = make_buf(len + 256);
  uint64_t h = 0x123456789abcdef0ull;
  for (uint64_t it = 0; it < iters; it++) {
    size_t off = (size_t)(h & 255u);
    h = rapidhash_withSeed(buf + off, len, h);
  }
  printf("%016" PRIx64 "\n", h);
  free(buf);
  return 0;
}

static bool parse_u64(const char *s, uint64_t *out) {
  if (!s || s[0] == '\0' || !isdigit((unsigned char)s[0])) {
    return false;
  }
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, 10);
  if (errno != 0 || end == s || *end != '\0') {
    return false;
  }
  *out = (uint64_t)v;
  return true;
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "verify") == 0) {
    return run_verify();
  }
  if (argc == 4 && strcmp(argv[1], "bench") == 0) {
    uint64_t len = 0;
    uint64_t iters = 0;
    if (!parse_u64(argv[2], &len) || len > SIZE_MAX - 256u) {
      fprintf(stderr, "error: invalid length: %s\n", argv[2]);
      return 2;
    }
    if (!parse_u64(argv[3], &iters)) {
      fprintf(stderr, "error: invalid iteration count: %s\n", argv[3]);
      return 2;
    }
    return run_bench((size_t)len, iters);
  }
  fprintf(stderr, "usage: %s verify | bench <len> <iters>\n", argv[0]);
  return 2;
}