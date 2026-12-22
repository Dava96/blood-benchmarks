#include "driver.h"
#include <inttypes.h>
#include <stdarg.h>
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/log.h>

// RFC 9043 sections 4.6.8-9 require 0/0 for an unknown sample aspect
// ratio. FFmpeg 9.1 warns once per slice for its own output with that
// value. Accept only those four warnings. A codec error is fatal even
// when AV_EF_EXPLODE still returns a concealed picture.
static unsigned unknown_aspects;
static void check_log(void *context, int level, const char *fmt, va_list args) {
    if (level > AV_LOG_WARNING) return;
    if (level == AV_LOG_WARNING && !strcmp(fmt, "ignoring invalid SAR: %u/%u\n")) {
        CHECK(va_arg(args, int) == 0);
        CHECK(va_arg(args, int) == 0);
        ++unknown_aspects;
        return;
    }
    av_log_default_callback(context, level, fmt, args);
    exit(1);
}

// The input is owned by main through the end of the call. Giving FFmpeg
// references to that storage avoids copies in av_frame_ref and av_packet_ref.
static void keep_input(void *opaque, uint8_t *data) {
    (void)opaque;
    (void)data;
}

static AVBufferRef *borrow(Buffer in) {
    AVBufferRef *ref = av_buffer_create(in.data, in.len + AV_INPUT_BUFFER_PADDING_SIZE,
                                        keep_input, NULL, AV_BUFFER_FLAG_READONLY);
    CHECK(ref);
    return ref;
}

static Buffer owned_copy(const uint8_t *src, int size) {
    CHECK(size > 0);
    uint8_t *p = malloc(size);
    CHECK(p);
    memcpy(p, src, size);
    return (Buffer){p, (size_t)size};
}

static Buffer convert(int encode, int w, int h, Buffer in, Buffer *config, AVPacket **output) {
    const AVCodec *codec = encode ? avcodec_find_encoder(AV_CODEC_ID_FFV1)
                                  : avcodec_find_decoder(AV_CODEC_ID_FFV1);
    CHECK(codec);
    AVCodecContext *c = avcodec_alloc_context3(codec);
    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    CHECK(c && frame && packet);

    c->width = w;
    c->height = h;
    c->thread_count = 1;
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->time_base = (AVRational){1, 60};
    if (encode) {
        c->level = 3;
        c->gop_size = 1;
        c->slices = 4;
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER | AV_CODEC_FLAG_BITEXACT;
        CHECK(av_opt_set(c->priv_data, "coder", "range_def", 0) == 0);
        CHECK(av_opt_set_int(c->priv_data, "context", 0, 0) == 0);
        CHECK(av_opt_set_int(c->priv_data, "slicecrc", 1, 0) == 0);
    } else {
        c->err_recognition = AV_EF_CRCCHECK | AV_EF_EXPLODE;
        c->extradata = av_mallocz(config->len + AV_INPUT_BUFFER_PADDING_SIZE);
        CHECK(c->extradata);
        memcpy(c->extradata, config->data, config->len);
        c->extradata_size = (int)config->len;
    }
    CHECK(avcodec_open2(c, codec, NULL) == 0);
    Buffer out;
    if (encode) {
        frame->width = w;
        frame->height = h;
        frame->format = c->pix_fmt;
        frame->pts = 0;
        frame->sample_aspect_ratio = (AVRational){0, 0};
        CHECK(in.len == (size_t)w * h * 3 / 2);
        CHECK(av_image_fill_arrays(frame->data, frame->linesize, in.data,
                                   c->pix_fmt, w, h, 1) == (int)in.len);
        frame->buf[0] = borrow(in);
        CHECK(avcodec_send_frame(c, frame) == 0);
        CHECK(avcodec_receive_packet(c, packet) == 0 && (packet->flags & AV_PKT_FLAG_KEY));
        CHECK(packet->buf && packet->size > 0);
        // The returned packet already owns its bytes. Keep it for the caller.
        out = (Buffer){packet->data, (size_t)packet->size};
        *output = packet;
        packet = NULL;
        *config = owned_copy(c->extradata, c->extradata_size);
    } else {
        packet->buf = borrow(in);
        packet->data = in.data;
        packet->size = (int)in.len;
        CHECK(avcodec_send_packet(c, packet) == 0);
        CHECK(avcodec_receive_frame(c, frame) == 0);
        CHECK(unknown_aspects == 4);
        CHECK(frame->width == w && frame->height == h && frame->format == AV_PIX_FMT_YUV420P);
        CHECK(!frame->decode_error_flags && !(frame->flags & AV_FRAME_FLAG_CORRUPT));
        int n = w * h * 3 / 2;
        out = (Buffer){malloc(n), (size_t)n};
        CHECK(out.data);
        CHECK(av_image_copy_to_buffer(out.data, n, (const uint8_t *const *)frame->data,
                                      frame->linesize, frame->format, w, h, 1) == n);
    }
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&c);
    return out;
}

int main(int argc, char **argv) {
    CHECK(argc == 7);
    av_log_set_callback(check_log);
    int encode = !strcmp(argv[1], "ffv1-encode");
    CHECK(encode || !strcmp(argv[1], "ffv1-decode"));
    int w = number(argv[5]), h = number(argv[6]);
    CHECK(w >= 16 && h >= 16 && w <= 4096 && h <= 4096 && w % 4 == 0 && h % 4 == 0);
    Buffer in = read_file(argv[2], AV_INPUT_BUFFER_PADDING_SIZE);
    Buffer config = {0};
    if (!encode) config = read_file(argv[4], 0);
    AVPacket *output = NULL;
    uint64_t start = now_ns();
    Buffer out = convert(encode, w, h, in, &config, &output);
    uint64_t elapsed = now_ns() - start;
    write_file(argv[3], out);
    if (encode) write_file(argv[4], config);
    printf("%" PRIu64 "\n", elapsed);
    free(config.data);
    free(in.data);
    if (encode) av_packet_free(&output);
    else free(out.data);
    return 0;
}
