#pragma once

#include "common.hpp"
#include <map>
#include <unordered_map>
#include <vector>
#include <optional>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <algorithm>
#include <numeric>

// ─────────────────────────────────────────────────────────────────────────────
// Order — a single resting order in the book
// ─────────────────────────────────────────────────────────────────────────────
struct Order {
    OrderID  id;
    Side     side;
    Price    price;
    Quantity qty;
    int64_t  added_ts;   // when this order entered the book
};

// ─────────────────────────────────────────────────────────────────────────────
// Trade record — filled when orders execute
// ─────────────────────────────────────────────────────────────────────────────
struct Trade {
    Price    price;
    Quantity qty;
    int64_t  ts;
    uint8_t  aggressor;  // BID or ASK — who crossed the spread
};

// ─────────────────────────────────────────────────────────────────────────────
// OrderBook
//
// Maintains the full visible book for one instrument.
//
// Bids: sorted descending by price (highest bid first)
//       map<Price, Quantity, greater<Price>>
// Asks: sorted ascending by price (lowest ask first)
//       map<Price, Quantity>
//
// We aggregate quantity at each price level.
// Individual order tracking is done separately in order_map_.
//
// Why separate? Because cancel/execute messages reference order_id,
// not price. We need to look up the order's price from its ID,
// then update the level accordingly.
// ─────────────────────────────────────────────────────────────────────────────
class OrderBook {
public:
    explicit OrderBook(const std::string& symbol) : symbol_(symbol) {}

    // ── Add a new order ───────────────────────────────────────────────────────
    void add_order(const MsgAddOrder& msg) {
        Order o;
        o.id       = msg.order_id;
        o.side     = static_cast<Side>(msg.side);
        o.price    = msg.price;
        o.qty      = msg.qty;
        o.added_ts = msg.hdr.ts_ns;

        if (order_map_.count(o.id)) return;  // already seen (duplicate)
        order_map_[o.id] = o;

        if (o.side == BID) bids_[o.price] += o.qty;
        else               asks_[o.price] += o.qty;

        total_orders_added_++;
    }

    // ── Cancel an order (full or partial) ────────────────────────────────────
    void cancel_order(const MsgCancelOrder& msg) {
        const OrderID  oid  = msg.order_id;
        const Quantity cqty = msg.cancelled_qty;
        auto it = order_map_.find(oid);
        if (it == order_map_.end()) return;  // unknown order — maybe we missed add

        Order& o = it->second;
        Quantity remove = std::min(cqty, o.qty);
        o.qty -= remove;

        if (o.side == BID) {
            if (bids_.count(o.price)) {
                bids_[o.price] = (bids_[o.price] >= remove) ? bids_[o.price] - remove : 0;
                if (bids_[o.price] == 0) bids_.erase(o.price);
            }
        } else {
            if (asks_.count(o.price)) {
                asks_[o.price] = (asks_[o.price] >= remove) ? asks_[o.price] - remove : 0;
                if (asks_[o.price] == 0) asks_.erase(o.price);
            }
        }
        if (o.qty == 0) order_map_.erase(it);

        total_orders_cancelled_++;
    }

    // ── Execute against an order ──────────────────────────────────────────────
    void execute(const MsgExecute& msg) {
        const OrderID  oid  = msg.order_id;
        const Quantity eqty = msg.executed_qty;
        const Price    epx  = msg.execution_price;
        const int64_t  ets  = msg.hdr.ts_ns;
        auto it = order_map_.find(oid);
        if (it == order_map_.end()) return;

        Order& o = it->second;
        Quantity exec = std::min(eqty, o.qty);
        o.qty -= exec;

        if (o.side == BID) {
            if (bids_.count(o.price)) {
                bids_[o.price] = (bids_[o.price] >= exec) ? bids_[o.price] - exec : 0;
                if (bids_[o.price] == 0) bids_.erase(o.price);
            }
        } else {
            if (asks_.count(o.price)) {
                asks_[o.price] = (asks_[o.price] >= exec) ? asks_[o.price] - exec : 0;
                if (asks_[o.price] == 0) asks_.erase(o.price);
            }
        }
        if (o.qty == 0) order_map_.erase(it);

        Trade t{epx, exec, ets, 0};
        recent_trades_.push_back(t);
        if (recent_trades_.size() > 20) recent_trades_.erase(recent_trades_.begin());

        total_volume_ += exec;
        last_trade_price_ = msg.execution_price;
        total_executions_++;
    }

    // ── Apply snapshot — replace book state entirely ──────────────────────────
    // This is called when we subscribe late or detect a gap we can't recover.
    // Instead of replaying history, we accept the exchange's current view.
    void apply_snapshot(const MsgSnapshot& msg) {
        bids_.clear();
        asks_.clear();
        order_map_.clear();

        const int n_bids = (msg.bid_levels <= 10) ? static_cast<int>(msg.bid_levels) : 10;
        const int n_asks = (msg.ask_levels <= 10) ? static_cast<int>(msg.ask_levels) : 10;
        for (int i = 0; i < n_bids; ++i) {
            const Price    px = msg.bids[i].price;
            const Quantity q  = msg.bids[i].qty;
            if (q > 0) bids_[px] = q;
        }
        for (int i = 0; i < n_asks; ++i) {
            const Price    px = msg.asks[i].price;
            const Quantity q  = msg.asks[i].qty;
            if (q > 0) asks_[px] = q;
        }

        snapshots_applied_++;
    }

    // ── Accessors ─────────────────────────────────────────────────────────────
    std::optional<Price> best_bid() const {
        if (bids_.empty()) return std::nullopt;
        return bids_.begin()->first;
    }

    std::optional<Price> best_ask() const {
        if (asks_.empty()) return std::nullopt;
        return asks_.begin()->first;
    }

    std::optional<double> spread() const {
        auto b = best_bid();
        auto a = best_ask();
        if (!b || !a) return std::nullopt;
        if (*a < *b) return std::nullopt;  // crossed book — shouldn't happen
        return price_to_double(*a - *b);
    }

    std::optional<double> mid_price() const {
        auto b = best_bid();
        auto a = best_ask();
        if (!b || !a) return std::nullopt;
        return (price_to_double(*b) + price_to_double(*a)) / 2.0;
    }

    size_t bid_levels() const { return bids_.size(); }
    size_t ask_levels() const { return asks_.size(); }
    const std::string& symbol() const { return symbol_; }
    uint64_t total_volume()     const { return total_volume_; }
    uint64_t total_executions() const { return total_executions_; }
    Price    last_trade_price() const { return last_trade_price_; }
    const std::vector<Trade>& recent_trades() const { return recent_trades_; }

    // ── Print order book — the money shot of this whole project ───────────────
    void print(int depth = 5) const {
        std::cout << "\033[H\033[2J";  // clear terminal

        auto mid = mid_price();
        auto spr = spread();

        std::cout << BOLD << CYN
            << "  ╔══════════════════════════════════════════════════════╗\n"
            << "  ║            LIVE ORDER BOOK — " << std::left << std::setw(6)
            << symbol_ << "                  ║\n"
            << "  ╚══════════════════════════════════════════════════════╝\n"
            << RST;

        if (mid)
            std::cout << "  " << DIM << "Mid: " << RST << BOLD
                      << "$" << std::fixed << std::setprecision(2) << *mid << RST;
        if (spr)
            std::cout << "   " << DIM << "Spread: " << RST
                      << std::fixed << std::setprecision(2) << *spr * 100 << " cts";
        if (last_trade_price_ > 0)
            std::cout << "   " << DIM << "Last: " << RST << YLW << BOLD
                      << "$" << std::fixed << std::setprecision(2)
                      << price_to_double(last_trade_price_) << RST;
        std::cout << "\n\n";

        // Header
        std::cout << "  " << BOLD
                  << std::right << std::setw(10) << "Qty"
                  << std::right << std::setw(12) << "Bid"
                  << "    |    "
                  << std::left  << std::setw(12) << "Ask"
                  << std::left  << std::setw(10) << "Qty"
                  << "\n" << RST;
        std::cout << "  " << DIM << std::string(52, '-') << "\n" << RST;

        // Collect ask levels (ascending) and reverse for display
        std::vector<std::pair<Price,Quantity>> ask_vec(asks_.begin(), asks_.end());
        if (static_cast<int>(ask_vec.size()) > depth)
            ask_vec.resize(depth);
        std::reverse(ask_vec.begin(), ask_vec.end());  // show lowest ask at bottom

        // Print asks (top of book = bottom of display)
        for (const auto& [p, q] : ask_vec) {
            // Bar width proportional to qty — makes it visual
            int bar = std::min(static_cast<int>(q / 50), 15);
            std::cout << RED
                      << "  " << std::right << std::setw(10) << q
                      << std::right << std::setw(12) << " "
                      << "    |    "
                      << std::left  << std::setw(12)
                      << ("$" + [&]{
                              std::ostringstream s;
                              s << std::fixed << std::setprecision(2) << price_to_double(p);
                              return s.str();
                          }())
                      << std::string(bar, '#')
                      << "\n" << RST;
        }

        // Spread line
        if (spr) {
            std::cout << DIM << "  " << std::string(21, ' ')
                      << "──── spread ────\n" << RST;
        }

        // Print bids (descending)
        int shown = 0;
        for (const auto& [p, q] : bids_) {
            if (shown++ >= depth) break;
            int bar = std::min(static_cast<int>(q / 50), 15);
            std::cout << GRN
                      << "  " << std::right << std::setw(10) << q
                      << std::right << std::setw(12)
                      << ("$" + [&]{
                              std::ostringstream s;
                              s << std::fixed << std::setprecision(2) << price_to_double(p);
                              return s.str();
                          }())
                      << "    |    "
                      << std::string(bar, '#')
                      << "\n" << RST;
        }

        // Recent trades
        if (!recent_trades_.empty()) {
            std::cout << "\n  " << BOLD << YLW << "  Recent Trades\n" << RST;
            int show = std::min(static_cast<int>(recent_trades_.size()), 5);
            for (int i = static_cast<int>(recent_trades_.size()) - 1;
                 i >= static_cast<int>(recent_trades_.size()) - show; --i) {
                const auto& t = recent_trades_[i];
                std::cout << DIM << "    $" << std::fixed << std::setprecision(2)
                          << price_to_double(t.price)
                          << "  x" << t.qty << "\n" << RST;
            }
        }

        // Stats footer
        std::cout << "\n  " << DIM
                  << "Orders: " << total_orders_added_
                  << "  Executions: " << total_executions_
                  << "  Volume: " << total_volume_
                  << "  Snapshots: " << snapshots_applied_
                  << "\n" << RST;
    }

private:
    std::string  symbol_;

    // Price levels — aggregated quantity per price
    std::map<Price, Quantity, std::greater<Price>> bids_;  // descending
    std::map<Price, Quantity>                      asks_;  // ascending

    // Individual order tracking for cancel/execute lookup
    std::unordered_map<OrderID, Order> order_map_;

    std::vector<Trade> recent_trades_;

    uint64_t total_orders_added_    = 0;
    uint64_t total_orders_cancelled_= 0;
    uint64_t total_executions_      = 0;
    uint64_t total_volume_          = 0;
    uint64_t snapshots_applied_     = 0;
    Price    last_trade_price_      = 0;
};
