/* JSON benchmark harness for yyjson (C).
 * Compiled with: clang-23 -O3 -march=x86-64-v3 -I<vendor>
 *
 * Modes:
 *   dom           - yyjson_read_opts(..., 0, NULL, &err) + recursive checksum walk + yyjson_doc_free
 *   dom-notrim    - same with glibc mallopt(M_TRIM_THRESHOLD=-1, M_MMAP_THRESHOLD=64 MiB)
 *   dom-pool      - same with reused yyjson_alc_pool_init pre-allocated pool (matches simdjson reuse)
 *   typed-canada  - yyjson_read_opts + extract into C Canada structs (borrowing yyjson_doc strings)
 *   typed-citm    - yyjson_read_opts + extract into C CitmCatalog structs (borrowing yyjson_doc strings)
 *   typed-twitter - yyjson_read_opts + extract into C Twitter structs (borrowing yyjson_doc strings)
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include "yyjson.h"

#define OBJ_GET(it, lit) yyjson_obj_iter_getn(&(it), (lit), sizeof(lit) - 1)

typedef struct {
    uint64_t objs;
    uint64_t arrs;
    uint64_t keys;
    uint64_t strs;
    uint64_t nums;
    uint64_t trues;
    uint64_t falses;
    uint64_t nulls;
    uint64_t key_bytes;
    uint64_t str_bytes;
    uint64_t key_hash;
    uint64_t str_hash;
    uint64_t num_bits;
} Stats;

static inline uint64_t fnv1a_bytes(const char *s, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t *p = (const uint8_t *)s;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ (uint64_t)p[i]) * 1099511628211ULL;
    }
    return h;
}

static inline uint64_t f64_to_bits(double d) {
    uint64_t b = 0;
    memcpy(&b, &d, sizeof(b));
    return b;
}

static inline uint32_t f32_to_bits(float f) {
    uint32_t b = 0;
    memcpy(&b, &f, sizeof(b));
    return b;
}

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return NULL; }
    size_t n = (size_t)sz;
    uint8_t *buf = (uint8_t *)malloc(n > 0 ? n : 1);
    if (!buf) { fclose(fp); return NULL; }
    if (n > 0 && fread(buf, 1, n, fp) != n) { free(buf); fclose(fp); return NULL; }
    fclose(fp);
    *out_len = n;
    return buf;
}

static void walk_val(yyjson_val *v, Stats *st) {
    switch (yyjson_get_type(v)) {
        case YYJSON_TYPE_NULL:
            st->nulls++;
            break;
        case YYJSON_TYPE_BOOL:
            if (yyjson_get_bool(v)) st->trues++; else st->falses++;
            break;
        case YYJSON_TYPE_NUM: {
            st->nums++;
            double d = yyjson_get_num(v);
            st->num_bits += f64_to_bits(d);
            break;
        }
        case YYJSON_TYPE_STR: {
            size_t slen = yyjson_get_len(v);
            const char *sptr = yyjson_get_str(v);
            st->strs++;
            st->str_bytes += (uint64_t)slen;
            st->str_hash += fnv1a_bytes(sptr, slen);
            break;
        }
        case YYJSON_TYPE_ARR: {
            st->arrs++;
            size_t idx, max;
            yyjson_val *elem;
            yyjson_arr_foreach(v, idx, max, elem) {
                walk_val(elem, st);
            }
            break;
        }
        case YYJSON_TYPE_OBJ: {
            st->objs++;
            size_t idx, max;
            yyjson_val *key, *val;
            yyjson_obj_foreach(v, idx, max, key, val) {
                size_t klen = yyjson_get_len(key);
                const char *kptr = yyjson_get_str(key);
                st->keys++;
                st->key_bytes += (uint64_t)klen;
                st->key_hash += fnv1a_bytes(kptr, klen);
                walk_val(val, st);
            }
            break;
        }
        default:
            fprintf(stderr, "unexpected yyjson type\n");
            exit(1);
    }
}

static int parse_u64_str(const char *s, size_t n, uint64_t *out) {
    if (!s || n == 0 || n > 20) return 0;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    *out = v;
    return 1;
}

static inline void add_u64_str(yyjson_val *v, uint64_t *acc) {
    uint64_t x = 0;
    parse_u64_str(yyjson_get_str(v), yyjson_get_len(v), &x);
    *acc += x;
}

static int parse_hex_color(const char *s, size_t n, uint32_t *out) {
    if (!s || n != 6) return 0;
    uint32_t v = 0;
    for (size_t i = 0; i < 6; i++) {
        char c = s[i];
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else return 0;
        v = (v << 4) | d;
    }
    *out = v;
    return 1;
}

static inline void add_hex_color(yyjson_val *v, uint64_t *acc) {
    uint32_t col = 0;
    parse_hex_color(yyjson_get_str(v), yyjson_get_len(v), &col);
    *acc += col;
}

static uint64_t obj_type_id(yyjson_val *v) {
    const char *s = yyjson_get_str(v);
    if (!s) return 0;
    if (strcmp(s, "FeatureCollection") == 0) return 1;
    if (strcmp(s, "Feature") == 0) return 2;
    if (strcmp(s, "Polygon") == 0) return 3;
    return 0;
}

static uint64_t lang_id(yyjson_val *v) {
    const char *s = yyjson_get_str(v);
    if (!s) return 0;
    if (strcmp(s, "zh-cn") == 0) return 1;
    if (strcmp(s, "en") == 0) return 2;
    if (strcmp(s, "es") == 0) return 3;
    if (strcmp(s, "it") == 0) return 4;
    if (strcmp(s, "ja") == 0) return 5;
    if (strcmp(s, "zh") == 0) return 6;
    return 0;
}

static int run_typed_canada(const uint8_t *buf, size_t len, uint64_t iters, const yyjson_alc *alc) {
    uint64_t types = 0, features = 0, props = 0, pkb = 0, pvb = 0, rings = 0, points = 0, lat_bits = 0, lon_bits = 0;
    const uint8_t *volatile pbuf = buf;
    float *lats = NULL;
    float *lons = NULL;
    size_t cap = 0;
    for (uint64_t it = 0; it < iters; it++) {
        yyjson_read_err err;
        yyjson_doc *doc = yyjson_read_opts((char *)pbuf, len, 0, alc, &err);
        if (!doc) {
            fprintf(stderr, "yyjson error: %s\n", err.msg);
            free(lats);
            free(lons);
            return 1;
        }
        yyjson_obj_iter ri = yyjson_obj_iter_with(yyjson_doc_get_root(doc));
        types += obj_type_id(OBJ_GET(ri, "type"));
        yyjson_val *farr = OBJ_GET(ri, "features");
        features += yyjson_arr_size(farr);
        size_t fi, fmax;
        yyjson_val *fv;
        yyjson_arr_foreach(farr, fi, fmax, fv) {
            yyjson_obj_iter fit = yyjson_obj_iter_with(fv);
            types += obj_type_id(OBJ_GET(fit, "type"));
            yyjson_val *pv = OBJ_GET(fit, "properties");
            size_t pi, pmax;
            yyjson_val *pk, *pval;
            yyjson_obj_foreach(pv, pi, pmax, pk, pval) {
                props++;
                pkb += yyjson_get_len(pk);
                pvb += yyjson_get_len(pval);
            }
            yyjson_obj_iter git = yyjson_obj_iter_with(OBJ_GET(fit, "geometry"));
            types += obj_type_id(OBJ_GET(git, "type"));
            yyjson_val *coords = OBJ_GET(git, "coordinates");
            size_t ridx, rmax;
            yyjson_val *rv;
            yyjson_arr_foreach(coords, ridx, rmax, rv) {
                rings++;
                size_t np = yyjson_arr_size(rv);
                if (np > cap) {
                    float *nlats = (float *)realloc(lats, np * sizeof(float));
                    if (!nlats) {
                        yyjson_doc_free(doc);
                        free(lats);
                        free(lons);
                        return 1;
                    }
                    lats = nlats;
                    float *nlons = (float *)realloc(lons, np * sizeof(float));
                    if (!nlons) {
                        yyjson_doc_free(doc);
                        free(lats);
                        free(lons);
                        return 1;
                    }
                    lons = nlons;
                    cap = np;
                }
                size_t ci, cmax;
                yyjson_val *pt;
                yyjson_arr_foreach(rv, ci, cmax, pt) {
                    yyjson_val *x = yyjson_arr_get_first(pt);
                    yyjson_val *y = unsafe_yyjson_get_next(x);
                    lats[ci] = (float)yyjson_get_num(x);
                    lons[ci] = (float)yyjson_get_num(y);
                }
                points += np;
                for (size_t k = 0; k < np; k++) {
                    lat_bits += (uint64_t)f32_to_bits(lats[k]);
                    lon_bits += (uint64_t)f32_to_bits(lons[k]);
                }
            }
        }
        yyjson_doc_free(doc);
    }
    free(lats);
    free(lons);
    printf("iters=%" PRIu64 " types=%" PRIu64 " features=%" PRIu64 " props=%" PRIu64 " pkb=%" PRIu64 " pvb=%" PRIu64 " rings=%" PRIu64 " points=%" PRIu64 " lat_bits=%016" PRIx64 " lon_bits=%016" PRIx64 "\n",
           iters, types, features, props, pkb, pvb, rings, points, lat_bits, lon_bits);
    return 0;
}

static void sum_idmap_str(yyjson_val *obj, uint64_t *entries, uint64_t *id_sum, uint64_t *str_b) {
    size_t i, m;
    yyjson_val *k, *v;
    yyjson_obj_foreach(obj, i, m, k, v) {
        uint64_t kid = 0;
        parse_u64_str(yyjson_get_str(k), yyjson_get_len(k), &kid);
        (*entries)++;
        (*id_sum) += kid;
        (*str_b) += yyjson_get_len(v);
    }
}

static int run_typed_citm(const uint8_t *buf, size_t len, uint64_t iters, const yyjson_alc *alc) {
    uint64_t entries = 0, id_sum = 0, str_b = 0, perfs = 0, prices = 0, scats = 0, areas = 0;
    const uint8_t *volatile pbuf = buf;
    for (uint64_t it = 0; it < iters; it++) {
        yyjson_read_err err;
        yyjson_doc *doc = yyjson_read_opts((char *)pbuf, len, 0, alc, &err);
        if (!doc) { fprintf(stderr, "yyjson error: %s\n", err.msg); return 1; }
        yyjson_obj_iter ri = yyjson_obj_iter_with(yyjson_doc_get_root(doc));
        sum_idmap_str(OBJ_GET(ri, "areaNames"), &entries, &id_sum, &str_b);
        sum_idmap_str(OBJ_GET(ri, "audienceSubCategoryNames"), &entries, &id_sum, &str_b);
        sum_idmap_str(OBJ_GET(ri, "blockNames"), &entries, &id_sum, &str_b);
        {
            yyjson_val *evs = OBJ_GET(ri, "events");
            size_t i, m; yyjson_val *k, *ev;
            yyjson_obj_foreach(evs, i, m, k, ev) {
                uint64_t kid = 0;
                parse_u64_str(yyjson_get_str(k), yyjson_get_len(k), &kid);
                entries++;
                id_sum += kid;
                yyjson_obj_iter ei = yyjson_obj_iter_with(ev);
                id_sum += yyjson_get_uint(OBJ_GET(ei, "id"));
                yyjson_val *logo = OBJ_GET(ei, "logo");
                if (logo && yyjson_is_str(logo)) str_b += yyjson_get_len(logo);
                str_b += yyjson_get_len(OBJ_GET(ei, "name"));
                size_t j, jm; yyjson_val *iv;
                yyjson_arr_foreach(OBJ_GET(ei, "subTopicIds"), j, jm, iv) id_sum += yyjson_get_uint(iv);
                yyjson_arr_foreach(OBJ_GET(ei, "topicIds"), j, jm, iv) id_sum += yyjson_get_uint(iv);
            }
        }
        {
            yyjson_val *parr = OBJ_GET(ri, "performances");
            size_t i, m; yyjson_val *pf;
            yyjson_arr_foreach(parr, i, m, pf) {
                perfs++;
                yyjson_obj_iter pi = yyjson_obj_iter_with(pf);
                id_sum += yyjson_get_uint(OBJ_GET(pi, "eventId"));
                id_sum += yyjson_get_uint(OBJ_GET(pi, "id"));
                yyjson_val *logo = OBJ_GET(pi, "logo");
                if (logo && yyjson_is_str(logo)) str_b += yyjson_get_len(logo);
                size_t j, jm; yyjson_val *pr;
                yyjson_arr_foreach(OBJ_GET(pi, "prices"), j, jm, pr) {
                    prices++;
                    yyjson_obj_iter pri = yyjson_obj_iter_with(pr);
                    id_sum += yyjson_get_uint(OBJ_GET(pri, "amount"));
                    id_sum += yyjson_get_uint(OBJ_GET(pri, "audienceSubCategoryId"));
                    id_sum += yyjson_get_uint(OBJ_GET(pri, "seatCategoryId"));
                }
                yyjson_val *sc;
                yyjson_arr_foreach(OBJ_GET(pi, "seatCategories"), j, jm, sc) {
                    scats++;
                    yyjson_obj_iter sci = yyjson_obj_iter_with(sc);
                    size_t a, am; yyjson_val *ar;
                    yyjson_arr_foreach(OBJ_GET(sci, "areas"), a, am, ar) {
                        areas++;
                        yyjson_obj_iter ari = yyjson_obj_iter_with(ar);
                        id_sum += yyjson_get_uint(OBJ_GET(ari, "areaId"));
                    }
                    id_sum += yyjson_get_uint(OBJ_GET(sci, "seatCategoryId"));
                }
                id_sum += yyjson_get_uint(OBJ_GET(pi, "start"));
                str_b += yyjson_get_len(OBJ_GET(pi, "venueCode"));
            }
        }
        sum_idmap_str(OBJ_GET(ri, "seatCategoryNames"), &entries, &id_sum, &str_b);
        sum_idmap_str(OBJ_GET(ri, "subTopicNames"), &entries, &id_sum, &str_b);
        sum_idmap_str(OBJ_GET(ri, "subjectNames"), &entries, &id_sum, &str_b);
        sum_idmap_str(OBJ_GET(ri, "topicNames"), &entries, &id_sum, &str_b);
        {
            yyjson_val *tst = OBJ_GET(ri, "topicSubTopics");
            size_t i, m; yyjson_val *k, *arr;
            yyjson_obj_foreach(tst, i, m, k, arr) {
                uint64_t kid = 0;
                parse_u64_str(yyjson_get_str(k), yyjson_get_len(k), &kid);
                entries++;
                id_sum += kid;
                size_t j, jm; yyjson_val *iv;
                yyjson_arr_foreach(arr, j, jm, iv) id_sum += yyjson_get_uint(iv);
            }
        }
        {
            yyjson_val *vn = OBJ_GET(ri, "venueNames");
            size_t i, m; yyjson_val *k, *v;
            yyjson_obj_foreach(vn, i, m, k, v) {
                entries++;
                str_b += yyjson_get_len(k) + yyjson_get_len(v);
            }
        }
        yyjson_doc_free(doc);
    }
    printf("iters=%" PRIu64 " entries=%" PRIu64 " perfs=%" PRIu64 " prices=%" PRIu64 " scats=%" PRIu64 " areas=%" PRIu64 " str_b=%" PRIu64 " id_sum=%016" PRIx64 "\n",
           iters, entries, perfs, prices, scats, areas, str_b, id_sum);
    return 0;
}

static void sum_indices(yyjson_val *arr, uint64_t *isum) {
    yyjson_val *a = yyjson_arr_get_first(arr);
    yyjson_val *b = unsafe_yyjson_get_next(a);
    *isum += yyjson_get_uint(a) + yyjson_get_uint(b);
}

static void sum_urls(yyjson_val *arr, uint64_t *ecnt, uint64_t *isum, uint64_t *sb) {
    size_t i, m; yyjson_val *u;
    yyjson_arr_foreach(arr, i, m, u) {
        (*ecnt)++;
        yyjson_obj_iter ui = yyjson_obj_iter_with(u);
        *sb += yyjson_get_len(OBJ_GET(ui, "url"));
        *sb += yyjson_get_len(OBJ_GET(ui, "expanded_url"));
        *sb += yyjson_get_len(OBJ_GET(ui, "display_url"));
        sum_indices(OBJ_GET(ui, "indices"), isum);
    }
}

static void sum_user(yyjson_val *u, uint64_t *ecnt, uint64_t *isum, uint64_t *sb) {
    yyjson_obj_iter ui = yyjson_obj_iter_with(u);
    yyjson_val *v;
    *isum += yyjson_get_uint(OBJ_GET(ui, "id"));
    add_u64_str(OBJ_GET(ui, "id_str"), isum);
    *sb += yyjson_get_len(OBJ_GET(ui, "name"));
    *sb += yyjson_get_len(OBJ_GET(ui, "screen_name"));
    *sb += yyjson_get_len(OBJ_GET(ui, "location"));
    *sb += yyjson_get_len(OBJ_GET(ui, "description"));
    if ((v = OBJ_GET(ui, "url")) && yyjson_is_str(v)) *sb += yyjson_get_len(v);
    {
        yyjson_obj_iter uei = yyjson_obj_iter_with(OBJ_GET(ui, "entities"));
        if ((v = OBJ_GET(uei, "url")) && yyjson_is_obj(v)) {
            yyjson_obj_iter uui = yyjson_obj_iter_with(v);
            sum_urls(OBJ_GET(uui, "urls"), ecnt, isum, sb);
        }
        yyjson_obj_iter udi = yyjson_obj_iter_with(OBJ_GET(uei, "description"));
        sum_urls(OBJ_GET(udi, "urls"), ecnt, isum, sb);
    }
    if (yyjson_get_bool(OBJ_GET(ui, "protected"))) *isum += 32;
    *isum += yyjson_get_uint(OBJ_GET(ui, "followers_count"));
    *isum += yyjson_get_uint(OBJ_GET(ui, "friends_count"));
    *isum += yyjson_get_uint(OBJ_GET(ui, "listed_count"));
    *sb += yyjson_get_len(OBJ_GET(ui, "created_at"));
    *isum += yyjson_get_uint(OBJ_GET(ui, "favourites_count"));
    if ((v = OBJ_GET(ui, "utc_offset")) && yyjson_is_int(v)) *isum += (uint64_t)(int64_t)yyjson_get_sint(v);
    if ((v = OBJ_GET(ui, "time_zone")) && yyjson_is_str(v)) *sb += yyjson_get_len(v);
    if (yyjson_get_bool(OBJ_GET(ui, "geo_enabled"))) *isum += 64;
    if (yyjson_get_bool(OBJ_GET(ui, "verified"))) *isum += 128;
    *isum += yyjson_get_uint(OBJ_GET(ui, "statuses_count"));
    *isum += lang_id(OBJ_GET(ui, "lang"));
    if (yyjson_get_bool(OBJ_GET(ui, "contributors_enabled"))) *isum += 256;
    if (yyjson_get_bool(OBJ_GET(ui, "is_translator"))) *isum += 512;
    if (yyjson_get_bool(OBJ_GET(ui, "is_translation_enabled"))) *isum += 1024;
    add_hex_color(OBJ_GET(ui, "profile_background_color"), isum);
    *sb += yyjson_get_len(OBJ_GET(ui, "profile_background_image_url"));
    *sb += yyjson_get_len(OBJ_GET(ui, "profile_background_image_url_https"));
    if (yyjson_get_bool(OBJ_GET(ui, "profile_background_tile"))) *isum += 2048;
    *sb += yyjson_get_len(OBJ_GET(ui, "profile_image_url"));
    *sb += yyjson_get_len(OBJ_GET(ui, "profile_image_url_https"));
    if ((v = OBJ_GET(ui, "profile_banner_url")) && yyjson_is_str(v)) *sb += yyjson_get_len(v);
    add_hex_color(OBJ_GET(ui, "profile_link_color"), isum);
    add_hex_color(OBJ_GET(ui, "profile_sidebar_border_color"), isum);
    add_hex_color(OBJ_GET(ui, "profile_sidebar_fill_color"), isum);
    add_hex_color(OBJ_GET(ui, "profile_text_color"), isum);
    if (yyjson_get_bool(OBJ_GET(ui, "profile_use_background_image"))) *isum += 4096;
    if (yyjson_get_bool(OBJ_GET(ui, "default_profile"))) *isum += 8192;
    if (yyjson_get_bool(OBJ_GET(ui, "default_profile_image"))) *isum += 16384;
    if (yyjson_get_bool(OBJ_GET(ui, "following"))) *isum += 32768;
    if (yyjson_get_bool(OBJ_GET(ui, "follow_request_sent"))) *isum += 65536;
    if (yyjson_get_bool(OBJ_GET(ui, "notifications"))) *isum += 131072;
}

static void sum_size(yyjson_val *sv, uint64_t *isum) {
    yyjson_obj_iter zi = yyjson_obj_iter_with(sv);
    *isum += yyjson_get_uint(OBJ_GET(zi, "w"));
    *isum += yyjson_get_uint(OBJ_GET(zi, "h"));
}

static void sum_entities(yyjson_val *ent, uint64_t *ecnt, uint64_t *isum, uint64_t *sb) {
    yyjson_obj_iter ei = yyjson_obj_iter_with(ent);
    size_t i, m;
    yyjson_val *item;
    yyjson_val *v;
    yyjson_arr_foreach(OBJ_GET(ei, "hashtags"), i, m, item) {
        (*ecnt)++;
        yyjson_obj_iter hi = yyjson_obj_iter_with(item);
        *sb += yyjson_get_len(OBJ_GET(hi, "text"));
        sum_indices(OBJ_GET(hi, "indices"), isum);
    }
    sum_urls(OBJ_GET(ei, "urls"), ecnt, isum, sb);
    yyjson_arr_foreach(OBJ_GET(ei, "user_mentions"), i, m, item) {
        (*ecnt)++;
        yyjson_obj_iter umi = yyjson_obj_iter_with(item);
        *sb += yyjson_get_len(OBJ_GET(umi, "screen_name"));
        *sb += yyjson_get_len(OBJ_GET(umi, "name"));
        *isum += yyjson_get_uint(OBJ_GET(umi, "id"));
        add_u64_str(OBJ_GET(umi, "id_str"), isum);
        sum_indices(OBJ_GET(umi, "indices"), isum);
    }
    if ((v = OBJ_GET(ei, "media")) && yyjson_is_arr(v)) {
        yyjson_arr_foreach(v, i, m, item) {
            (*ecnt)++;
            yyjson_obj_iter mi = yyjson_obj_iter_with(item);
            yyjson_val *mv;
            *isum += yyjson_get_uint(OBJ_GET(mi, "id"));
            add_u64_str(OBJ_GET(mi, "id_str"), isum);
            sum_indices(OBJ_GET(mi, "indices"), isum);
            *sb += yyjson_get_len(OBJ_GET(mi, "media_url"));
            *sb += yyjson_get_len(OBJ_GET(mi, "media_url_https"));
            *sb += yyjson_get_len(OBJ_GET(mi, "url"));
            *sb += yyjson_get_len(OBJ_GET(mi, "display_url"));
            *sb += yyjson_get_len(OBJ_GET(mi, "expanded_url"));
            *sb += yyjson_get_len(OBJ_GET(mi, "type"));
            {
                yyjson_obj_iter szi = yyjson_obj_iter_with(OBJ_GET(mi, "sizes"));
                sum_size(OBJ_GET(szi, "medium"), isum);
                sum_size(OBJ_GET(szi, "small"), isum);
                sum_size(OBJ_GET(szi, "thumb"), isum);
                sum_size(OBJ_GET(szi, "large"), isum);
            }
            if ((mv = OBJ_GET(mi, "source_status_id")) && yyjson_is_uint(mv)) *isum += yyjson_get_uint(mv);
            if ((mv = OBJ_GET(mi, "source_status_id_str")) && yyjson_is_str(mv)) add_u64_str(mv, isum);
        }
    }
}

static void sum_status(yyjson_val *s, uint64_t *scnt, uint64_t *ecnt, uint64_t *isum, uint64_t *sb) {
    (*scnt)++;
    yyjson_obj_iter si = yyjson_obj_iter_with(s);
    yyjson_val *v;
    {
        yyjson_obj_iter mdi = yyjson_obj_iter_with(OBJ_GET(si, "metadata"));
        *isum += lang_id(OBJ_GET(mdi, "iso_language_code"));
    }
    *sb += yyjson_get_len(OBJ_GET(si, "created_at"));
    *isum += yyjson_get_uint(OBJ_GET(si, "id"));
    add_u64_str(OBJ_GET(si, "id_str"), isum);
    *sb += yyjson_get_len(OBJ_GET(si, "text"));
    *sb += yyjson_get_len(OBJ_GET(si, "source"));
    if (yyjson_get_bool(OBJ_GET(si, "truncated"))) *isum += 1;
    if ((v = OBJ_GET(si, "in_reply_to_status_id")) && yyjson_is_uint(v)) *isum += yyjson_get_uint(v);
    if ((v = OBJ_GET(si, "in_reply_to_status_id_str")) && yyjson_is_str(v)) add_u64_str(v, isum);
    if ((v = OBJ_GET(si, "in_reply_to_user_id")) && yyjson_is_uint(v)) *isum += yyjson_get_uint(v);
    if ((v = OBJ_GET(si, "in_reply_to_user_id_str")) && yyjson_is_str(v)) add_u64_str(v, isum);
    if ((v = OBJ_GET(si, "in_reply_to_screen_name")) && yyjson_is_str(v)) *sb += yyjson_get_len(v);
    sum_user(OBJ_GET(si, "user"), ecnt, isum, sb);
    yyjson_val *rt = OBJ_GET(si, "retweeted_status");
    *isum += yyjson_get_uint(OBJ_GET(si, "retweet_count"));
    *isum += yyjson_get_uint(OBJ_GET(si, "favorite_count"));
    sum_entities(OBJ_GET(si, "entities"), ecnt, isum, sb);
    if (yyjson_get_bool(OBJ_GET(si, "favorited"))) *isum += 2;
    if (yyjson_get_bool(OBJ_GET(si, "retweeted"))) *isum += 4;
    if ((v = OBJ_GET(si, "possibly_sensitive")) && yyjson_is_bool(v)) *isum += yyjson_get_bool(v) ? 8 : 16;
    *isum += lang_id(OBJ_GET(si, "lang"));
    if (rt && yyjson_is_obj(rt)) {
        sum_status(rt, scnt, ecnt, isum, sb);
    }
}

static int run_typed_twitter(const uint8_t *buf, size_t len, uint64_t iters, const yyjson_alc *alc) {
    uint64_t scnt = 0, ecnt = 0, isum = 0, sb = 0;
    const uint8_t *volatile pbuf = buf;
    for (uint64_t it = 0; it < iters; it++) {
        yyjson_read_err err;
        yyjson_doc *doc = yyjson_read_opts((char *)pbuf, len, 0, alc, &err);
        if (!doc) { fprintf(stderr, "yyjson error: %s\n", err.msg); return 1; }
        yyjson_obj_iter ri = yyjson_obj_iter_with(yyjson_doc_get_root(doc));
        size_t i, m; yyjson_val *s;
        yyjson_arr_foreach(OBJ_GET(ri, "statuses"), i, m, s) {
            sum_status(s, &scnt, &ecnt, &isum, &sb);
        }
        yyjson_obj_iter smi = yyjson_obj_iter_with(OBJ_GET(ri, "search_metadata"));
        float ci = (float)yyjson_get_num(OBJ_GET(smi, "completed_in"));
        isum += (uint64_t)f32_to_bits(ci);
        isum += yyjson_get_uint(OBJ_GET(smi, "max_id"));
        add_u64_str(OBJ_GET(smi, "max_id_str"), &isum);
        sb += yyjson_get_len(OBJ_GET(smi, "next_results"));
        sb += yyjson_get_len(OBJ_GET(smi, "query"));
        sb += yyjson_get_len(OBJ_GET(smi, "refresh_url"));
        isum += yyjson_get_uint(OBJ_GET(smi, "count"));
        isum += yyjson_get_uint(OBJ_GET(smi, "since_id"));
        add_u64_str(OBJ_GET(smi, "since_id_str"), &isum);
        yyjson_doc_free(doc);
    }
    printf("iters=%" PRIu64 " statuses=%" PRIu64 " entities=%" PRIu64 " str_b=%" PRIu64 " isum=%016" PRIx64 "\n",
           iters, scnt, ecnt, sb, isum);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: yyjson-bench <mode> <path> <iters>\n");
        return 2;
    }
    const char *mode = argv[1];
    const char *path = argv[2];
    uint64_t iters = strtoull(argv[3], NULL, 10);
    if (iters == 0) { fprintf(stderr, "error: iters must be >= 1\n"); return 2; }
    size_t len = 0;
    uint8_t *buf = read_file(path, &len);
    if (!buf) { fprintf(stderr, "io error\n"); return 1; }
    int use_pool = 0;
    const char *base_mode = mode;
    if (strcmp(mode, "dom-notrim") == 0) {
#ifdef __GLIBC__
        mallopt(M_TRIM_THRESHOLD, -1);
        mallopt(M_MMAP_THRESHOLD, 64 * 1024 * 1024);
#endif
        base_mode = "dom";
    } else if (strcmp(mode, "dom-pool") == 0) {
        use_pool = 1;
        base_mode = "dom";
    } else if (strcmp(mode, "typed-canada-pool") == 0) {
        use_pool = 1;
        base_mode = "typed-canada";
    } else if (strcmp(mode, "typed-citm-pool") == 0) {
        use_pool = 1;
        base_mode = "typed-citm";
    } else if (strcmp(mode, "typed-twitter-pool") == 0) {
        use_pool = 1;
        base_mode = "typed-twitter";
    }

    void *pool_mem = NULL;
    yyjson_alc pool_alc;
    const yyjson_alc *alc = NULL;
    if (use_pool) {
        size_t max_mem = yyjson_read_max_memory_usage(len, 0);
        pool_mem = malloc(max_mem);
        if (!pool_mem || !yyjson_alc_pool_init(&pool_alc, pool_mem, max_mem)) {
            fprintf(stderr, "pool init error\n");
            free(pool_mem);
            free(buf);
            return 1;
        }
        alc = &pool_alc;
    }

    int rc = 0;
    if (strcmp(base_mode, "dom") == 0) {
        Stats st = {0};
        const uint8_t *volatile pbuf = buf;
        for (uint64_t it = 0; it < iters; it++) {
            yyjson_read_err err;
            yyjson_doc *doc = yyjson_read_opts((char *)pbuf, len, 0, alc, &err);
            if (!doc) { fprintf(stderr, "yyjson error at %zu: %s\n", err.pos, err.msg); rc = 1; break; }
            walk_val(yyjson_doc_get_root(doc), &st);
            yyjson_doc_free(doc);
        }
        if (rc == 0) {
            printf("iters=%" PRIu64 " objs=%" PRIu64 " arrs=%" PRIu64 " keys=%" PRIu64 " strs=%" PRIu64 " nums=%" PRIu64 " trues=%" PRIu64 " falses=%" PRIu64 " nulls=%" PRIu64 " key_bytes=%" PRIu64 " str_bytes=%" PRIu64 " key_hash=%016" PRIx64 " str_hash=%016" PRIx64 " num_bits_sum=%016" PRIx64 "\n",
                   iters, st.objs, st.arrs, st.keys, st.strs, st.nums, st.trues, st.falses, st.nulls, st.key_bytes, st.str_bytes, st.key_hash, st.str_hash, st.num_bits);
        }
    } else if (strcmp(base_mode, "typed-canada") == 0) {
        rc = run_typed_canada(buf, len, iters, alc);
    } else if (strcmp(base_mode, "typed-citm") == 0) {
        rc = run_typed_citm(buf, len, iters, alc);
    } else if (strcmp(base_mode, "typed-twitter") == 0) {
        rc = run_typed_twitter(buf, len, iters, alc);
    } else {
        fprintf(stderr, "unknown mode: %s\n", mode);
        rc = 2;
    }
    free(pool_mem);
    free(buf);
    return rc;
}
