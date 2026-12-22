/*
 * Thin C11 ABI adapter bridging `matching_engine_api.h` to `liborder_book.so`
 * and its 4096-report outbound chunk buffer (`libob_buf_sink.so`).
 * All matching, book state, FIFO queues, bitmaps, and report generation live
 * in zero-unsafe Blood (`order_book_core`).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "order_book.h"
#include "adapter_common.h"

extern void ob_buf_set(const me_transport_t *t, void *s);
extern void ob_buf_flush(void);

static uint64_t g_handle = 0;

void engine_init(uint64_t seed, const me_transport_t *transport, void *report_sink) {
    (void)seed;
    blood_thread_enter();
    ob_buf_set(transport, report_sink);
    g_handle = ob_init();
    if (g_handle == 0 || blood_cdylib_last_trap() != 0) {
        const char *msg = blood_last_trap_msg();
        fprintf(stderr, "blood order_book init failed (trap %d: %s)\n",
                blood_last_trap_code(), msg ? msg : "none");
        g_handle = 0;
    }
}

void engine_shutdown(void) {
    ob_buf_flush();
    if (g_handle != 0) {
        ob_shutdown(g_handle);
        g_handle = 0;
    }
    ob_buf_set(NULL, NULL);
    blood_thread_leave();
}

void engine_on_batch(const me_msg_t *msgs, uint32_t n) {
    if (g_handle == 0 || msgs == NULL || n == 0) {
        return;
    }
    ob_process_batch(g_handle, (const order_book_core_Msg *)msgs, (size_t)n);
    ob_buf_flush();
}

void engine_on_new_order(const new_order_t *order) {
    if (order == NULL) {
        return;
    }
    me_msg_t m = {0};
    m.type = 0;
    m.no = *order;
    engine_on_batch(&m, 1);
}

void engine_on_cancel(const cancel_t *cancel) {
    if (cancel == NULL) {
        return;
    }
    me_msg_t m = {0};
    m.type = 1;
    m.c = *cancel;
    engine_on_batch(&m, 1);
}

void engine_on_modify(const modify_t *modify) {
    if (modify == NULL) {
        return;
    }
    me_msg_t m = {0};
    m.type = 2;
    m.md = *modify;
    engine_on_batch(&m, 1);
}

void engine_flush(void) {
    ob_buf_flush();
}

int64_t engine_query_best_bid(void) {
    return g_handle != 0 ? ob_best_bid(g_handle) : INT64_MIN;
}

int64_t engine_query_best_ask(void) {
    return g_handle != 0 ? ob_best_ask(g_handle) : INT64_MAX;
}

uint64_t engine_query_depth_at(int64_t price_ticks, uint8_t side) {
    return g_handle != 0 ? ob_depth_at(g_handle, price_ticks, side) : 0;
}
