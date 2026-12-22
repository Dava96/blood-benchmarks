#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <yaml.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static inline uint64_t fnv_u8(uint64_t h, uint8_t b) { return (h ^ b) * 1099511628211ULL; }
static inline uint64_t fnv_u64(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; i++) h = fnv_u8(h, (uint8_t)(v >> (i * 8)));
    return h;
}
static inline uint64_t fnv_bytes(uint64_t h, const unsigned char *p, size_t n) {
    for (size_t i = 0; i < n; i++) h = fnv_u8(h, (uint8_t)p[i]);
    return h;
}

int main(int argc, char **argv) {
    if (argc < 3) return 1;
    int iters = atoi(argv[1]);
    FILE *f = fopen(argv[2], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END); size_t sz = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc(sz + 1);
    if (sz && fread(buf, 1, sz, f) != sz) return 2;
    fclose(f);
    uint64_t t0 = now_ns(), acc = 0, last_h = 0;
    for (int it = 0; it < iters; it++) {
        yaml_parser_t p;
        yaml_parser_initialize(&p);
        yaml_parser_set_input_string(&p, buf, sz);
        yaml_event_t ev;
        uint64_t h = 14695981039346656037ULL;
        uint64_t cnt = 0;
        while (yaml_parser_parse(&p, &ev)) {
            cnt++;
            if (it == 0) {
                switch (ev.type) {
                    case YAML_DOCUMENT_START_EVENT: h = fnv_u8(h, 1); break;
                    case YAML_DOCUMENT_END_EVENT: h = fnv_u8(h, 2); break;
                    case YAML_MAPPING_START_EVENT: h = fnv_u8(h, 3); break;
                    case YAML_MAPPING_END_EVENT: h = fnv_u8(h, 4); break;
                    case YAML_SEQUENCE_START_EVENT: h = fnv_u8(h, 5); break;
                    case YAML_SEQUENCE_END_EVENT: h = fnv_u8(h, 6); break;
                    case YAML_SCALAR_EVENT: h = fnv_bytes(fnv_u64(fnv_u8(h, 7), ev.data.scalar.length), ev.data.scalar.value, ev.data.scalar.length); break;
                    case YAML_ALIAS_EVENT: h = fnv_bytes(fnv_u64(fnv_u8(h, 8), strlen((const char*)ev.data.alias.anchor)), ev.data.alias.anchor, strlen((const char*)ev.data.alias.anchor)); break;
                    default: break;
                }
            }
            int done = (ev.type == YAML_STREAM_END_EVENT);
            yaml_event_delete(&ev);
            if (done) break;
        }
        yaml_parser_delete(&p);
        acc += cnt;
        if (it == 0) last_h = h;
    }
    uint64_t dt = (now_ns() - t0) / iters;
    fprintf(stderr, "libyaml bytes=%zu acc=%llu avg_ns=%llu\n", sz, (unsigned long long)acc, (unsigned long long)dt);
    printf("ok bytes=%zu fnv=%016llx\n", sz, (unsigned long long)last_h);
    return 0;
}