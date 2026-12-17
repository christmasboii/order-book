# Limit Order Book & Matching Engine (C++20)

A single-instrument exchange matching engine: a price-time priority limit
order book, a lock-free queue that feeds it from another thread, and a TCP
gateway that traders connect to. Tested against a reference model with
randomized order flow, and checked under AddressSanitizer, UBSan and
ThreadSanitizer in CI.

```
 trader A ─┐                      ┌──────────── matching thread ────────────┐
 trader B ─┼─ TCP ─► gateway ─► [SPSC ring] ─► OrderBook (price-time FIFO) ─► [SPSC ring] ─► gateway ─► fills/acks
 trader C ─┘   (select loop)      └─────────────────────────────────────────┘
```

## Results

Synthetic flow (≈30% cancels, ≈10% of orders cross the spread), `-O3`,
measured by the CI job on a GitHub-hosted Linux runner (1M operations):

| | |
|---|---|
| Median latency per book operation | **60 ns** (p90 210 ns, p99 590 ns, p99.9 1.3 µs) |
| Book-only throughput | **8.1 M ops/s**, including the cost of timing every op |
| End-to-end through both SPSC queues and the matching thread | **5.3 M orders/s** |

Every push re-runs the benchmark; see the "Benchmark" step in the Actions tab.

## Features

- **Order types:** limit, market; time-in-force **GTC**, **IOC**, **FOK**
- **Amendments:** cancel, reduce quantity (keeps queue priority), replace
  (cancel/new, loses priority) — the same rules most real exchanges use
- **Matching:** price-time priority, trades print at the resting order's price,
  one aggressive order can sweep several price levels
- **Engine thread** fed by a lock-free single-producer/single-consumer ring buffer
- **TCP gateway** with a human-readable text protocol (works with `nc`)
- **Tests:** 12 unit tests plus a differential test that replays 60,000 random
  orders through both this book and a naive O(n) reference book and checks
  that every trade matches exactly

## Build and run

Needs only a C++20 compiler (GCC 11+, Clang 14+, MSVC 2022). With CMake:

```bash
cmake -S . -B build && cmake --build build -j
./build/lob_tests          # unit + randomized tests
./build/lob_bench          # latency / throughput
./build/lob_server 9000    # start the gateway
python apps/demo_client.py # two traders trade against each other
```

Without CMake:

```bash
g++ -std=c++20 -O3 -Iinclude src/*.cpp tests/test_main.cpp -o tests -pthread
```

Talk to the gateway by hand with `nc 127.0.0.1 9000`:

```
LIMIT S 1 10050 100        -> ACK 1 filled=0 resting=100
LIMIT B 2 10060 30 IOC     -> FILL 2 B 30@10050 / ACK 2 filled=30 resting=0
CANCEL 1                   -> CANCELLED 1
```

## Layout

```
include/lob/types.hpp        ids, prices (integer ticks), sides, time-in-force
include/lob/object_pool.hpp  free-list allocator for orders
include/lob/order_book.hpp   the book                    src/order_book.cpp
include/lob/spsc_queue.hpp   lock-free ring buffer
include/lob/engine.hpp       matching thread + queues    src/engine.cpp
include/lob/protocol.hpp     text protocol parse/format
apps/lob_server.cpp          TCP gateway
bench/bench.cpp              benchmark
tests/test_main.cpp          tests (no external framework)
```

---

## Study guide: how it works and why

This section is written so you can explain every decision in an interview.

### 1. What an order book is

An exchange keeps, for each stock, every unfilled buy order (**bids**) and
sell order (**asks**). The highest bid and lowest ask are the **best bid/ask**;
the gap between them is the **spread**. A new order that is willing to pay at
least the best ask (or sell at most the best bid) **crosses** and trades
immediately; otherwise it **rests** in the book.

**Price-time priority:** better price first; at the same price, whoever came
first. That is why each price level is a FIFO queue.

**Why integer prices?** `0.1 + 0.2 != 0.3` in floating point. Prices are
stored as integer ticks (e.g. paise), so equality and ordering are exact.

### 2. Data structures (the core interview question)

| Need | Structure | Cost |
|---|---|---|
| Find the best price fast, keep prices sorted | `std::map<Price, Level>` (red-black tree), bids with `std::greater` | best price O(1) via `begin()`, new level O(log L) |
| FIFO of orders at one price, remove from the middle on cancel | **intrusive doubly linked list** (prev/next pointers inside `Order`) | append O(1), unlink O(1) |
| Cancel by order id | `std::unordered_map<OrderId, Order*>` | O(1) average |
| Avoid `new`/`delete` on every order | `ObjectPool` with a free list | O(1), no system allocator |

*L* is the number of distinct price levels, which is small in practice
(prices cluster near the spread), so O(log L) is cheap.

**Why intrusive lists instead of `std::list<Order>`?** The order *is* the list
node, so there is one allocation per order instead of two, and the hash map can
point straight at it. Cancel = hash lookup + four pointer writes.

**Alternatives you should be able to discuss:**
- A flat array indexed by price tick (`levels[price - min_price]`) gives O(1)
  level access and great cache locality, but needs a bounded price range and a
  way to find the next non-empty level (often a bitmap). Real HFT books often
  use this. The tree is simpler and has no range limit.
- A heap gives the best price fast but cannot remove an arbitrary price level
  cheaply, which cancels need.

### 3. Matching algorithm

```
while incoming has quantity and the opposite book is not empty:
    level = best opposite level
    if incoming has a limit and level's price is worse than the limit: stop
    for each resting order in level, oldest first:
        fill = min(incoming remaining, resting remaining)
        emit trade at the level's price
        remove resting order if fully filled
    remove level if empty
if quantity remains: GTC rests it, IOC/market drop it
```

**FOK** (fill-or-kill) first walks the opposite levels to check that enough
quantity exists within the limit, and only then matches, so it never leaves a
partial fill.

### 4. Threading: why a single matching thread

Matching has to be sequential to be fair: two orders cannot both be "first".
So the book runs on one thread with **no locks at all**. Other threads talk to
it through queues. This is how real exchanges (e.g. the LMAX design) work.

### 5. The lock-free SPSC ring buffer

One producer, one consumer, fixed power-of-two array, two counters:

- the producer writes the slot, then publishes it with a **release** store to
  `tail`; the consumer reads `tail` with an **acquire** load, so it is
  guaranteed to see the slot's contents. No mutex, no compare-and-swap.
- `head` and `tail` live on **separate 64-byte cache lines** (`alignas(64)`).
  If they shared a line, every write by one core would invalidate the other
  core's copy (**false sharing**), which can cost ~100 ns per operation.
- each side keeps a **cached copy** of the other side's counter and only
  re-reads the shared atomic when the queue looks full or empty.

Interview follow-ups: *Why not `std::queue` + mutex?* Locks can put a thread
to sleep and wake it later, adding microseconds of jitter. *Why not MPMC?*
Multiple producers need CAS loops; SPSC is the simplest correct case and is all
this design needs.

### 6. Networking

- `select()` multiplexes many client sockets on one thread (portable across
  Linux and Windows; `epoll`/`io_uring` would scale further on Linux).
- `TCP_NODELAY` disables Nagle's algorithm, which would otherwise hold small
  messages back for up to ~40 ms to batch them.
- TCP is a byte stream, not a message stream: one `recv` can hold half a line
  or three lines, so the gateway buffers per client and splits on `\n`.
- Each client's order ids are namespaced as `(client << 32) | id`.

### 7. How it is tested

- **Unit tests** for each rule (priority, sweeps, IOC, FOK, market, reduce vs
  replace priority, rejects, queue ordering across threads, engine routing).
- **Differential testing:** a deliberately simple reference book (a vector,
  scanned linearly) is easy to trust. Both books get the same 3,000 random
  operations × 20 seeds and must produce identical trades.
- **Sanitizers in CI:** ASan (memory errors), UBSan (undefined behaviour),
  TSan (data races in the queue and engine).

### 8. Ideas for extension

Flat-array price ladder with a bitmap · binary protocol (e.g. fixed-size
structs) · market-data feed over UDP multicast · pinning the matching thread to
a core · multiple instruments sharded across threads · snapshot + replay
journal for crash recovery.
