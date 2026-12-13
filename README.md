# cpp-hft-project

Low-latency HFT infra in C++20. Async TCP networking, a limit order book, rdtsc-based benchmarking, an optional kdb+/q tick store, and an ITCH 5.0 feed parser.

## Layout

    include/
      engine/
        order_book.hpp      — price-time priority LOB (pool-backed FIFO per level)
        order_pool.hpp      — fixed-capacity order node pool, intrusive free list
        order_map.hpp       — flat open-addressing OrderId -> node table
        level_bitmap.hpp    — two-level occupancy bitmap for best-price search
        types.hpp           — Price/Qty/OrderId/Side/Result
      network/
        server.hpp          — ASIO C++20 coroutine TCP server, Nagle off
      protocol/
        messages.hpp        — binary wire protocol (fixed-size OrderMsg/AckMsg, ADD/CANCEL)
      replay/
        book_builder.hpp    — routes ITCH messages into per-symbol order books, with validation counters
        market_data_tap.hpp — turns rebuilt-book changes into trade rows and top-of-book quote rows
        symbol_setup.hpp    — shared setup passes: symbol choice, median-price anchors, book sizing
      analytics/
        kdb_client.hpp       — thin RAII wrapper around kdb+'s C API
        kdb_publisher.hpp    — batched columnar publisher: trades/quotes -> q via async upd
      feed/
        itch_parser.hpp      — NASDAQ BX ITCH 5.0 parser
    src/
      main.cpp                     — io_context thread pool, wires up HFTServer
      benchmark/bench_client.cpp   — rdtsc latency bench over TCP, realistic add/cancel traffic
      benchmark/book_bench.cpp     — in-process book benchmark, no sockets
      analytics/kdb_client.cpp     — kdb_client.hpp impl (k.h stays isolated to this TU)
      feed/itch_stats.cpp          — itch_parser.hpp driver, prints a message-type histogram
      tools/itch_replay.cpp        — rebuild books from an ITCH file, report throughput + validation
      tools/itch_to_kdb.cpp        — ITCH -> rebuilt books -> trades + quotes -> kdb+/q
      analytics/kdb_publisher.cpp  — kdb_publisher.hpp impl (k.h stays isolated to this TU)
      tests/order_book_test.cpp    — LOB scenario tests + differential fuzz vs a reference model
      tests/itch_replay_test.cpp   — synthetic ITCH stream vs a reference model, end to end
      tests/market_data_tap_test.cpp — hand-written ITCH sequence, every trade/quote row checked
      tests/kdb_publisher_test.cpp — publisher vs a forked fake q (real IPC, decoded with d9)
      tests/itch_encode.hpp        — test helper: encode ITCH messages as wire bytes
    q/
      schema.q             — trade/quote tables, upd, reset (load before itch_to_kdb)
      analytics.q          — summary, bars, spreads, trade classification vs truth, price impact
      save_hdb.q           — write both tables as a date-partitioned HDB
      tests/kdb_test.cpp           — smoke test, needs a live q process
    third_party/kdb/
      k.h, c.o             — kdb+'s C API header + static object (grab separately, see Build)

## What's in it

### Async TCP server
ASIO C++20 coroutines (`co_await`/`co_spawn`), multi-threaded io_context pool, `TCP_NODELAY` so Nagle doesn't add latency, a work guard so the io_context doesn't exit early.

### Wire protocol
Fixed-size structs, no framing, no allocation, no strlen anywhere.
- `OrderMsg` (client→server): 64 bytes. Price is `int64_t` ticks, so there is no floating point anywhere on the server side. Carries a `type` byte (`ADD`/`CANCEL`); a cancel needs only the order id.
- `AckMsg` (server→client): 32 bytes. Carries the server's `t1`/`t2` rdtsc pair bracketing the LOB call, which is what makes the RTT-vs-processing split in the benchmark possible, plus the book's `Result` code.
- `__attribute__((packed))` is there defensively — everything's already naturally aligned, it just documents the layout contract.

### Why the benchmark sends cancels, not just adds
(History: this was found with the old fixed-slot book, which capped each price level at `ORDERS_PER_LEVEL=8`. The current book has no per-level cap.) The first version of `bench_client` only sent adds, so with nothing freeing slots, every level saturated within ~5,000 messages — **~97% of a 100k-message run was just hitting the "level full, reject" path.** That means the p50/p99 numbers from that run were measuring rejection-loop cost, not actual insert/cancel/rescan work — not useful.

`bench_client` now tracks orders the server has actually confirmed resting (from real `ack.accepted` responses, not assumptions on the client side) and cancels against real live orders, keeping book depth oscillating in a ~150–300/side band via a force-add-below-half-target / force-cancel-at-target rule. That keeps best-price rescans and the FIFO logic actually exercised instead of sitting idle. Bids go 1..80 ticks below 18000 and asks 1..80 above, so the book never crosses.

### rdtsc latency benchmark
- Serialized timestamps: `lfence` + `rdtsc` at start, `rdtscp` at end.
- TSC calibrated against `steady_clock` — actual elapsed time, not the requested sleep duration.
- 1,000 warmup messages thrown away, 100,000 measured.
- Server brackets each LOB call with its own rdtsc pair (`t1` before the add/cancel, `t2` after) and hands both back in the AckMsg, so the client can split full RTT into:

      processing_ns = (t2 - t1) / tsc_ghz      # LOB only, server-side
      network_ns    = rtt_ns - processing_ns   # TCP send/recv + kernel scheduling

  Only valid because client and server share a physical CPU with `constant_tsc` verified — this wouldn't hold across machines.

- **Results below were measured with the previous fixed-slot book on an untuned kernel.** For the old book vs the new book under identical settings, see "Limit order book". Results (Ryzen 7 7730U, loopback TCP, stock untuned kernel, 100k samples after 1k warmup, realistic add/cancel mix — ~50,750 adds / ~50,250 cancels, <0.1% legit reject rate):

  | Metric | RTT (full round trip) | LOB processing (server-side only) |
  |---|---|---|
  | Mean   |  16,359 ns | 52 ns |
  | p50    |  16,081 ns | 50 ns |
  | p90    |  18,295 ns | 70 ns |
  | p99    |  22,834 ns | ~280 ns |
  | p99.9  |  35,338 ns | ~510 ns |
  | Max    |  88,270 ns | ~4,200 ns (one outlier spike) |

  LOB processing is sub-100ns at the median, so the order book itself isn't the bottleneck — the ~16.3 µs of the ~16.4 µs RTT is loopback TCP/kernel overhead. TSC calibrated at ~1.996 GHz.

- **What "LOB processing" actually measures**: time inside `add_order()`/`cancel_order()` — array indexing, FIFO insert/remove, best-price rescan when it fires. Doesn't include TCP/kernel overhead, which is what dominates the RTT number above.

### OS tuning — what actually helped, tested not assumed
Ran the standard low-latency tuning checklist (`isolcpus`/`nohz_full`/`rcu_nocbs` core isolation, `taskset` pinning, performance governor, THP=`madvise`, swap off) against the benchmark instead of just applying it blindly. Headline: **on this workload, core isolation traded median latency for a tighter tail — it didn't just help across the board.**

| Config | Mean RTT | p50 | Max |
|---|---|---|---|
| Untuned baseline | 16.36 µs | 16.08 µs | 88.27 µs |
| isolcpus + nohz_full + rcu_nocbs (real separate cores) | 22.64 µs | 20.21 µs | 52.25 µs |
| isolcpus alone (nohz_full/rcu_nocbs removed) | 18.49 µs | 20.39 µs | **44.50 µs** |

Why: `nohz_full` only pays off if a core runs uninterrupted in userspace for a stretch, but this benchmark blocks on `write()`/`read_some()` every single message (every 16–20 µs) — too frequent for that condition to ever kick in, so it's probably paying `nohz_full`'s bookkeeping cost without getting the benefit. Isolation alone still costs ~4 µs at p50, plausibly from losing some locality trick the default scheduler was doing — but it buys a noticeably better worst-case tail. A real kernel-bypass design (spin-polling instead of blocking sockets) wouldn't eat this median cost at all, which is exactly why production HFT infra doesn't put blocking sockets on the hot path.

One config was tested with `isolcpus=6,7` before realizing those are two SMT sibling threads on the *same* physical core, not independent cores — that one regressed hard (max 139.99 µs) from L1/L2/front-end contention. Confirmed via `lscpu -e` and switched to actual non-sibling cores (6, 10) for the numbers above.

### Limit order book

`hft::OrderBook` (`include/engine/order_book.hpp`). Single instrument, single-threaded, integer ticks, no heap allocation after construction.

- **Price levels**: a dense array of 65,536 levels per side, indexed by `price - base`. `base` is fixed when the book is anchored (explicitly, or centred on the first order's price). Every price in the window has its own slot, so two prices can never share one. A price outside the window gets an explicit `OutOfRange`; nothing is ever evicted. 65,536 ES ticks is +/- 8,192 points, far beyond any session.
- **Queue per level**: an intrusive doubly linked FIFO. Append at the tail and unlink from anywhere are O(1), and arrival order is exact.
- **Order nodes**: 32 bytes each (two per cache line), from a fixed-capacity pool with a LIFO free list. All memory is allocated and written in the constructor, so the hot path never calls malloc or takes a first-touch page fault. Links are 32-bit pool indices instead of pointers.
- **Order id lookup**: a flat open-addressing table (linear probing, Fibonacci hashing, backward-shift deletion so there are no tombstones). Cancel, execute, reduce and replace need only the id, which is how ITCH delivers them.
- **Best price**: tracked directly. When the best level empties, a two-level bitmap (one bit per level, one bit per non-empty 64-bit word) finds the next one with `tzcnt`/`lzcnt` instead of walking levels.
- **Operations**: `add`, `cancel`, `reduce`/`execute` (keeps queue position), `amend` (a decrease keeps priority, an increase goes to the back), `replace` (ITCH 'U'). Each one either fully succeeds or changes nothing, and returns a `Result` code.
- **Not a matching engine**: an add that would lock or cross the book returns `WouldCross`. A single-venue feed like ITCH never crosses, so during replay that would signal a bug.
- Negative prices work (ticks are signed).

**Testing**: scenario tests (including regressions for each bug the old book had), brute-force checks of the bitmap and hash table against naive versions, and a differential fuzz that applies about 1.4M random add/cancel/reduce/amend/replace operations to both the book and a slow reference model (`std::map` + `std::list`). Every result code, best price and order count must match after every operation, and every level, queue order and quantity is compared periodically. Runs clean under ASan/UBSan. To check that the tests can actually catch bugs, eight bugs were planted on purpose (wrong queue end, amend keeping priority, bitmap off-by-one, stale summary bit, broken hash delete, locked book allowed, level qty not updated, rescan skipping a level). All eight made the tests fail.

**What the old book got wrong** (each now has a regression test):
1. A new order reused the first free slot, so it could jump ahead of older orders at the same price. Price-time priority was broken.
2. Prices 1,024 ticks apart shared a slot, and adding one silently deleted the other's live orders.
3. Crossed books were accepted, and `spread()` then returned -1, the same value as "empty".
4. Cancel needed price and side, which ITCH delete/execute messages don't carry.

**Performance on the Ryzen 7 7730U** (Ubuntu, kernel booted with `isolcpus=6,10`, server pinned to core 6, client to core 10, GCC, `-O3 -march=native`).

Old book vs new book over TCP (`bench_client`), same settings, 3 alternating runs each. Values are per run:

| LOB processing (ns) | Old book | New book |
|---|---|---|
| Mean | 48 / 50 / 53 | 53 / 48 / 61 |
| p50 | 50 / 40 / 50 | 50 / 50 / 50 |
| p90 | 60 / 60 / 70 | 70 / 60 / 120 |
| p99 | 140 / 160 / 180 | 130 / 80 / 310 |
| p99.9 | 641 / 611 / 761 | 741 / 581 / 871 |
| RTT mean (µs) | 18.40 / 18.51 / 18.71 | 18.27 / 18.18 / 18.57 |

Same median. Mean about 4 ns higher for the new book, inside the run-to-run spread. The tail is inconclusive: one new-book run was the worst of the six at p99, another was the best. Since the new book also does an id lookup per op and is correct, the result is "no measurable cost at the median".

In-process (`book_bench`, 2M ops, no sockets):

| max orders (id map size) | throughput, median of 5 | batched p50 | batched p99 | batched p99.9 |
|---|---|---|---|---|
| 4,096 (128 KB) | 14.5 ns/op (68.9 M ops/s) | 10.6 ns | 14.6 ns | 31.5 ns |
| 65,536 (2 MB) | 15.7 ns/op (63.6 M ops/s) | 11.6 ns | 16.8 ns | 58.5 ns |

"Batched" = average per op within blocks of 64 ops, which stays accurate despite the coarse TSC (see below).

**Same comparison on a 2-vCPU cloud VM** (Xeon @ 2.1 GHz). This machine behaved very differently, which is worth knowing:

| Book | max orders (id map size) | ns/op | single-op p50 |
|---|---|---|---|
| Old fixed-slot book | n/a (no id map) | 32.9 | 30.5 ns |
| New | 4,096 (128 KB) | 17.8 | 23.8 ns |
| New | 65,536 (2 MB) | 27.3 | 51.4 ns |
| New | 1,048,576 (32 MB) | 44.6 | 140.0 ns |

The old book also rejected 16k of those ops (full levels), so it did less work. Inside the TCP server on that VM, the new book's LOB p50 was about 2x the old one's (~180 vs ~85 ns, server pinned). On the Ryzen there was no such gap. The likely difference is cache: the VM has a 2 MB L2 per core and a noisy shared L3, while the Ryzen has 512 KB L2 and a 16 MB L3 that holds the whole book.

**Timer resolution caveat.** On the Ryzen 7 7730U the TSC advances in ~20-cycle (10 ns) jumps, with a +1 bump when it is read twice within one jump (seen directly: steps between consecutive reads are 1, 19, 20, 39, 40, 59 cycles). Any single measurement is therefore only accurate to about +/-10 ns. Means and throughput are unaffected, because averaging over many samples cancels the jumps out, but single-op percentiles snap to multiples of 10 ns. That includes the server-side LOB processing percentiles in the TCP benchmark. `book_bench` detects a coarse TSC, says so, and also reports batched latency (blocks of 64 ops), which stays accurate.

Two findings worth knowing:
- **Capacity matters a lot.** The hash spreads ids across the whole table, so every brand-new id lands on a random cache line. Once the table outgrows L2, nearly every add misses. A plain `id & mask` hash keeps sequential ids adjacent and made 1M capacity as fast as 4K (23 ns/op), but it slows the small-table case and degrades badly on patterned ids, so it was not adopted. It may be the right choice for ITCH replay, where order refs are close to sequential. That should be decided with real data.
- **Cold cache can hurt the new design more.** Over loopback TCP, each message spends ~20 µs in the kernel, which can evict the book from cache. Each op then pays for every separate cache line it touches, and the new book touches more (map slot, node, neighbour nodes, level, bitmap) than the old one, which used one 200-byte level. On the VM this made the new book ~2x slower inside the server; evicting the cache between ops in-process reproduced it (capacity 1024 on par with the old book, 4096 about 40% slower). On the Ryzen it didn't show up. Either way, the real fix is keeping the book hot (busy-polling, kernel bypass), not a less correct data structure. The server uses capacity 4096 as a balance between headroom and cache footprint.

### kdb+/q integration (optional)
`KdbClient` wraps kdb+'s C API (`k.h`) — the only interface KX ships for C/C++ — and it's touched exactly once, inside `kdb_client.cpp`. Everything else just sees `connect()`/`execute()`/`disconnect()`.

`k.h` predates const-correctness (`khpu`/`k` take non-const `S`), so `kdb_client.cpp` uses `const_cast` the way KX's own docs do it.

Fully decoupled — `hft_app`/LOB/benchmark build and run fine with zero kdb+ dependency. `kdb_test` is its own executable (used to accidentally share a `main()` with `hft_app` — fixed) and needs a live `q` process on `localhost:5001`. Without one it fails cleanly with `Failed to connect to q` (exit 1) — that's expected, not a bug.

### ITCH 5.0 feed parser
Parses raw NASDAQ BX TotalView-ITCH 5.0 binary feed files — the actual format real historical NASDAQ BX data ships in. `itch_stats` reads a file end to end and prints a per-message-type histogram plus total messages/bytes.

Tested against a real 3.28 GB historical BX ITCH file (March 2, 2020, ~109.4M messages): parsed clean, consumed all 3,280,036,325 bytes with zero remainder, and the 15 per-message-type counts sum exactly to the reported total. Spec-level checks also line up: exactly 6 System Event ('S') messages (fixed count per the ITCH spec — start/end of messages, system hours, market hours), exactly 1 MWCB Decline Level ('V') message (sent once a day), and Stock Directory ('R') count matching distinct symbol count exactly (8,909).

Also checked the Price Improvement Indicator ('N') message specifically against the official BX spec (section 4.7) — 20-byte fixed layout, unchanged from its introduction in July 2014 through this dataset's date and the current spec, confirmed via the spec's own revision log rather than just trusting the clean parse.

### Rebuilding order books from ITCH

`itch_replay` rebuilds limit order books from a raw ITCH 5.0 file using `hft::OrderBook`, and reports throughput plus checks that the rebuilt books are right.

**Routing.** Every ITCH message carries a 2-byte `stock_locate`, so a message reaches its symbol's book with one array index; untracked symbols are a null entry. `A`/`F` add, `D` cancel, `X` reduce, `E`/`C` execute, `U` replace (side carries over). `P` trades don't change the book. The parser's templated `for_each_message<Handler>` resolves dispatch at compile time, so handler calls can inline. The `std::function` API used by `itch_stats` is now a thin wrapper over it.

**Design choices, and why:**
- **Which symbols:** a full book is ~3 MB of price levels, and all 8,909 symbols would be ~27 GB, so the tool rebuilds the `--top N` most active symbols (default 10) or a `--symbols` list.
- **Price window:** each book's window is centred on the symbol's *median* order price from a first pass, not its first order, which could be a $0.01 stub quote. Ticks are cents for stocks at or above $1, and $0.0001 below that.
- **Off-book orders:** orders the window can't hold (far stub quotes, sub-penny prices) are parked in a side hash map, so later deletes, executes and replaces still find them. They're counted by kind.
- **Crossed books:** books are built with `CrossPolicy::Allow`, because the exchange has already done the matching and a feed can legitimately show a crossed book (e.g. during a halt). Crossings are counted, not rejected.
- **Book sizing:** an untimed sizing pass measures each symbol's peak resting orders, and the timed pass uses books sized to that plus 25%, rounded up to a power of two. On a synthetic file this alone was ~1.7x faster than a fixed 262,144-order capacity, for the same cache reason as in the order book section.

**Validation it reports:**
- *Executions at best price / at front of queue*: for every `E`, was the executed order at the best price on its side, and first in its queue? Under price-time priority both should be close to 100%. This checks the rebuilt book against the exchange's own fills.
- *Unknown order refs, overfills*: should be 0. A non-zero count means the book is out of sync with the feed.
- *Executions of off-book orders*: should be 0. If not, the price window missed prices that actually traded.
- *End orders*: orders still resting after the last message.

**Tested** by `itch_replay_test`: a generator drives a reference model and writes real ITCH wire bytes (adds, deletes, partial cancels, both execution types, replaces in and out of the window, stub quotes, sub-penny prices, crossed books, trades, an unknown message type, an untracked symbol). After replay, every order, every queue, both best prices and every counter must match the model exactly. To check the test can fail, 10 bugs were planted in the builder (wrong queue-front check, byte-swapped locate, off-book orders not deleted, and so on), and each one made it fail. Clean under ASan/UBSan.

**Results on real data**: NASDAQ BX, 2 March 2020 (`S030220-v50-bx.txt`, 3.28 GB, 109,386,091 messages), top 10 symbols by adds, Ryzen 7 7730U, one core (`taskset -c 6`, `isolcpus=6,10`), file fully in page cache.

| Symbol | Adds | Deletes | Executions | Replaces | At best | At front | Peak resting | End of day |
|---|---|---|---|---|---|---|---|---|
| SPY | 1,471,332 | 1,445,354 | 42,070 | 139,881 | 100% | 100% | 134 | 0 |
| QQQ | 910,173 | 907,331 | 3,335 | 57,533 | 100% | 100% | 60 | 0 |
| VXX | 907,916 | 841,014 | 73,959 | 9,075 | 100% | 100% | 73 | 0 |
| UVXY | 716,183 | 657,577 | 67,667 | 38,004 | 100% | 100% | 49 | 0 |
| IWM | 711,226 | 694,431 | 17,726 | 15,010 | 100% | 100% | 90 | 0 |
| TVIX | 523,257 | 521,926 | 2,416 | 43,080 | 100% | 100% | 31 | 0 |
| SVXY | 497,449 | 496,446 | 1,241 | 6,925 | 100% | 100% | 33 | 0 |
| SQQQ | 350,890 | 309,424 | 41,758 | 19,468 | 100% | 100% | 50 | 0 |
| XLK | 321,062 | 309,375 | 12,284 | 47,903 | 100% | 100% | 63 | 0 |
| XLI | 319,320 | 300,909 | 19,260 | 8,125 | 100% | 100% | 75 | 0 |

- **Every execution matched the rebuilt book.** 281,716 executions (E and C combined), and for every E the executed order was at the best price on its side and first in its queue. Rebuilt price-time priority agrees with the exchange's own fills, every time.
- **No errors**: 0 unknown order refs, 0 overfills, 0 duplicate refs, nothing off-book, no locked or crossed books.
- **Every book ended the day empty**: every order added was removed by the feed's own deletes and executions.
- Peak resting orders are small (31 to 134). BX is a small venue, so every book was sized at the 1,024-order minimum.

Throughput (3 rounds of each pass, min reported, rounds within 1.1% of each other):

| Pass | Time (min of 3) | Rate |
|---|---|---|
| Framing only (walk length prefixes) | 0.213 s | 513 M msg/s |
| Routing only (full decode + `stock_locate` routing, no books) | 0.788 s | 139 M msg/s |
| Full replay into 10 books | 1.105 s | 99.0 M msg/s, 10.1 ns/msg over the whole file |

Where the 1.105 s goes:

| Component | Cost | Total | Share |
|---|---|---|---|
| Framing | 1.9 ns x 109.4M messages | 0.213 s | 19% |
| Decode + dispatch (routing - framing) | 5.3 ns x 109.4M messages | 0.575 s | 52% |
| Book work (replay - routing) | 22.9 ns x 13.9M book messages | 0.317 s | 29% |

The full day replays in about 1.1 s on one core. Book work per message (22.9 ns) is about 1.6x `book_bench`'s 14.5 ns/op; the replay also decodes each tracked message's fields, runs the priority check on every execution, checks for crossing after every add, and does real replaces. The bigger cost is now decode + dispatch: 87% of messages belong to untracked symbols but are still copied and decoded before being dropped. Reading `stock_locate` straight from the raw bytes and skipping untracked messages before the copy is the next thing to try and measure.

A measurement lesson from getting these numbers: the first run reported framing (6.9 s) slower than replay (1.1 s), which is impossible from RAM. The sizing pass had allocated about 670 MB up front and pushed parts of the 3.28 GB file out of the page cache, so some passes read from disk. The tool now starts sizing small, checks residency with `mincore()` before timing, re-reads the file if needed, and refuses to report a cost breakdown unless the file is fully in RAM.

### ITCH to kdb+/q

`itch_to_kdb` replays an ITCH file through the rebuilt books and streams two tables into a running q process:

- **trade**: one row per execution (`E`, printable `C`) and per non-displayed trade (`P`). For `E`/`C`, `side` is the **true aggressor**, read from the resting order in the rebuilt book. For `P`, side is unknown (`" "`).
- **quote**: one row whenever a book's top of book (best bid, bid size, best ask, ask size) changes. `bid`/`ask` are `0n` when that side is empty.

Both carry `seq`, the index of the ITCH message that produced the row. A trade and the quote change it causes share a `seq`, so the quote in force just *before* a trade is found with `aj[`sym`seq; update seq:seq-1 from trade; quote]`. Matching on time instead would sometimes pick up the quote the trade itself caused, because both have the same timestamp.

**How rows get to q** (the standard feedhandler pattern):
- `MarketDataTap` sits between the parser and the books. It reads the resting order *before* an execution is applied (a full fill removes it), then reports any top-of-book change after.
- `KdbPublisher` buffers rows column by column and sends every 50,000 rows as one **async** `upd[`trade; (col; col; ...)]`, so there's no round trip per batch.
- At the end, one **sync** call returns only after q has processed everything sent before it.
- q never reports errors from async messages back to the sender; they only appear on the q console. So the tool finishes by asking q for its row counts and compares them with what it sent. A mismatch means q rejected something.
- `k.h` is included in exactly one file (`kdb_publisher.cpp`), like `KdbClient`.

**Testing.** Real q isn't available in CI, so:
- `market_data_tap_test` feeds a hand-written ITCH sequence through the tap and checks every expected trade and quote row: aggressor side, a non-printable `C` (no trade row), an untracked symbol, a fill that empties a side.
- `kdb_publisher_test` forks a fake q process that does the real kdb+ IPC handshake, decodes every message with the official C API's `d9()`, and checks the call shape, every column's q type and length. It answers the sync calls and compares checksums of everything received with what was sent (35,801 rows over 37 batches).
- Planted bugs (wrong column type, swapped columns, buffer not cleared, final flush skipped, reversed aggressor, reading the order after the fill) each made a test fail.
- What these can't test: that the q scripts run. `schema.q`, `analytics.q` and `save_hdb.q` need a real q process.

**Analytics** (`q/analytics.q`, run in the q session after loading):
1. Per-symbol summary: trades, volume, VWAP, range, share of volume against hidden orders.
2. One-minute OHLC/VWAP bars over regular hours.
3. Quoted spreads, time-weighted, so a quote counts for as long as it stayed in force.
4. **Trade classification vs ground truth.** The quote rule, tick test and Lee-Ready infer the aggressor without the book. Here the true aggressor is known for every lit execution, so their accuracy can be measured directly.
5. Price impact: mid move 1 second after each lit trade, in bps, signed by the true aggressor.

`q/save_hdb.q` writes both tables as a date-partitioned HDB (`.Q.dpft`), so the data survives the q session.

## Build

    mkdir build && cd build
    cmake ..                       # add -DHFT_SANITIZE=ON for ASan/UBSan tests
    make -j$(nproc)                # kdb_test is skipped unless third_party/kdb/c.o exists

    ./hft_app             # run server
    ./bench_client        # run benchmark, separate terminal
    ctest                 # order_book_test + itch_messages_test
    ./order_book_test 10  # optional: 10x longer fuzz runs
    ./book_bench [ops] [max_orders]   # in-process book benchmark, no sockets
    ./itch_stats <path>   # parse a raw ITCH file, print histogram
    ./itch_replay <path> [--top N | --symbols A,B] [--max-orders M]   # rebuild books from ITCH
    ./itch_replay_test --write out.itch 1000000   # write a synthetic ITCH file

    # ITCH -> kdb+/q (needs third_party/kdb/c.o and a q process)
    q q/schema.q -p 5001                          # terminal 1, from the repo root
    ./itch_to_kdb <path> --top 5                  # terminal 2, from build/
    # then in the q session:  \l q/analytics.q   (and optionally \l q/save_hdb.q)

    # kdb+/q smoke test (optional, needs kdb+/q + a running q process)
    # grab third_party/kdb/c.o from https://github.com/KxSystems/kdb/tree/master/l64
    # and k.h from https://github.com/KxSystems/kdb/blob/master/c/c/k.h
    q -p 5001   # separate terminal
    ./kdb_test

For low-latency experiments (see "OS tuning" above for what actually helped on this hardware):

    sudo cpupower frequency-set -g performance
    echo madvise | sudo tee /sys/kernel/mm/transparent_hugepage/enabled
    sudo swapoff -a
    taskset -c <core> ./hft_app
    taskset -c <different-physical-core> ./bench_client

## Design notes

- No `-ffast-math` — breaks IEEE 754, too risky in financial math.
- No `using namespace` in headers — keeps TUs clean.
- CMake sources listed explicitly, no GLOB (cmake won't pick up new files without a re-run).
- Prices are integer ticks from the wire inward. Decimal conversion (`to_ticks`, using `llround`) only happens at the edges.
- Standard Linux TCP stack, no kernel bypass in this repo yet (DPDK is future work). A kernel-level receive path (eBPF/XDP and AF_XDP feed handler) lives in a separate repo: [hft_project](https://github.com/poenitens-42/hft_project).
- The ~16 µs RTT vs ~50 ns LOB gap points straight at the kernel TCP stack as the bottleneck, not the order book — exactly what kernel bypass (DPDK/RDMA) would fix, and exactly why a blocking-socket design has the tuning ceiling it does above.

## Platform

- Ubuntu 24.04.4 LTS, bare metal, external 1TB drive, no hypervisor
- AMD Ryzen 7 7730U — Zen 3 "Barcelo-R", 8C/16T, 15W TDP (boosts ~55W), constant_tsc, nonstop_tsc, rdtscp, avx2
- GCC 13.3.0, C++20
- ASIO 1.24.0 standalone, no Boost
