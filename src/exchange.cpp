// exchange.cpp
//
// Simulates a stock exchange matching engine's market data feed.
// Generates realistic order book events and broadcasts them over UDP multicast.
//
// It doesn't actually match orders — it just simulates what a real exchange's
// outbound market data feed looks like: a stream of add/cancel/execute events
// that subscribers use to reconstruct the order book.
//
// Usage:
//   ./exchange [--symbol AAPL] [--price 150.00] [--rate 1000] [--duration 60]

#include "common.hpp"
#include <random>
#include <atomic>
#include <csignal>
#include <getopt.h>
#include <vector>
#include <unordered_map>

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

// ── Random order generator ────────────────────────────────────────────────────
// Generates plausible order flow around a reference price.
// Price walks randomly (geometric brownian motion-ish, simplified).
// Bid-ask spread stays within a few cents.
// Order sizes are log-normally distributed (mostly small, occasionally large).
struct Market {
    std::mt19937 rng;
    double ref_price;    // current fair value
    double tick_size;    // minimum price increment

    explicit Market(double price, double tick = 0.01)
        : rng(std::random_device{}()), ref_price(price), tick_size(tick) {}

    // Random walk the reference price
    void tick() {
        std::normal_distribution<double> walk(0.0, 0.05);
        ref_price += walk(rng);
        ref_price = std::max(ref_price, 1.0);
    }

    // Generate a bid price (below ref)
    Price bid_price(int levels_deep = 0) {
        std::uniform_real_distribution<double> offset(0.01, 0.10);
        double p = ref_price - offset(rng) - levels_deep * tick_size;
        return double_to_price(std::max(p, 0.01));
    }

    // Generate an ask price (above ref)
    Price ask_price(int levels_deep = 0) {
        std::uniform_real_distribution<double> offset(0.01, 0.10);
        double p = ref_price + offset(rng) + levels_deep * tick_size;
        return double_to_price(p);
    }

    // Order size — mostly 100-500 shares, occasional large order
    Quantity order_size() {
        std::lognormal_distribution<double> dist(4.5, 0.8);
        return static_cast<Quantity>(std::max(1.0, std::round(dist(rng) / 100.0) * 100));
    }

    bool coin(double prob) {
        return std::uniform_real_distribution<double>(0, 1)(rng) < prob;
    }

    int randint(int lo, int hi) {
        return std::uniform_int_distribution<int>(lo, hi)(rng);
    }
};

// ── Exchange simulator ────────────────────────────────────────────────────────
class Exchange {
public:
    Exchange(const std::string& sym, double price, int rate_pps)
        : symbol_(sym), market_(price), rate_pps_(rate_pps) {
        // Pre-populate the book with some resting orders
        // so feed handler sees a book immediately
        memset(symbol_buf_, 0, sizeof(symbol_buf_));
        memcpy(symbol_buf_, sym.c_str(), std::min(sym.size(), size_t(6)));
    }

    void run(int fd, const struct sockaddr_in& dst, int duration_s) {
        int64_t interval_us = rate_pps_ > 0 ? 1'000'000LL / rate_pps_ : 1000;
        int64_t t_end       = now_ns() + static_cast<int64_t>(duration_s) * 1'000'000'000LL;
        int64_t next_snap   = now_ns() + 5'000'000'000LL;   // snapshot every 5s
        int64_t next_hb     = now_ns() + 1'000'000'000LL;   // heartbeat every 1s
        int64_t next_walk   = now_ns() + 500'000'000LL;      // price walk every 0.5s

        uint64_t msgs_sent = 0;
        uint64_t t_start   = now_ns();

        // Seed the book
        for (int i = 0; i < 20; ++i) {
            send_add(fd, dst, BID, market_.bid_price(i % 5), market_.order_size());
            send_add(fd, dst, ASK, market_.ask_price(i % 5), market_.order_size());
        }

        std::cout << GRN << "  Exchange running: " << symbol_
                  << " @ $" << std::fixed << std::setprecision(2) << market_.ref_price
                  << "  rate=" << rate_pps_ << " msg/s"
                  << "  duration=" << duration_s << "s\n"
                  << "  Multicast: " << MCAST_GROUP << ":" << MCAST_PORT << "\n"
                  << RST << std::flush;

        while (!g_stop.load() && now_ns() < t_end) {
            int64_t now = now_ns();

            // Price walk
            if (now >= next_walk) {
                market_.tick();
                next_walk = now + 500'000'000LL;
            }

            // Periodic snapshot
            if (now >= next_snap) {
                send_snapshot(fd, dst);
                next_snap = now + 5'000'000'000LL;
            }

            // Heartbeat
            if (now >= next_hb) {
                send_heartbeat(fd, dst);
                next_hb = now + 1'000'000'000LL;
            }

            // Generate order event
            // 40% new bid, 40% new ask, 10% cancel, 10% execute
            int roll = market_.randint(0, 99);
            if (roll < 40) {
                OrderID oid = send_add(fd, dst, BID,
                    market_.bid_price(market_.randint(0, 4)),
                    market_.order_size());
                live_orders_.push_back({oid, BID});
            }
            else if (roll < 80) {
                OrderID oid = send_add(fd, dst, ASK,
                    market_.ask_price(market_.randint(0, 4)),
                    market_.order_size());
                live_orders_.push_back({oid, ASK});
            }
            else if (roll < 90 && !live_orders_.empty()) {
                // Cancel a random live order
                int idx = market_.randint(0, static_cast<int>(live_orders_.size()) - 1);
                auto [oid, side] = live_orders_[idx];
                live_orders_.erase(live_orders_.begin() + idx);

                MsgCancelOrder msg{};
                fill_header(msg.hdr, MSG_CANCEL_ORDER);
                msg.order_id     = oid;
                msg.cancelled_qty = market_.order_size();
                sendto(fd, &msg, sizeof(msg), 0, (struct sockaddr*)&dst, sizeof(dst));
                seq_++;
            }
            else if (!live_orders_.empty()) {
                // Execute against a random live order
                int idx = market_.randint(0, static_cast<int>(live_orders_.size()) - 1);
                auto [oid, side] = live_orders_[idx];

                MsgExecute msg{};
                fill_header(msg.hdr, MSG_EXECUTE);
                msg.order_id       = oid;
                msg.executed_qty   = market_.order_size() / 2;
                msg.execution_price = (side == BID)
                    ? market_.ask_price(0)
                    : market_.bid_price(0);
                sendto(fd, &msg, sizeof(msg), 0, (struct sockaddr*)&dst, sizeof(dst));
                seq_++;
            }

            msgs_sent++;

            // Rate limit
            if (interval_us > 0) sleep_us(interval_us);

            // Progress every 5 seconds
            if (msgs_sent % (rate_pps_ * 5) == 0) {
                double elapsed = (now_ns() - t_start) / 1e9;
                std::cout << DIM << "  [exchange] " << msgs_sent << " msgs in "
                          << std::fixed << std::setprecision(1) << elapsed << "s"
                          << "  mid=$" << std::fixed << std::setprecision(2)
                          << market_.ref_price << "\n" << RST << std::flush;
            }
        }

        std::cout << GRN << "\n  [exchange] done. " << msgs_sent
                  << " messages sent.\n" << RST;
    }

private:
    std::string symbol_;
    char        symbol_buf_[6];
    Market      market_;
    int         rate_pps_;
    SeqNum      seq_      = 1;
    OrderID     next_oid_ = 1000;

    struct LiveOrder { OrderID id; Side side; };
    std::vector<LiveOrder> live_orders_;

    void fill_header(MsgHeader& h, uint8_t type) {
        h.seq      = seq_++;
        h.ts_ns    = now_ns();
        h.msg_type = type;
        memcpy(h.symbol, symbol_buf_, 6);
    }

    OrderID send_add(int fd, const struct sockaddr_in& dst,
                     Side side, Price price, Quantity qty) {
        MsgAddOrder msg{};
        fill_header(msg.hdr, MSG_ADD_ORDER);
        msg.order_id = next_oid_++;
        msg.side     = static_cast<uint8_t>(side);
        msg.price    = price;
        msg.qty      = qty;
        sendto(fd, &msg, sizeof(msg), 0, (struct sockaddr*)&dst, sizeof(dst));
        return msg.order_id;
    }

    void send_snapshot(int fd, const struct sockaddr_in& dst) {
        // In a real system the exchange would read its own internal book.
        // We just synthesize a plausible snapshot around the reference price.
        MsgSnapshot msg{};
        fill_header(msg.hdr, MSG_SNAPSHOT);
        msg.as_of_seq = seq_ - 1;

        // Build 5 bid levels
        msg.bid_levels = 5;
        for (int i = 0; i < 5; ++i) {
            msg.bids[i].price = market_.bid_price(i);
            msg.bids[i].qty   = market_.order_size();
        }
        // Build 5 ask levels
        msg.ask_levels = 5;
        for (int i = 0; i < 5; ++i) {
            msg.asks[i].price = market_.ask_price(i);
            msg.asks[i].qty   = market_.order_size();
        }
        sendto(fd, &msg, sizeof(msg), 0, (struct sockaddr*)&dst, sizeof(dst));
        seq_++;
    }

    void send_heartbeat(int fd, const struct sockaddr_in& dst) {
        MsgHeartbeat msg{};
        fill_header(msg.hdr, MSG_HEARTBEAT);
        msg.last_seq = seq_ - 1;
        sendto(fd, &msg, sizeof(msg), 0, (struct sockaddr*)&dst, sizeof(dst));
        seq_++;
    }
};

int main(int argc, char* argv[]) {
    std::string symbol   = "AAPL";
    double      price    = 150.00;
    int         rate     = 500;
    int         duration = 60;

    static struct option opts[] = {
        {"symbol",   required_argument, 0, 's'},
        {"price",    required_argument, 0, 'p'},
        {"rate",     required_argument, 0, 'r'},
        {"duration", required_argument, 0, 'd'},
        {0,0,0,0}
    };
    int opt, idx;
    while ((opt = getopt_long(argc, argv, "s:p:r:d:", opts, &idx)) != -1) {
        switch(opt) {
            case 's': symbol   = optarg;              break;
            case 'p': price    = std::stod(optarg);   break;
            case 'r': rate     = std::stoi(optarg);   break;
            case 'd': duration = std::stoi(optarg);   break;
        }
    }

    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);

    std::cout << BOLD << CYN
        << "\n  ╔══════════════════════════════════════╗\n"
        << "  ║    Exchange Simulator                ║\n"
        << "  ╚══════════════════════════════════════╝\n\n" << RST;

    int fd = make_mcast_sender();
    struct sockaddr_in dst = mcast_dst();

    Exchange exchange(symbol, price, rate);
    exchange.run(fd, dst, duration);

    close(fd);
    return 0;
}
