/* JSON benchmark harness for simdjson (C++17).
 * Compiled with:
 *   clang++-23 -O3 -march=x86-64-v3 -mpclmul -std=c++17 \
 *     -DSIMDJSON_EXCEPTIONS=0 -I<vendor>
 *
 * Note: -mpclmul is enabled alongside x86-64-v3 because x86-64-v3 omits __PCLMUL__,
 * without which simdjson's header-only On-Demand API selects scalar `fallback`
 * instead of AVX2 `haswell`. Both x86-64-v3 and unrestricted icelake/-march=native
 * builds are supported.
 *
 * Modes:
 *   dom            - fresh simdjson::dom::parser per iteration + recursive checksum walk
 *   dom-reuse      - reused simdjson::dom::parser across iterations + recursive checksum walk
 *   ondemand       - fresh simdjson::ondemand::parser per iteration + full recursive walk
 *   ondemand-reuse - reused simdjson::ondemand::parser across iterations + full recursive walk
 *   info           - print active and builtin implementation names
 */
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include "simdjson.h"

struct Stats {
    uint64_t objs = 0;
    uint64_t arrs = 0;
    uint64_t keys = 0;
    uint64_t strs = 0;
    uint64_t nums = 0;
    uint64_t trues = 0;
    uint64_t falses = 0;
    uint64_t nulls = 0;
    uint64_t key_bytes = 0;
    uint64_t str_bytes = 0;
    uint64_t key_hash = 0;
    uint64_t str_hash = 0;
    uint64_t num_bits = 0;
};

static inline uint64_t fnv1a_bytes(const char *s, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    const auto *p = reinterpret_cast<const uint8_t *>(s);
    for (size_t i = 0; i < n; i++) {
        h = (h ^ static_cast<uint64_t>(p[i])) * 1099511628211ULL;
    }
    return h;
}

static inline uint64_t f64_to_bits(double d) {
    uint64_t b = 0;
    std::memcpy(&b, &d, sizeof(b));
    return b;
}

static void walk_dom(simdjson::dom::element el, Stats &st) {
    switch (el.type()) {
        case simdjson::dom::element_type::NULL_VALUE:
            st.nulls++;
            break;
        case simdjson::dom::element_type::BOOL: {
            bool b = false;
            if (el.get_bool().get(b)) std::exit(1);
            if (b) st.trues++; else st.falses++;
            break;
        }
        case simdjson::dom::element_type::INT64: {
            int64_t v = 0;
            if (el.get_int64().get(v)) std::exit(1);
            st.nums++;
            st.num_bits += f64_to_bits((double)v);
            break;
        }
        case simdjson::dom::element_type::UINT64: {
            uint64_t v = 0;
            if (el.get_uint64().get(v)) std::exit(1);
            st.nums++;
            st.num_bits += f64_to_bits((double)v);
            break;
        }
        case simdjson::dom::element_type::DOUBLE: {
            double d = 0.0;
            if (el.get_double().get(d)) std::exit(1);
            st.nums++;
            st.num_bits += f64_to_bits(d);
            break;
        }
        case simdjson::dom::element_type::STRING: {
            std::string_view sv;
            if (el.get_string().get(sv)) std::exit(1);
            st.strs++;
            st.str_bytes += (uint64_t)sv.size();
            st.str_hash += fnv1a_bytes(sv.data(), sv.size());
            break;
        }
        case simdjson::dom::element_type::ARRAY: {
            st.arrs++;
            simdjson::dom::array arr;
            if (el.get_array().get(arr)) std::exit(1);
            for (auto elem : arr) {
                walk_dom(elem, st);
            }
            break;
        }
        case simdjson::dom::element_type::OBJECT: {
            st.objs++;
            simdjson::dom::object obj;
            if (el.get_object().get(obj)) std::exit(1);
            for (auto field : obj) {
                st.keys++;
                st.key_bytes += (uint64_t)field.key.size();
                st.key_hash += fnv1a_bytes(field.key.data(), field.key.size());
                walk_dom(field.value, st);
            }
            break;
        }
        default:
            std::fprintf(stderr, "unexpected dom element type\n");
            std::exit(1);
    }
}

static simdjson::error_code walk_od_val(simdjson::ondemand::value val, Stats &st);

static simdjson::error_code walk_od_obj(simdjson::ondemand::object obj, Stats &st) {
    st.objs++;
    for (auto field_res : obj) {
        simdjson::ondemand::field field;
        auto err = std::move(field_res).get(field);
        if (err) return err;
        std::string_view k;
        err = field.unescaped_key().get(k);
        if (err) return err;
        st.keys++;
        st.key_bytes += (uint64_t)k.size();
        st.key_hash += fnv1a_bytes(k.data(), k.size());
        err = walk_od_val(field.value(), st);
        if (err) return err;
    }
    return simdjson::SUCCESS;
}

static simdjson::error_code walk_od_arr(simdjson::ondemand::array arr, Stats &st) {
    st.arrs++;
    for (auto elem_res : arr) {
        simdjson::ondemand::value v;
        auto err = std::move(elem_res).get(v);
        if (err) return err;
        err = walk_od_val(v, st);
        if (err) return err;
    }
    return simdjson::SUCCESS;
}

static simdjson::error_code walk_od_val(simdjson::ondemand::value val, Stats &st) {
    simdjson::ondemand::json_type t;
    auto err = val.type().get(t);
    if (err) return err;
    switch (t) {
        case simdjson::ondemand::json_type::null: {
            bool is_n = false;
            err = val.is_null().get(is_n);
            if (err || !is_n) return err ? err : simdjson::INCORRECT_TYPE;
            st.nulls++;
            return simdjson::SUCCESS;
        }
        case simdjson::ondemand::json_type::boolean: {
            bool b = false;
            err = val.get_bool().get(b);
            if (err) return err;
            if (b) st.trues++; else st.falses++;
            return simdjson::SUCCESS;
        }
        case simdjson::ondemand::json_type::number: {
            double d = 0.0;
            err = val.get_double().get(d);
            if (err) return err;
            st.nums++;
            st.num_bits += f64_to_bits(d);
            return simdjson::SUCCESS;
        }
        case simdjson::ondemand::json_type::string: {
            std::string_view sv;
            err = val.get_string().get(sv);
            if (err) return err;
            st.strs++;
            st.str_bytes += (uint64_t)sv.size();
            st.str_hash += fnv1a_bytes(sv.data(), sv.size());
            return simdjson::SUCCESS;
        }
        case simdjson::ondemand::json_type::array: {
            simdjson::ondemand::array arr;
            err = val.get_array().get(arr);
            if (err) return err;
            return walk_od_arr(arr, st);
        }
        case simdjson::ondemand::json_type::object: {
            simdjson::ondemand::object obj;
            err = val.get_object().get(obj);
            if (err) return err;
            return walk_od_obj(obj, st);
        }
        default:
            return simdjson::INCORRECT_TYPE;
    }
}

static simdjson::error_code walk_od_doc(simdjson::ondemand::document &doc, Stats &st) {
    simdjson::ondemand::json_type t;
    auto err = doc.type().get(t);
    if (err) return err;
    switch (t) {
        case simdjson::ondemand::json_type::object: {
            simdjson::ondemand::object obj;
            err = doc.get_object().get(obj);
            if (err) return err;
            err = walk_od_obj(obj, st);
            break;
        }
        case simdjson::ondemand::json_type::array: {
            simdjson::ondemand::array arr;
            err = doc.get_array().get(arr);
            if (err) return err;
            err = walk_od_arr(arr, st);
            break;
        }
        case simdjson::ondemand::json_type::string: {
            std::string_view sv;
            err = doc.get_string().get(sv);
            if (err) return err;
            st.strs++;
            st.str_bytes += (uint64_t)sv.size();
            st.str_hash += fnv1a_bytes(sv.data(), sv.size());
            break;
        }
        case simdjson::ondemand::json_type::number: {
            double d = 0.0;
            err = doc.get_double().get(d);
            if (err) return err;
            st.nums++;
            st.num_bits += f64_to_bits(d);
            break;
        }
        case simdjson::ondemand::json_type::boolean: {
            bool b = false;
            err = doc.get_bool().get(b);
            if (err) return err;
            if (b) st.trues++; else st.falses++;
            break;
        }
        case simdjson::ondemand::json_type::null: {
            bool is_n = false;
            err = doc.is_null().get(is_n);
            if (err || !is_n) return err ? err : simdjson::INCORRECT_TYPE;
            st.nulls++;
            break;
        }
        default:
            return simdjson::INCORRECT_TYPE;
    }
    if (err) return err;
    if (!doc.at_end()) return simdjson::TRAILING_CONTENT;
    return simdjson::SUCCESS;
}

int main(int argc, char **argv) {
    if (argc == 2 && std::strcmp(argv[1], "info") == 0) {
        std::printf("active=%s builtin=%s\n",
            simdjson::get_active_implementation()->name().c_str(),
            simdjson::builtin_implementation()->name().c_str());
        return 0;
    }
    if (argc != 4) {
        std::fprintf(stderr, "usage: simdjson-bench <mode> <path> <iters>\n");
        return 2;
    }
    const char *mode = argv[1];
    const char *path = argv[2];
    uint64_t iters = std::strtoull(argv[3], nullptr, 10);
    if (iters == 0) { std::fprintf(stderr, "error: iters must be >= 1\n"); return 2; }

    simdjson::padded_string json;
    auto err = simdjson::padded_string::load(path).get(json);
    if (err) {
        std::fprintf(stderr, "io error: %s\n", simdjson::error_message(err));
        return 1;
    }

    Stats st;
    if (std::strcmp(mode, "dom") == 0) {
        for (uint64_t it = 0; it < iters; it++) {
            simdjson::dom::parser parser;
            simdjson::dom::element el;
            err = parser.parse(json).get(el);
            if (err) { std::fprintf(stderr, "parse error: %s\n", simdjson::error_message(err)); return 1; }
            walk_dom(el, st);
        }
    } else if (std::strcmp(mode, "dom-reuse") == 0) {
        simdjson::dom::parser parser;
        for (uint64_t it = 0; it < iters; it++) {
            simdjson::dom::element el;
            err = parser.parse(json).get(el);
            if (err) { std::fprintf(stderr, "parse error: %s\n", simdjson::error_message(err)); return 1; }
            walk_dom(el, st);
        }
    } else if (std::strcmp(mode, "ondemand") == 0) {
        for (uint64_t it = 0; it < iters; it++) {
            simdjson::ondemand::parser parser;
            simdjson::ondemand::document doc;
            err = parser.iterate(json).get(doc);
            if (err) { std::fprintf(stderr, "parse error: %s\n", simdjson::error_message(err)); return 1; }
            err = walk_od_doc(doc, st);
            if (err) { std::fprintf(stderr, "walk error: %s\n", simdjson::error_message(err)); return 1; }
        }
    } else if (std::strcmp(mode, "ondemand-reuse") == 0) {
        simdjson::ondemand::parser parser;
        for (uint64_t it = 0; it < iters; it++) {
            simdjson::ondemand::document doc;
            err = parser.iterate(json).get(doc);
            if (err) { std::fprintf(stderr, "parse error: %s\n", simdjson::error_message(err)); return 1; }
            err = walk_od_doc(doc, st);
            if (err) { std::fprintf(stderr, "walk error: %s\n", simdjson::error_message(err)); return 1; }
        }
    } else {
        std::fprintf(stderr, "unknown mode: %s\n", mode);
        return 2;
    }

    std::printf("iters=%" PRIu64 " objs=%" PRIu64 " arrs=%" PRIu64 " keys=%" PRIu64 " strs=%" PRIu64 " nums=%" PRIu64 " trues=%" PRIu64 " falses=%" PRIu64 " nulls=%" PRIu64 " key_bytes=%" PRIu64 " str_bytes=%" PRIu64 " key_hash=%016" PRIx64 " str_hash=%016" PRIx64 " num_bits_sum=%016" PRIx64 "\n",
                iters, st.objs, st.arrs, st.keys, st.strs, st.nums, st.trues, st.falses, st.nulls, st.key_bytes, st.str_bytes, st.key_hash, st.str_hash, st.num_bits);
    return 0;
}