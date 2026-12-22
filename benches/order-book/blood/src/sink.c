/* Outbound 4096-report chunk buffer bridging `order_book_core.ReportSink` to
 * the harness `me_transport_t->push` function pointer. */
#include <stddef.h>
#include <stdint.h>
#include "cpu_pause.h"
#include "matching_engine_api.h"

#ifndef OB_OUT_CAP
#define OB_OUT_CAP 4096u
#endif

static int (*g_push)(void *, const me_report_t *) = NULL;
static void *g_sink = NULL;
static _Alignas(64) me_report_t g_out[OB_OUT_CAP];
static uint32_t g_out_len = 0;

void ob_buf_set(const me_transport_t *t, void *s) {
    g_out_len = 0;
    g_push = t ? t->push : NULL;
    g_sink = s;
}

__attribute__((noinline, cold))
void ob_buf_flush(void) {
    uint32_t count = g_out_len;
    if (count == 0) {
        return;
    }
    g_out_len = 0;
    int (*push_fn)(void *, const me_report_t *) = g_push;
    if (push_fn == NULL) {
        return;
    }
    void *sink = g_sink;
    for (uint32_t i = 0; i < count; ++i) {
        while (!push_fn(sink, &g_out[i])) {
            ob_cpu_pause();
        }
    }
}

void ob_buf_push(const me_report_t *r) {
    if (__builtin_expect(r == NULL, 0)) {
        return;
    }
    uint32_t len = g_out_len;
    g_out[len] = *r;
    len += 1u;
    g_out_len = len;
    if (__builtin_expect(len == OB_OUT_CAP, 0)) {
        ob_buf_flush();
    }
}
