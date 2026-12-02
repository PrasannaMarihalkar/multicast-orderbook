// demo.cpp — self-contained demo
//
// Runs the exchange in a background thread and the feed handler in the main thread.
// After 10 seconds, prints a summary and exits cleanly.
// Good for CI, README screenshots, and quick sanity checks.

#include "common.hpp"
#include "order_book.hpp"
#include <thread>
#include <atomic>
#include <random>
#include <csignal>
#include <chrono>

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

// ── Minimal exchange thread ───────────────────────────────────────────────────
static void exchange_thread(int duration_s, int rate_pps,
                             std::atomic<bool>& ready) {
    int fd = make_mcast_sender();
    struct sockaddr_in dst = mcast_dst();

    std::mt19937 rng(42);
    auto price_dist = [&](double center, double spread) {
        return double_to_price(center +
            std::uniform_real_distribution<double>(-spread, spread)(rng));
    };
    auto qty_dist = [&]() -> Quantity {
        return (std::uniform_int_distribution<int>(1, 20)(rng)) * 100;
    };

    SeqNum  seq      = 1;
    OrderID next_oid = 1;
    double  mid      = 150.00;

    char sym[6] = {'A','A','P','L',0,0};

    auto fill_hdr = [&](MsgHeader& h, uint8_t type) {
        h.seq = seq++; h.ts_ns = now_ns(); h.msg_type = type;
        memcpy(h.symbol, sym, 6);
    };

    // Initial snapshot so feed handler can start immediately
    {
        MsgSnapshot snap{};
        fill_hdr(snap.hdr, MSG_SNAPSHOT);
        snap.as_of_seq = 0;
        snap.bid_levels = 5;
        snap.ask_levels = 5;
        for (int i = 0; i < 5; ++i) {
            snap.bids[i] = {price_dist(mid - 0.05 - i*0.01, 0.005), qty_dist()};
            snap.asks[i] = {price_dist(mid + 0.05 + i*0.01, 0.005), qty_dist()};
        }
        sendto(fd, &snap, sizeof(snap), 0, (struct sockaddr*)&dst, sizeof(dst));
    }

    ready.store(true);

    int64_t interval_us = rate_pps > 0 ? 1'000'000LL / rate_pps : 0;
    int64_t t_end       = now_ns() + static_cast<int64_t>(duration_s) * 1'000'000'000LL;
    int64_t next_snap   = now_ns() + 3'000'000'000LL;

    std::vector<std::pair<OrderID, Side>> live;

    while (!g_stop.load() && now_ns() < t_end) {
        // Random walk
        mid += std::normal_distribution<double>(0, 0.02)(rng);
        mid  = std::max(mid, 1.0);

        int roll = std::uniform_int_distribution<int>(0, 99)(rng);

        if (roll < 38) {
            // New bid
            MsgAddOrder m{};
            fill_hdr(m.hdr, MSG_ADD_ORDER);
            m.order_id = next_oid++;
            m.side     = BID;
            m.price    = price_dist(mid - 0.03, 0.04);
            m.qty      = qty_dist();
            sendto(fd, &m, sizeof(m), 0, (struct sockaddr*)&dst, sizeof(dst));
            live.push_back({m.order_id, BID});
        }
        else if (roll < 76) {
            // New ask
            MsgAddOrder m{};
            fill_hdr(m.hdr, MSG_ADD_ORDER);
            m.order_id = next_oid++;
            m.side     = ASK;
            m.price    = price_dist(mid + 0.03, 0.04);
            m.qty      = qty_dist();
            sendto(fd, &m, sizeof(m), 0, (struct sockaddr*)&dst, sizeof(dst));
            live.push_back({m.order_id, ASK});
        }
        else if (roll < 90 && !live.empty()) {
            // Cancel
            int idx = std::uniform_int_distribution<int>(0, live.size()-1)(rng);
            MsgCancelOrder m{};
            fill_hdr(m.hdr, MSG_CANCEL_ORDER);
            m.order_id      = live[idx].first;
            m.cancelled_qty = qty_dist();
            sendto(fd, &m, sizeof(m), 0, (struct sockaddr*)&dst, sizeof(dst));
            live.erase(live.begin() + idx);
        }
        else if (!live.empty()) {
            // Execute
            int idx = std::uniform_int_distribution<int>(0, live.size()-1)(rng);
            MsgExecute m{};
            fill_hdr(m.hdr, MSG_EXECUTE);
            m.order_id       = live[idx].first;
            m.executed_qty   = qty_dist() / 2;
            m.execution_price = double_to_price(mid);
            sendto(fd, &m, sizeof(m), 0, (struct sockaddr*)&dst, sizeof(dst));
        }

        // Periodic snapshot
        if (now_ns() >= next_snap) {
            MsgSnapshot snap{};
            fill_hdr(snap.hdr, MSG_SNAPSHOT);
            snap.as_of_seq = seq - 1;
            snap.bid_levels = 5; snap.ask_levels = 5;
            for (int i = 0; i < 5; ++i) {
                snap.bids[i] = {price_dist(mid - 0.05 - i*0.01, 0.005), qty_dist()};
                snap.asks[i] = {price_dist(mid + 0.05 + i*0.01, 0.005), qty_dist()};
            }
            sendto(fd, &snap, sizeof(snap), 0, (struct sockaddr*)&dst, sizeof(dst));
            next_snap = now_ns() + 3'000'000'000LL;
        }

        if (interval_us > 0) sleep_us(interval_us);
    }

    close(fd);
}

int main(int argc, char* argv[]) {
    int duration = 15;
    int rate     = 200;
    if (argc > 1) duration = std::stoi(argv[1]);
    if (argc > 2) rate     = std::stoi(argv[2]);

    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);

    std::cout << BOLD << CYN
        << "\n  ╔══════════════════════════════════════════════════════════╗\n"
        << "  ║    Multicast Order Book — Live Demo                     ║\n"
        << "  ╚══════════════════════════════════════════════════════════╝\n"
        << RST << "\n"
        << "  " << DIM << "Exchange  → multicast " << MCAST_GROUP
        << ":" << MCAST_PORT << "\n"
        << "  Feed handler subscribes and reconstructs order book\n"
        << "  Duration: " << duration << "s   Rate: " << rate << " msg/s\n\n"
        << RST << std::flush;

    std::atomic<bool> ready{false};
    std::thread exch([&]() {
        exchange_thread(duration, rate, ready);
    });

    // Wait for exchange to send initial snapshot
    while (!ready.load())
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Feed handler loop
    int fd = make_mcast_receiver(MCAST_GROUP, MCAST_PORT);
    struct timeval tv; tv.tv_sec = 1; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    OrderBook book("AAPL");
    bool      got_snap   = false;
    uint64_t  msg_count  = 0;
    uint64_t  gap_count  = 0;
    SeqNum    expected   = 0;
    bool      seq_init   = false;
    int64_t   t_start    = now_ns();
    int64_t   last_print = 0;

    uint8_t buf[4096];

    while (!g_stop.load()) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if ((now_ns() - t_start) > static_cast<int64_t>(duration + 2) * 1'000'000'000LL)
                    break;
                continue;
            }
            break;
        }

        if (n < static_cast<ssize_t>(sizeof(MsgHeader))) continue;
        MsgHeader hdr{};
        std::memcpy(&hdr, buf, sizeof(MsgHeader));

        // Gap detection
        if (seq_init && hdr.seq > expected) {
            gap_count += hdr.seq - expected;
        }
        if (!seq_init) { seq_init = true; }
        expected = hdr.seq + 1;

        msg_count++;

        switch (hdr.msg_type) {
            case MSG_ADD_ORDER:
                if (got_snap && n >= static_cast<ssize_t>(sizeof(MsgAddOrder))) {
                    MsgAddOrder msg{};
                    std::memcpy(&msg, buf, sizeof(msg));
                    book.add_order(msg);
                }
                break;
            case MSG_CANCEL_ORDER:
                if (got_snap && n >= static_cast<ssize_t>(sizeof(MsgCancelOrder))) {
                    MsgCancelOrder msg{};
                    std::memcpy(&msg, buf, sizeof(msg));
                    book.cancel_order(msg);
                }
                break;
            case MSG_EXECUTE:
                if (got_snap && n >= static_cast<ssize_t>(sizeof(MsgExecute))) {
                    MsgExecute msg{};
                    std::memcpy(&msg, buf, sizeof(msg));
                    book.execute(msg);
                }
                break;
            case MSG_SNAPSHOT:
                if (n >= static_cast<ssize_t>(sizeof(MsgSnapshot))) {
                    MsgSnapshot msg{};
                    std::memcpy(&msg, buf, sizeof(msg));
                    book.apply_snapshot(msg);
                    got_snap = true;
                }
                break;
            default: break;
        }

        // Print at ~5 Hz
        int64_t now = now_ns();
        if (got_snap && now - last_print > 200'000'000LL) {
            book.print(5);
            double elapsed = (now - t_start) / 1e9;
            double feed_rate = msg_count / std::max(elapsed, 0.001);
            std::cout << "\n  " << DIM
                << "Time: " << std::fixed << std::setprecision(1) << elapsed << "s  "
                << "Messages: " << msg_count << "  "
                << "Feed rate: " << std::fixed << std::setprecision(0) << feed_rate << " msg/s  "
                << "Gaps: " << gap_count
                << "\n  Press Ctrl+C to stop early.\n" << RST << std::flush;
            last_print = now;
        }
    }

    g_stop.store(true);
    exch.join();

    struct ip_mreq mreq{};
    mreq.imr_multiaddr.s_addr = inet_addr(MCAST_GROUP);
    mreq.imr_interface.s_addr = INADDR_ANY;
    setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
    close(fd);

    // Final summary
    double elapsed = (now_ns() - t_start) / 1e9;
    std::cout << "\n\n" << BOLD << CYN << "  Summary\n" << RST << DIM
              << "  Messages processed : " << msg_count << "\n"
              << "  Estimated gaps     : " << gap_count << "\n"
              << "  Duration           : " << std::fixed << std::setprecision(1)
              << elapsed << "s\n"
              << "  Avg feed rate      : " << std::fixed << std::setprecision(0)
              << msg_count / std::max(elapsed, 0.001) << " msg/s\n"
              << RST << "\n";
    return 0;
}
