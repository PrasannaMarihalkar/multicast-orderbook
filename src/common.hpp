#pragma once

// A note on why this file exists:
// Both the exchange and the feed handler need to agree on exactly
// what bytes mean what. This is the contract between them.
// In real life this would be a document like "NASDAQ ITCH 5.0 spec" —
// a PDF that both sides implement independently.
// Here we just share a header, which is fine for a single codebase.

#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

// ── Multicast group ──────────────────────────────────────────────────────────
// 239.x.x.x is the "administratively scoped" range — private, won't leak
// out of your network even if TTL > 1. Safe for lab use.
static constexpr const char* MCAST_GROUP   = "239.1.1.1";
static constexpr int         MCAST_PORT    = 9901;
static constexpr int         MCAST_TTL     = 1;   // stay on local network

// ── Timing ───────────────────────────────────────────────────────────────────
inline int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

inline void sleep_us(int64_t us) {
    struct timespec ts;
    ts.tv_sec  = us / 1'000'000;
    ts.tv_nsec = (us % 1'000'000) * 1'000;
    nanosleep(&ts, nullptr);
}

// ── Message types ─────────────────────────────────────────────────────────────
// Keep these as single chars — easy to read in hex dumps and wireshark.
// This is actually how ITCH does it.
enum MsgType : uint8_t {
    MSG_ADD_ORDER     = 'A',  // new order entered the book
    MSG_CANCEL_ORDER  = 'X',  // order removed (cancelled or fully filled)
    MSG_EXECUTE       = 'E',  // trade happened — order partially/fully executed
    MSG_SNAPSHOT      = 'S',  // full book state (sent periodically for recovery)
    MSG_HEARTBEAT     = 'H',  // exchange is alive, no book events this interval
    MSG_TRADE         = 'T',  // off-book trade (not from visible order)
};

// ── Side ──────────────────────────────────────────────────────────────────────
enum Side : uint8_t {
    BID = 'B',   // buy side — bids are below the ask
    ASK = 'A',   // sell side — asks are above the bid
};

// ── Price representation ─────────────────────────────────────────────────────
// We use integer price in cents (fixed point, 2 decimal places).
// So $152.47 is stored as 15247.
// Floating point in a wire protocol is dangerous — rounding differs
// between architectures. Never use float/double in financial messages.
using Price    = uint32_t;
using Quantity = uint32_t;
using OrderID  = uint64_t;
using SeqNum   = uint64_t;

inline double price_to_double(Price p) { return p / 100.0; }
inline Price  double_to_price(double d) { return static_cast<Price>(d * 100 + 0.5); }

// ── Wire header — every message starts with this ──────────────────────────────
#pragma pack(push, 1)
struct MsgHeader {
    SeqNum  seq;        // monotonically increasing, gap = dropped packet
    int64_t ts_ns;      // exchange timestamp, nanoseconds
    uint8_t msg_type;   // one of MsgType above
    uint8_t symbol[6];  // ticker, null-padded e.g. "AAPL\0\0"
    uint8_t reserved;   // pads MsgHeader to 24 bytes for natural 8-byte alignment
};

// ── Add Order ─────────────────────────────────────────────────────────────────
struct MsgAddOrder {
    MsgHeader hdr;
    OrderID   order_id;
    uint8_t   side;      // Side enum
    Price     price;
    Quantity  qty;
};

// ── Cancel Order ──────────────────────────────────────────────────────────────
struct MsgCancelOrder {
    MsgHeader hdr;
    OrderID   order_id;
    Quantity  cancelled_qty;  // partial cancel is allowed
};

// ── Execute ───────────────────────────────────────────────────────────────────
struct MsgExecute {
    MsgHeader hdr;
    OrderID   order_id;
    Quantity  executed_qty;
    Price     execution_price;
};

// ── Trade ─────────────────────────────────────────────────────────────────────
struct MsgTrade {
    MsgHeader hdr;
    Price     price;
    Quantity  qty;
    uint8_t   aggressor_side;  // which side initiated the trade
};

// ── Snapshot level — one price level in a book snapshot ──────────────────────
struct SnapshotLevel {
    Price    price;
    Quantity qty;
};

// ── Snapshot — full book state at a point in time ────────────────────────────
// Sent every N seconds so late-joining subscribers can catch up
// without replaying the entire history.
// Limited to top 10 levels each side to keep packet size reasonable.
struct MsgSnapshot {
    MsgHeader     hdr;
    uint8_t       bid_levels;
    uint8_t       ask_levels;
    SeqNum        as_of_seq;      // which seq this snapshot reflects
    SnapshotLevel bids[10];
    SnapshotLevel asks[10];
};

// ── Heartbeat ─────────────────────────────────────────────────────────────────
struct MsgHeartbeat {
    MsgHeader hdr;
    SeqNum    last_seq;   // last sequence number sent
};
#pragma pack(pop)

// ── Multicast socket helpers ──────────────────────────────────────────────────
inline int make_mcast_sender() {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "socket");

    // TTL = 1: packet won't cross a router. Fine for local testing.
    int ttl = MCAST_TTL;
    if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) < 0)
        throw std::system_error(errno, std::generic_category(), "IP_MULTICAST_TTL");

    // IP_MULTICAST_LOOP: allow packets to loop back to subscribers on the
    // same machine. This is what lets exchange and feed handler run on one box.
    int loop = 1;
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    int sndbuf = 4 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    return fd;
}

inline int make_mcast_receiver(const std::string& group, int port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "socket");

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse));

    // Large recv buffer — bursts of market data messages are common
    // especially around market open and major news events
    int rcvbuf = 32 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    // Bind to the multicast port on INADDR_ANY
    struct sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
        throw std::system_error(errno, std::generic_category(), "bind");

    // Join the multicast group — this is the IGMP subscribe step.
    // After this, the kernel forwards packets sent to this multicast group
    // to our socket's receive buffer.
    struct ip_mreq mreq{};
    mreq.imr_multiaddr.s_addr = inet_addr(group.c_str());
    mreq.imr_interface.s_addr = INADDR_ANY;
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0)
        throw std::system_error(errno, std::generic_category(), "IP_ADD_MEMBERSHIP");

    return fd;
}

inline struct sockaddr_in mcast_dst() {
    struct sockaddr_in dst{};
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(MCAST_PORT);
    dst.sin_addr.s_addr = inet_addr(MCAST_GROUP);
    return dst;
}

// ── ANSI colors ───────────────────────────────────────────────────────────────
#define RST   "\033[0m"
#define BOLD  "\033[1m"
#define DIM   "\033[2m"
#define GRN   "\033[32m"
#define YLW   "\033[33m"
#define RED   "\033[31m"
#define CYN   "\033[36m"
#define MAG   "\033[35m"
#define WHT   "\033[37m"
#define BLU   "\033[34m"
