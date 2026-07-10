# Multicast Order Book

A UDP multicast exchange simulator and live order book feed handler written in C++17.

The exchange broadcasts a stream of order events over multicast group `239.1.1.1:9901`. The feed handler subscribes, parses every message, and reconstructs a live order book that updates in real time in your terminal. Run two feed handlers simultaneously and both show identical data — one sender, many receivers, that is what multicast is for.

---

## What It Looks Like

```
  LIVE ORDER BOOK — AAPL
  Mid: $149.82   Spread: 9.00 cts   Last: $149.78

       Qty         Bid    |    Ask         Qty
  ----------------------------------------------------
       600                |    $149.92     ############
      1600                |    $149.90     ###############
      1800                |    $149.89     ###############
       500                |    $149.87     ##########
                     ---- spread ----
       200     $149.78    |    ####
       900     $149.77    |    ###############
       300     $149.75    |    ######
      1400     $149.74    |    ###############

  Recent Trades
    $149.78  x400
    $149.82  x50

  Orders: 1254  Executions: 92  Volume: 37500  Snapshots: 2
  Time: 8.8s  Messages: 2534  Feed rate: 288 msg/s  Gaps: 2
```

---

## How It Works

The exchange sends six message types over UDP multicast:

| Message | Meaning |
|---------|---------|
| ADD_ORDER | New resting order entered the book |
| CANCEL_ORDER | Order removed or partially cancelled |
| EXECUTE | Trade — order partially or fully filled |
| SNAPSHOT | Full book state, sent every 5 seconds |
| HEARTBEAT | Exchange alive, no book events this interval |
| TRADE | Off-book trade |

The feed handler processes each message and maintains a price-level aggregated order book. Bids are stored in a descending price map, asks in ascending. Cancel and execute messages reference order IDs — the handler looks up each order's price from an internal map, then updates the level.

Snapshots fire every 5 seconds. If the feed handler detects a sequence gap larger than 50 messages it waits for the next snapshot instead of applying stale incremental updates. This is exactly how production feed handlers handle packet loss recovery.

---

## Project Structure

```
multicast-orderbook/
├── src/
│   ├── common.hpp        <- Wire protocol: all 6 message types as packed C structs
│   ├── order_book.hpp    <- Price-level aggregated order book with bid/ask maps
│   ├── exchange.cpp      <- Exchange simulator: generates order flow, sends multicast
│   ├── feed_handler.cpp  <- Subscribes to multicast, reconstructs book, displays live
│   └── demo.cpp          <- Self-contained: exchange thread + feed handler in one binary
└── Makefile
```

---

## Build

```bash
git clone https://github.com/PrasannaMarihalkar/multicast-orderbook
cd multicast-orderbook
make
```

---

## Run

### Quickest — self-contained demo

```bash
./demo 30 300
```

Runs for 30 seconds at 300 messages per second. No second terminal needed.

### Two terminals — exchange and feed handler separately

```bash
# Terminal 1 — start feed handler first
./feed_handler --symbol AAPL --depth 8 --stats

# Terminal 2 — start the exchange
./exchange --symbol AAPL --price 150.00 --rate 500 --duration 60
```

### Multiple subscribers — the real multicast demo

```bash
# Terminal 1
./feed_handler --symbol AAPL

# Terminal 2
./feed_handler --symbol AAPL

# Terminal 3 — one exchange, two subscribers get identical data
./exchange --symbol AAPL --price 150.00 --rate 300 --duration 30
```

Both feed handlers show identical data simultaneously. One UDP multicast packet reaches all subscribers. This is how exchanges actually distribute market data.

### Simulate packet loss

```bash
# Add 2% random loss to loopback
sudo tc qdisc add dev lo root netem loss 2%

./exchange --symbol AAPL --rate 500 --duration 30

# Feed handler will detect gaps and recover via snapshots
sudo tc qdisc del dev lo root
```

---

## Exchange Options

```
--symbol AAPL      Ticker symbol (default: AAPL)
--price 150.00     Starting reference price
--rate 500         Messages per second
--duration 60      How long to run in seconds
```

## Feed Handler Options

```
--symbol AAPL      Which symbol to track
--depth 8          Order book depth to display
--stats            Show feed rate and gap stats
```

---

## Design Notes

**Fixed-point prices** — prices are stored as uint32_t in cents. $149.82 is stored as 14982. Floating point in a wire protocol is dangerous because rounding differs between architectures. Never use float or double in financial messages.

**Sequence gap handling** — every message has a monotonically increasing sequence number. If the feed handler receives seq=1050 after seq=1047, packets 1048 and 1049 are missing. For small gaps it could request retransmission. For large gaps it waits for the next snapshot instead of trying to reconstruct from incomplete data.

**Multicast group join** — the feed handler calls IP_ADD_MEMBERSHIP to subscribe to group 239.1.1.1. The 239.x.x.x range is administratively scoped and will not route beyond your local network even if TTL is greater than 1.

**IP_MULTICAST_LOOP** — set on the sender so packets loop back to subscribers on the same machine. Required for running exchange and feed handler on one box during development.

**Order book data structures** — bids use std::map with std::greater as comparator so the highest bid is always at begin(). Asks use a default std::map so the lowest ask is at begin(). Cancel and execute messages carry an order ID, not a price, so a separate unordered_map tracks each live order's details for O(1) lookup.

---

## Benchmark Numbers (WSL Ubuntu, Linux 6.x, loopback)

Running `./demo 15 300` on a local machine:

| Metric | Value |
|--------|-------|
| Messages processed | 3,451 |
| Duration | 15 seconds |
| Avg feed rate | 288 msg/s |
| Snapshots applied | 3 |
| Executions | 167 |
| Volume | 67,100 shares |

---

## Part of a Series

- [tcp-latency-lab](https://github.com/PrasannaMarihalkar/tcp-latency-lab) — TCP latency benchmarking and socket optimization
- [udp-gap-detector](https://github.com/PrasannaMarihalkar/udp-gap-detector) — UDP sequence tracking and gap detection
- multicast-orderbook — this repo
