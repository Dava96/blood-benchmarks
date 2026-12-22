#define RYML_SINGLE_HDR_DEFINE_NOW
#include "rapidyaml.v0.16.0.singlehdr.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <vector>
#include <string>

static inline uint64_t fnv_u8(uint64_t h, uint8_t b) { return (h ^ b) * 1099511628211ULL; }
static inline uint64_t fnv_u64(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; i++) h = fnv_u8(h, (uint8_t)(v >> (i * 8)));
    return h;
}
static inline uint64_t fnv_bytes(uint64_t h, const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) h = fnv_u8(h, (uint8_t)p[i]);
    return h;
}

static uint64_t walk_node(const ryml::ConstNodeRef &n, uint64_t h) {
    if (n.is_keyval()) {
        auto k = n.key();
        h = fnv_bytes(fnv_u64(fnv_u8(h, 7), k.len), k.str, k.len);
        if (n.is_val_ref()) {
            auto v = n.val_ref();
            return fnv_bytes(fnv_u64(fnv_u8(h, 8), v.len), v.str, v.len);
        }
        auto v = n.val();
        return fnv_bytes(fnv_u64(fnv_u8(h, 7), v.len), v.str, v.len);
    }
    if (n.has_key()) {
        auto k = n.key();
        h = fnv_bytes(fnv_u64(fnv_u8(h, 7), k.len), k.str, k.len);
    }
    if (n.is_map()) {
        h = fnv_u8(h, 3);
        for (auto ch : n.children()) h = walk_node(ch, h);
        return fnv_u8(h, 4);
    }
    if (n.is_seq()) {
        h = fnv_u8(h, 5);
        for (auto ch : n.children()) h = walk_node(ch, h);
        return fnv_u8(h, 6);
    }
    if (n.is_val_ref()) {
        auto v = n.val_ref();
        return fnv_bytes(fnv_u64(fnv_u8(h, 8), v.len), v.str, v.len);
    }
    auto v = n.has_val() ? n.val() : c4::csubstr();
    return fnv_bytes(fnv_u64(fnv_u8(h, 7), v.len), v.str, v.len);
}

static uint64_t tree_digest(const ryml::Tree &t) {
    uint64_t h = 14695981039346656037ULL;
    if (t.empty()) return h;
    auto r = t.crootref();
    if (r.is_stream()) {
        for (auto d : r.children()) h = fnv_u8(walk_node(d, fnv_u8(h, 1)), 2);
    } else {
        h = fnv_u8(walk_node(r, fnv_u8(h, 1)), 2);
    }
    return h;
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: yaml-ryml warm|cold|inplace ITERS FILE\n"); return 1; }
    std::string mode = argv[1];
    int iters = atoi(argv[2]);
    FILE *f = fopen(argv[3], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END); size_t sz = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    std::vector<char> src(sz);
    if (sz && fread(src.data(), 1, sz, f) != sz) return 2;
    fclose(f);
    uint64_t h = 0, acc = 0;
    if (mode == "warm") {
        ryml::Tree t; t.reserve(sz / 10 + 16); t.reserve_arena(sz + 64);
        ryml::EventHandlerTree evt(&t, t.root_id());
        ryml::Parser parser(&evt);
        parser.reserve_stack(64);
        for (int it = 0; it < iters; it++) {
            t.clear(); t.clear_arena();
            ryml::parse_in_arena(&parser, c4::csubstr(src.data(), sz), &t);
            acc += t.size();
            if (it == 0) h = tree_digest(t);
        }
    } else if (mode == "inplace") {
        ryml::Tree t; t.reserve(sz / 10 + 16); t.reserve_arena(sz + 64);
        ryml::EventHandlerTree evt(&t, t.root_id());
        ryml::Parser parser(&evt);
        parser.reserve_stack(64);
        std::vector<char> mut_buf(sz);
        for (int it = 0; it < iters; it++) {
            memcpy(mut_buf.data(), src.data(), sz);
            t.clear(); t.clear_arena();
            ryml::parse_in_place(&parser, c4::substr(mut_buf.data(), sz), &t);
            acc += t.size();
            if (it == 0) h = tree_digest(t);
        }
    } else if (mode == "cold") {
        for (int it = 0; it < iters; it++) {
            ryml::Tree t;
            ryml::parse_in_arena(c4::csubstr(src.data(), sz), &t);
            acc += t.size();
            if (it == 0) h = tree_digest(t);
        }
    } else {
        return 1;
    }
    fprintf(stderr, "ryml mode=%s bytes=%zu acc=%llu\n", mode.c_str(), sz, (unsigned long long)acc);
    printf("ok bytes=%zu fnv=%016llx\n", sz, (unsigned long long)h);
    return 0;
}