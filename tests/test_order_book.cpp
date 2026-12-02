#include "common.hpp"
#include "order_book.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(cond) do {                                                     \
    if (!(cond)) {                                                           \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::exit(1);                                                        \
    }                                                                        \
} while (0)

static_assert(sizeof(MsgHeader) == 24, "MsgHeader should be 24 bytes for natural alignment");

static void test_add_cancel_execute() {
    OrderBook book("AAPL");

    MsgAddOrder bid1{};
    bid1.hdr.msg_type = MSG_ADD_ORDER;
    bid1.order_id = 1;
    bid1.side = BID;
    bid1.price = 18950;
    bid1.qty = 100;
    book.add_order(bid1);

    MsgAddOrder ask1{};
    ask1.hdr.msg_type = MSG_ADD_ORDER;
    ask1.order_id = 2;
    ask1.side = ASK;
    ask1.price = 18960;
    ask1.qty = 200;
    book.add_order(ask1);

    CHECK(book.best_bid().has_value() && *book.best_bid() == 18950);
    CHECK(book.best_ask().has_value() && *book.best_ask() == 18960);

    MsgExecute exec1{};
    exec1.hdr.msg_type = MSG_EXECUTE;
    exec1.order_id = 1;
    exec1.executed_qty = 40;
    exec1.execution_price = 18950;
    book.execute(exec1);
    CHECK(book.best_bid().has_value() && *book.best_bid() == 18950);

    MsgCancelOrder can1{};
    can1.hdr.msg_type = MSG_CANCEL_ORDER;
    can1.order_id = 1;
    can1.cancelled_qty = 60;
    book.cancel_order(can1);
    CHECK(!book.best_bid().has_value());

    std::printf("[PASS] test_add_cancel_execute\n");
}

static void test_snapshot_clears_stale_orders_and_clamps_levels() {
    OrderBook book("AAPL");

    MsgAddOrder old_order{};
    old_order.hdr.msg_type = MSG_ADD_ORDER;
    old_order.order_id = 99;
    old_order.side = BID;
    old_order.price = 18000;
    old_order.qty = 500;
    book.add_order(old_order);
    CHECK(book.best_bid().has_value() && *book.best_bid() == 18000);

    MsgSnapshot snap{};
    snap.hdr.msg_type = MSG_SNAPSHOT;
    snap.bid_levels = 25; // deliberately out of bounds (> 10)
    snap.ask_levels = 12; // deliberately out of bounds (> 10)
    for (int i = 0; i < 10; ++i) {
        snap.bids[i] = {static_cast<Price>(19000 - i * 10), 100};
        snap.asks[i] = {static_cast<Price>(19010 + i * 10), 100};
    }
    book.apply_snapshot(snap);
    CHECK(book.best_bid().has_value() && *book.best_bid() == 19000);
    CHECK(book.best_ask().has_value() && *book.best_ask() == 19010);
    CHECK(book.bid_levels() == 10);
    CHECK(book.ask_levels() == 10);

    // Cancelling pre-snapshot order 99 must be a no-op because order_map_ was cleared
    MsgCancelOrder stale_cancel{};
    stale_cancel.hdr.msg_type = MSG_CANCEL_ORDER;
    stale_cancel.order_id = 99;
    stale_cancel.cancelled_qty = 500;
    book.cancel_order(stale_cancel);
    CHECK(book.best_bid().has_value() && *book.best_bid() == 19000);

    std::printf("[PASS] test_snapshot_clears_stale_orders_and_clamps_levels\n");
}

int main() {
    test_add_cancel_execute();
    test_snapshot_clears_stale_orders_and_clamps_levels();
    std::printf("All multicast-orderbook unit tests passed.\n");
    return 0;
}
