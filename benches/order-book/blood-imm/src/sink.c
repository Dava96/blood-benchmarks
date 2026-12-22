/* Zero-buffer immediate report sink bridging `order_book_core.ReportSink` to
 * the harness `me_transport_t->push` function pointer. */
#include <stddef.h>
#include "cpu_pause.h"
#include "matching_engine_api.h"

static int (*g_push)(void *, const me_report_t *) = NULL;
static void *g_sink = NULL;

void ob_imm_set(const me_transport_t *t, void *s) {
    g_push = t ? t->push : NULL;
    g_sink = s;
}

static __attribute__((noinline, cold))
void ob_imm_push_retry(const me_report_t *r) {
    int (*push_fn)(void *, const me_report_t *) = g_push;
    void *sink = g_sink;
    if (push_fn == NULL) {
        return;
    }
    do {
        ob_cpu_pause();
    } while (!push_fn(sink, r));
}

void ob_imm_push(const me_report_t *r) {
    int (*push_fn)(void *, const me_report_t *) = g_push;
    if (__builtin_expect(push_fn == NULL || r == NULL, 0)) {
        return;
    }
    if (__builtin_expect(!push_fn(g_sink, r), 0)) {
        ob_imm_push_retry(r);
    }
}
