// feed_handler.cpp
//
// Subscribes to the exchange's multicast feed and reconstructs a live order book.
// This is the "read side" of market data infrastructure.
//
// It handles:
//   - Joining the multicast group
//   - Parsing all message types
//   - Detecting sequence gaps (dropped packets)
//   - Applying snapshots when gaps are too large to recover
//   - Displaying the live order book in the terminal
//
// Usage:
//   ./feed_handler [--symbol AAPL] [--depth 5] [--stats]

#include "common.hpp"
#include "order_book.hpp"
#include <getopt.h>
#include <atomic>
#include <csignal>

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

// ── Gap tracker ──────────────────────────────────────────────────────────────
struct GapTracker {
    SeqNum expected = 0;
    bool   initialized = false;
    uint64_t gaps_detected = 0;
    uint64_t msgs_dropped  = 0;
    uint64_t msgs_received = 0;
    uint64_t duplicates    = 0;
    uint64_t out_of_order  = 0;

    // Returns number of missing messages (0 = no gap)
    uint64_t on_seq(SeqNum seq) {
        msgs_received++;

        if (!initialized) {
            expected    = seq + 1;
            initialized = true;
            return 0;
        }

        if (seq < expected) {
            // Either duplicate or out-of-order arrival
            if (expected > 1000 && seq < expected - 1000) duplicates++;   // way out of range = dup
            else                                          out_of_order++;
            return 0;
        }

        uint64_t missing = seq - expected;
        if (missing > 0) {
            gaps_detected++;
            msgs_dropped += missing;
        }
        expected = seq + 1;
        return missing;
    }

    double loss_rate() const {
        uint64_t total = msgs_received + msgs_dropped;
        if (total == 0) return 0.0;
        return 100.0 * msgs_dropped / total;
    }
};

// ── Message dispatcher ────────────────────────────────────────────────────────
// Reads raw bytes, figures out the message type, routes to the right handler.
// This is exactly what a real feed handler's "parser" module does.
static void dispatch(const uint8_t* buf, size_t len,
                     OrderBook& book, GapTracker& gaps,
                     bool& got_snapshot,
                     uint64_t& hb_count, uint64_t& snap_count) {

    if (len < sizeof(MsgHeader)) return;

    MsgHeader hdr{};
    std::memcpy(&hdr, buf, sizeof(MsgHeader));
    uint64_t missing = gaps.on_seq(hdr.seq);

    // Large gap — we can't rely on incremental updates being consistent.
    // Wait for the next snapshot to reset our book state.
    // In a real system you'd also request retransmission here.
    if (missing > 50 && got_snapshot) {
        std::cout << YLW << "\n  [gap] missing " << missing
                  << " messages at seq " << hdr.seq
                  << " — waiting for snapshot\n" << RST;
        got_snapshot = false;  // flag: ignore incremental until snapshot
    }

    switch (hdr.msg_type) {
        case MSG_ADD_ORDER: {
            if (len < sizeof(MsgAddOrder)) break;
            if (!got_snapshot) break;  // skip incrementals until we have a baseline
            MsgAddOrder msg{};
            std::memcpy(&msg, buf, sizeof(msg));
            book.add_order(msg);
            break;
        }
        case MSG_CANCEL_ORDER: {
            if (len < sizeof(MsgCancelOrder)) break;
            if (!got_snapshot) break;
            MsgCancelOrder msg{};
            std::memcpy(&msg, buf, sizeof(msg));
            book.cancel_order(msg);
            break;
        }
        case MSG_EXECUTE: {
            if (len < sizeof(MsgExecute)) break;
            if (!got_snapshot) break;
            MsgExecute msg{};
            std::memcpy(&msg, buf, sizeof(msg));
            book.execute(msg);
            break;
        }
        case MSG_SNAPSHOT: {
            if (len < sizeof(MsgSnapshot)) break;
            MsgSnapshot msg{};
            std::memcpy(&msg, buf, sizeof(msg));
            book.apply_snapshot(msg);
            got_snapshot = true;
            snap_count++;
            break;
        }
        case MSG_HEARTBEAT: {
            hb_count++;
            if (!got_snapshot) {
                std::cout << DIM << "  [waiting for snapshot...]\n" << RST;
            }
            break;
        }
        default:
            break;
    }
}

int main(int argc, char* argv[]) {
    std::string symbol = "AAPL";
    int         depth  = 5;
    bool        stats  = false;

    static struct option opts[] = {
        {"symbol", required_argument, 0, 's'},
        {"depth",  required_argument, 0, 'd'},
        {"stats",  no_argument,       0, 't'},
        {0,0,0,0}
    };
    int opt, idx;
    while ((opt = getopt_long(argc, argv, "s:d:t", opts, &idx)) != -1) {
        switch(opt) {
            case 's': symbol = optarg;              break;
            case 'd': depth  = std::stoi(optarg);  break;
            case 't': stats  = true;                break;
        }
    }

    signal(SIGINT,  on_sig);
    signal(SIGTERM, on_sig);

    std::cout << BOLD << CYN
        << "\n  ╔══════════════════════════════════════╗\n"
        << "  ║    Feed Handler                      ║\n"
        << "  ╚══════════════════════════════════════╝\n\n" << RST
        << "  Subscribing to " << MCAST_GROUP << ":" << MCAST_PORT << "\n"
        << "  Instrument: " << symbol << "\n\n"
        << "  " << YLW << "Waiting for first snapshot from exchange...\n" << RST
        << std::flush;

    int fd = make_mcast_receiver(MCAST_GROUP, MCAST_PORT);

    // Receive timeout so we can check g_stop
    struct timeval tv;
    tv.tv_sec  = 1;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    OrderBook   book(symbol);
    GapTracker  gaps;
    bool        got_snapshot = false;
    uint64_t    hb_count     = 0;
    uint64_t    snap_count   = 0;
    uint64_t    msg_count    = 0;
    int64_t     t_start      = now_ns();
    int64_t     last_print   = 0;

    uint8_t buf[4096];

    while (!g_stop.load()) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }

        dispatch(buf, static_cast<size_t>(n), book, gaps,
                 got_snapshot, hb_count, snap_count);

        msg_count++;

        // Refresh display at ~10 Hz — no point faster than eye can see
        int64_t now = now_ns();
        if (got_snapshot && now - last_print > 100'000'000LL) {
            book.print(depth);

            // Stats overlay
            if (stats) {
                double elapsed = (now - t_start) / 1e9;
                double rate    = msg_count / elapsed;
                std::cout << "\n  " << DIM
                    << "Feed rate: " << std::fixed << std::setprecision(0)
                    << rate << " msg/s  "
                    << "Gaps: " << gaps.gaps_detected << "  "
                    << "Loss: " << std::fixed << std::setprecision(3)
                    << gaps.loss_rate() << "%  "
                    << "Snapshots: " << snap_count << "\n" << RST;
            }

            last_print = now;
        }
    }

    // Final stats
    double elapsed = (now_ns() - t_start) / 1e9;
    std::cout << "\n\n" << BOLD << "  Final Stats\n" << RST << DIM
              << "  Messages received : " << msg_count << "\n"
              << "  Gaps detected     : " << gaps.gaps_detected << "\n"
              << "  Estimated dropped : " << gaps.msgs_dropped << "\n"
              << "  Loss rate         : " << std::fixed << std::setprecision(4)
              << gaps.loss_rate() << "%\n"
              << "  Snapshots applied : " << snap_count << "\n"
              << "  Heartbeats        : " << hb_count << "\n"
              << "  Duration          : " << std::fixed << std::setprecision(1)
              << elapsed << "s\n" << RST;

    // Leave multicast group cleanly
    struct ip_mreq mreq{};
    mreq.imr_multiaddr.s_addr = inet_addr(MCAST_GROUP);
    mreq.imr_interface.s_addr = INADDR_ANY;
    setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
    close(fd);
    return 0;
}
