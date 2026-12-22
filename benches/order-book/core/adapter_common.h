/* Shared C-ABI layout checks pinning `matching_engine_api.h` to the generated
 * `order_book_core` C header. */
#ifndef OB_ADAPTER_COMMON_H
#define OB_ADAPTER_COMMON_H

#include <stddef.h>
#include "matching_engine_api.h"

_Static_assert(sizeof(me_msg_t) == sizeof(order_book_core_Msg), "msg size mismatch");
_Static_assert(_Alignof(me_msg_t) == _Alignof(order_book_core_Msg), "msg align mismatch");
_Static_assert(offsetof(me_msg_t, type) == offsetof(order_book_core_Msg, kind), "kind offset");
_Static_assert(offsetof(me_msg_t, no.order_id) == offsetof(order_book_core_Msg, order_id), "no.order_id offset");
_Static_assert(offsetof(me_msg_t, no.sequence_number) == offsetof(order_book_core_Msg, seq), "no.seq offset");
_Static_assert(offsetof(me_msg_t, no.price_ticks) == offsetof(order_book_core_Msg, price), "no.price offset");
_Static_assert(offsetof(me_msg_t, no.quantity) == offsetof(order_book_core_Msg, qty), "no.qty offset");
_Static_assert(offsetof(me_msg_t, no.side) == offsetof(order_book_core_Msg, side), "no.side offset");
_Static_assert(offsetof(me_msg_t, no.ioc) == offsetof(order_book_core_Msg, ioc), "no.ioc offset");
_Static_assert(offsetof(me_msg_t, c.order_id) == offsetof(order_book_core_Msg, order_id), "c.order_id offset");
_Static_assert(offsetof(me_msg_t, c.sequence_number) == offsetof(order_book_core_Msg, seq), "c.seq offset");
_Static_assert(offsetof(me_msg_t, md.order_id) == offsetof(order_book_core_Msg, order_id), "md.order_id offset");
_Static_assert(offsetof(me_msg_t, md.sequence_number) == offsetof(order_book_core_Msg, seq), "md.seq offset");
_Static_assert(offsetof(me_msg_t, md.new_price_ticks) == offsetof(order_book_core_Msg, price), "md.price offset");
_Static_assert(offsetof(me_msg_t, md.new_quantity) == offsetof(order_book_core_Msg, qty), "md.qty offset");
_Static_assert(offsetof(me_msg_t, md.side) == offsetof(order_book_core_Msg, side), "md.side offset");

_Static_assert(sizeof(me_report_t) == sizeof(order_book_core_Report), "report size mismatch");
_Static_assert(_Alignof(me_report_t) == _Alignof(order_book_core_Report), "report align mismatch");
_Static_assert(offsetof(me_report_t, type) == offsetof(order_book_core_Report, kind), "r.kind offset");
_Static_assert(offsetof(me_report_t, side) == offsetof(order_book_core_Report, side), "r.side offset");
_Static_assert(offsetof(me_report_t, sequence_number) == offsetof(order_book_core_Report, seq), "r.seq offset");
_Static_assert(offsetof(me_report_t, order_id) == offsetof(order_book_core_Report, order_id), "r.order_id offset");
_Static_assert(offsetof(me_report_t, price_ticks) == offsetof(order_book_core_Report, price), "r.price offset");
_Static_assert(offsetof(me_report_t, quantity) == offsetof(order_book_core_Report, qty), "r.qty offset");
_Static_assert(offsetof(me_report_t, maker_order_id) == offsetof(order_book_core_Report, maker_id), "r.maker offset");
_Static_assert(offsetof(me_report_t, taker_order_id) == offsetof(order_book_core_Report, taker_id), "r.taker offset");

#endif /* OB_ADAPTER_COMMON_H */
