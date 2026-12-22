#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <png.h>
#include <jpeglib.h>
#include <webp/decode.h>
#include <webp/encode.h>

static uint64_t fnv1a_bytes(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)sz + 1);
    if (!buf) exit(2);
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) exit(2);
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static void write_file(const char *path, const uint8_t *p, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(5); }
    if (n > 0 && fwrite(p, 1, n, f) != n) exit(5);
    fclose(f);
}

typedef struct { const uint8_t *data; size_t len; size_t pos; } MemReader;
static void png_read_mem(png_structp p, png_bytep out, size_t n) {
    MemReader *r = (MemReader *)png_get_io_ptr(p);
    if (r->pos + n > r->len) png_error(p, "eof");
    memcpy(out, r->data + r->pos, n);
    r->pos += n;
}
typedef struct { uint8_t *buf; size_t len; size_t cap; } MemWriter;
static void png_write_mem(png_structp p, png_bytep in, size_t n) {
    MemWriter *w = (MemWriter *)png_get_io_ptr(p);
    if (w->len + n > w->cap) {
        size_t nc = w->cap ? w->cap * 2 : 65536;
        while (nc < w->len + n) nc *= 2;
        w->buf = realloc(w->buf, nc);
        w->cap = nc;
    }
    memcpy(w->buf + w->len, in, n);
    w->len += n;
}
static void png_flush_mem(png_structp p) { (void)p; }

static uint8_t *decode_png_rgba(const uint8_t *data, size_t len, uint32_t *ow, uint32_t *oh, uint8_t *reuse) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) { png_destroy_read_struct(&png, &info, NULL); return NULL; }
    MemReader mr = { data, len, 0 };
    png_set_read_fn(png, &mr, png_read_mem);
    png_read_info(png, info);
    uint32_t w = png_get_image_width(png, info);
    uint32_t h = png_get_image_height(png, info);
    int ct = png_get_color_type(png, info);
    int bd = png_get_bit_depth(png, info);
    if (bd == 16) png_set_strip_16(png);
    if (ct == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (ct == PNG_COLOR_TYPE_GRAY && bd < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (ct == PNG_COLOR_TYPE_RGB || ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xff, PNG_FILLER_AFTER);
    if (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);
    png_read_update_info(png, info);
    uint8_t *dst = reuse ? reuse : malloc((size_t)w * h * 4);
    png_bytep *rows = malloc(sizeof(png_bytep) * h);
    for (uint32_t y = 0; y < h; y++) rows[y] = dst + (size_t)y * w * 4;
    png_read_image(png, rows);
    png_read_end(png, NULL);
    free(rows);
    png_destroy_read_struct(&png, &info, NULL);
    *ow = w; *oh = h;
    return dst;
}

static int is_opaque_rgba(const uint8_t *rgba, uint32_t w, uint32_t h) {
    size_t npix = (size_t)w * (size_t)h;
    for (size_t i = 0; i < npix; i++) {
        if (rgba[i * 4 + 3] != 255) return 0;
    }
    return 1;
}

static uint8_t *encode_png_impl(const uint8_t *rgba, uint32_t w, uint32_t h, int strip_opaque_alpha, size_t *out_len) {
    int strip = strip_opaque_alpha && is_opaque_rgba(rgba, w, h);
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) { png_destroy_write_struct(&png, &info); return NULL; }
    MemWriter mw = { NULL, 0, 0 };
    png_set_write_fn(png, &mw, png_write_mem, png_flush_mem);
    png_set_IHDR(png, info, w, h, 8, strip ? PNG_COLOR_TYPE_RGB : PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    if (strip) png_set_filler(png, 0, PNG_FILLER_AFTER);
    png_bytep *rows = malloc(sizeof(png_bytep) * h);
    for (uint32_t y = 0; y < h; y++) rows[y] = (png_bytep)(rgba + (size_t)y * w * 4);
    png_write_image(png, rows);
    png_write_end(png, NULL);
    free(rows);
    png_destroy_write_struct(&png, &info);
    *out_len = mw.len;
    return mw.buf;
}

static uint8_t *encode_png_rgba(const uint8_t *rgba, uint32_t w, uint32_t h, size_t *out_len) {
    return encode_png_impl(rgba, w, h, 0, out_len);
}

static uint8_t *decode_jpeg_rgba(const uint8_t *data, size_t len, uint32_t *ow, uint32_t *oh, uint8_t *reuse) {
    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (unsigned long)len);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_EXT_RGBA;
    jpeg_start_decompress(&cinfo);
    uint32_t w = cinfo.output_width, h = cinfo.output_height;
    uint8_t *dst = reuse ? reuse : malloc((size_t)w * h * 4);
    while (cinfo.output_scanline < h) {
        JSAMPROW row = dst + (size_t)cinfo.output_scanline * w * 4;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    *ow = w; *oh = h;
    return dst;
}

static uint8_t *encode_jpeg_rgba(const uint8_t *rgba, uint32_t w, uint32_t h, int quality, int sub420, size_t *out_len) {
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);
    unsigned char *mem = NULL;
    unsigned long mlen = 0;
    jpeg_mem_dest(&cinfo, &mem, &mlen);
    cinfo.image_width = w;
    cinfo.image_height = h;
    cinfo.input_components = 4;
    cinfo.in_color_space = JCS_EXT_RGBA;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    if (!sub420) {
        cinfo.comp_info[0].h_samp_factor = 1;
        cinfo.comp_info[0].v_samp_factor = 1;
    }
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < h) {
        JSAMPROW row = (JSAMPROW)(rgba + (size_t)cinfo.next_scanline * w * 4);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    *out_len = (size_t)mlen;
    return mem;
}

static uint8_t *decode_webp_rgba(const uint8_t *data, size_t len, uint32_t *ow, uint32_t *oh, uint8_t *reuse) {
    int w = 0, h = 0;
    if (!WebPGetInfo(data, len, &w, &h)) return NULL;
    size_t sz = (size_t)w * h * 4;
    uint8_t *dst = reuse ? reuse : malloc(sz);
    if (!WebPDecodeRGBAInto(data, len, dst, sz, w * 4)) {
        if (!reuse) free(dst);
        return NULL;
    }
    *ow = (uint32_t)w; *oh = (uint32_t)h;
    return dst;
}

static uint8_t *decode_any(const uint8_t *data, size_t len, uint32_t *ow, uint32_t *oh, uint8_t *reuse) {
    if (len >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')
        return decode_png_rgba(data, len, ow, oh, reuse);
    if (len >= 2 && data[0] == 0xff && data[1] == 0xd8)
        return decode_jpeg_rgba(data, len, ow, oh, reuse);
    if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0)
        return decode_webp_rgba(data, len, ow, oh, reuse);
    return NULL;
}

// Deterministic synthetic corpus generator (no external copyrighted images).
static void gen_corpus(const char *dir) {
    uint32_t w = 3840, h = 2160;
    size_t n = (size_t)w * h * 4;
    uint8_t *photo = malloc(n);
    uint8_t *ui = malloc(n);
    uint64_t rng = 0x9e3779b97f4a7c15ULL;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            size_t o = ((size_t)y * w + x) * 4;
            rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
            int noise = (int)((rng * 0x2545F4914F6CDD1DULL) >> 59) - 16;
            int r = (int)((x * 200) / w + (y * 55) / h) + (int)(28.0 * sin(x * 0.017) * cos(y * 0.013)) + noise / 2;
            int g = (int)((y * 190) / h + (x * 40) / w) + (int)(24.0 * cos(x * 0.011 + y * 0.009)) + noise / 2;
            int b = 220 - (int)((x * 110) / w + (y * 90) / h) + (int)(20.0 * sin((x - y) * 0.007)) + noise / 2;
            photo[o+0] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
            photo[o+1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
            photo[o+2] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
            photo[o+3] = 255;
            // Flat UI card layout with crisp borders and small repeated icons
            uint32_t tx = x % 480, ty = y % 270;
            uint8_t ur = 24, ug = 26, ub = 31;
            if (tx >= 16 && tx < 464 && ty >= 16 && ty < 254) {
                ur = 36; ug = 39; ub = 46;
                if (tx == 16 || tx == 463 || ty == 16 || ty == 253) { ur = 72; ug = 78; ub = 92; }
                else if (ty < 56) { ur = 48; ug = 52; ub = 62; }
                else if (tx >= 32 && tx < 200 && ((ty / 8) % 2 == 0) && ((tx / 6) % 3 != 0)) { ur = 210; ug = 216; ub = 228; }
            }
            ui[o+0] = ur; ui[o+1] = ug; ui[o+2] = ub; ui[o+3] = 255;
        }
    }
    char p[512]; size_t sz = 0; uint8_t *enc = NULL;
    snprintf(p, sizeof(p), "%s/photo_4k.png", dir); enc = encode_png_rgba(photo, w, h, &sz); write_file(p, enc, sz); free(enc);
    snprintf(p, sizeof(p), "%s/ui_4k.png", dir); enc = encode_png_rgba(ui, w, h, &sz); write_file(p, enc, sz); free(enc);
    snprintf(p, sizeof(p), "%s/photo_4k_420_q85.jpg", dir); enc = encode_jpeg_rgba(photo, w, h, 85, 1, &sz); write_file(p, enc, sz); free(enc);
    snprintf(p, sizeof(p), "%s/photo_4k_444_q85.jpg", dir); enc = encode_jpeg_rgba(photo, w, h, 85, 0, &sz); write_file(p, enc, sz); free(enc);
    snprintf(p, sizeof(p), "%s/photo_4k_vp8_q80.webp", dir); sz = WebPEncodeRGBA(photo, (int)w, (int)h, (int)w * 4, 80.0f, &enc); write_file(p, enc, sz); WebPFree(enc);
    snprintf(p, sizeof(p), "%s/ui_4k_vp8l.webp", dir); sz = WebPEncodeLosslessRGBA(ui, (int)w, (int)h, (int)w * 4, &enc); write_file(p, enc, sz); WebPFree(enc);
    uint8_t hdr[8] = { (uint8_t)(w & 0xff), (uint8_t)((w >> 8) & 0xff), (uint8_t)((w >> 16) & 0xff), (uint8_t)((w >> 24) & 0xff),
                       (uint8_t)(h & 0xff), (uint8_t)((h >> 8) & 0xff), (uint8_t)((h >> 16) & 0xff), (uint8_t)((h >> 24) & 0xff) };
    size_t raw_sz = (size_t)w * h * 4;
    for (int k = 0; k < 2; k++) {
        snprintf(p, sizeof(p), "%s/%s.rgba", dir, k == 0 ? "photo_4k" : "ui_4k");
        FILE *rf = fopen(p, "wb"); if (!rf) exit(5);
        if (fwrite(hdr, 1, 8, rf) != 8 || fwrite(k == 0 ? photo : ui, 1, raw_sz, rf) != raw_sz) exit(5);
        fclose(rf);
    }
    free(photo); free(ui);
    fprintf(stderr, "generated 6 synthetic 4K images + 2 raw .rgba in %s\n", dir);
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "gen") == 0) { gen_corpus(argv[2]); return 0; }
    if (argc == 4 && strcmp(argv[1], "diff") == 0) {
        size_t na = 0, nb = 0;
        uint8_t *a = read_file(argv[2], &na);
        uint8_t *b = read_file(argv[3], &nb);
        if (na != nb) { printf("len_mismatch %zu %zu\n", na, nb); return 1; }
        int maxd = 0; uint64_t sse = 0;
        for (size_t i = 0; i < na; i++) {
            int d = (int)a[i] - (int)b[i]; if (d < 0) d = -d;
            if (d > maxd) maxd = d;
            sse += (uint64_t)(d * d);
        }
        double psnr = sse == 0 ? 999.99 : 10.0 * log10((255.0 * 255.0 * (double)na) / (double)sse);
        printf("maxd=%d psnr=%.2f sse=%llu n=%zu\n", maxd, psnr, (unsigned long long)sse, na);
        return 0;
    }
    if (argc < 5) { fprintf(stderr, "usage: cimg MODE ITERS DUMP FILE\n"); return 1; }
    const char *mode = argv[1];
    int iters = atoi(argv[2]);
    const char *dump = argv[3];
    size_t len = 0;
    uint8_t *data = read_file(argv[4], &len);

    if (strcmp(mode, "dec") == 0 || strcmp(mode, "dec_lossy") == 0 || strcmp(mode, "dec_fresh") == 0) {
        uint8_t *reuse = strcmp(mode, "dec_fresh") == 0 ? NULL : malloc(67108864ULL);
        if (reuse) memset(reuse, 1, 67108864ULL);
        uint32_t w = 0, h = 0;
        size_t nbytes = 0;
        uint64_t digest = 0;
        for (int it = 0; it < iters; it++) {
            uint8_t *pix = decode_any(data, len, &w, &h, reuse);
            if (!pix) return 3;
            nbytes = (size_t)w * h * 4;
            if (it == 0) {
                if (strcmp(mode, "dec_lossy") != 0) digest = fnv1a_bytes(pix, nbytes);
                if (strcmp(dump, "-") != 0) write_file(dump, pix, nbytes);
            }
            if (!reuse) free(pix);
        }
        if (reuse) free(reuse);
        if (strcmp(mode, "dec_lossy") == 0) printf("ok w=%u h=%u bytes=%zu\n", w, h, nbytes);
        else printf("ok w=%u h=%u bytes=%zu fnv=%016llx\n", w, h, nbytes, (unsigned long long)digest);
        return 0;
    }

    uint32_t w = 0, h = 0;
    uint8_t *rgba = NULL;
    int free_rgba = 0;
    if (len >= 8) {
        uint32_t rw = (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
        uint32_t rh = (uint32_t)data[4] | ((uint32_t)data[5] << 8) | ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
        if (rw > 0 && rh > 0 && (size_t)rw * (size_t)rh * 4 + 8 == len) {
            w = rw; h = rh; rgba = data + 8;
        }
    }
    if (!rgba) { rgba = decode_any(data, len, &w, &h, NULL); free_rgba = 1; }
    if (!rgba) return 3;
    size_t out_len = 0;
    for (int it = 0; it < iters; it++) {
        uint8_t *enc = NULL;
        int is_webp = 0;
        /* Match pkg/image's opaque-alpha auto-strip to RGB8 on enc_png; use enc_png_rgba for forced RGBA8. */
        if (strcmp(mode, "enc_png") == 0) enc = encode_png_impl(rgba, w, h, 1, &out_len);
        else if (strcmp(mode, "enc_png_rgba") == 0) enc = encode_png_rgba(rgba, w, h, &out_len);
        else if (strcmp(mode, "enc_jpg85") == 0) enc = encode_jpeg_rgba(rgba, w, h, 85, 0, &out_len);
        else if (strcmp(mode, "enc_jpg420_85") == 0) enc = encode_jpeg_rgba(rgba, w, h, 85, 1, &out_len);
        else if (strcmp(mode, "enc_webp") == 0) { out_len = WebPEncodeLosslessRGBA(rgba, (int)w, (int)h, (int)w * 4, &enc); is_webp = 1; }
        else return 1;
        if (!enc) return 4;
        if (it == 0 && strcmp(dump, "-") != 0) write_file(dump, enc, out_len);
        if (is_webp) WebPFree(enc); else free(enc);
    }
    fprintf(stderr, "mode=%s w=%u h=%u out=%zu\n", mode, w, h, out_len);
    printf("ok w=%u h=%u\n", w, h);
    if (free_rgba) free(rgba);
    free(data);
    return 0;
}