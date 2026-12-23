# Talking about this project

Notes for presenting cpeed on a CV and in interviews for low-latency / quant developer roles.

## CV entry

**cpeed: low-latency trading system (C++20)**, github.com/tusharkanwaria/cpeed

- Built a deterministic event-driven trading engine (L3 order book, OMS, pre-trade risk,
  kill switch) with a ~50–70 ns mean market-data-to-decision path, allocation- and lock-free,
  with strategies as template parameters for static dispatch.
- Wrote a Binance market-data adapter from the socket up (TLS, HTTP/1.1, RFC 6455
  WebSocket, exact decimal parsing) implementing snapshot + diff-depth synchronisation with
  gap detection and resync; validated against a fault-injecting fake exchange.
- Designed a paper exchange with order latency, queue-position fills, depth-walking taker
  fills and maker/taker fees; an independent review found 3 optimistic-fill bugs, all fixed
  with regression tests.
- Backtests of recorded live sessions reproduce the live run bit for bit (same order hash
  and PnL); parallel parameter sweeps with held-out validation process ~1.3 M messages/s
  per core.
- Built backtest validation into the tooling: walk-forward and hold-out modes, a null test
  (on a random walk every strategy loses its costs), a planted-signal test, and a guard
  against the candle-replay look-ahead bias (open → low → high → close ordering).

Pick the two or three bullets closest to the role. For pure dev roles lead with the engine
and networking; for quant-dev roles lead with the paper exchange and validation.

## The two-minute walkthrough

1. **Shape.** "Everything is one event type and one clock. Market data, fills, operator
   commands all become 56-byte `InputEvent`s; the engine has no other input. So the same
   engine runs in a simulator, on live Binance data, and in backtests, and any session
   replays exactly."
2. **Hot path.** "One call chain: book update, strategy, risk, OMS. No allocation, locks or
   virtual calls. The book is an open-addressing hash table of orders plus a flat price
   ladder, about 15 ns per update."
3. **Honesty of results.** "The paper exchange models latency, queue position and fees,
   because those are what kill naive strategies. With 150 ms latency, even a market
   maker's quotes mostly fill as taker. I validate the backtester with a null test (random
   walk: every strategy loses its costs) and a planted signal (it finds it and keeps it out
   of sample)."
4. **Order gateway.** "Slow strategies trade through a signed Binance
   REST gateway: paper, then testnet, then live behind explicit flags. The hard part is not
   sending orders, it's knowing what happened to them. Every order has a client id written
   to an atomically replaced state file *before* it is sent; a crash or a `-1007`
   (execution status unknown) is resolved by looking the id up, never by resending. It's
   tested against a fake exchange that verifies signatures and injects rate limits,
   unknown statuses, partial fills and crashes mid-order."
5. **What I'd do next.** "Kernel bypass and SBE binary feeds for latency; the WebSocket
   user-data stream and order amendments for quoting strategies; multiple orders per side."

## Questions to expect, with answers grounded in the code

**Why a single-threaded engine?**
Tick-to-trade is then one function-call chain with zero cross-core hops (~50–100 ns each on
modern CPUs), and the engine is deterministic, so replay and debugging are trivial. Work
that must not block it (journaling) goes through SPSC queues to other threads. To scale,
shard instruments across engines, one per core. See `cpeed_sim --threaded` for the pinned
pipeline variant.

**How does your SPSC queue avoid false sharing and contention?**
Head and tail are on separate 64-byte cache lines. Each side keeps a cached copy of the
other side's index and only reloads it (acquire) when the queue looks full or empty, so the
common case touches no shared line. Release stores publish the slot before the index.
(`spsc_queue.hpp`)

**How do you delete from an open-addressing table without tombstones?**
Backward-shift deletion: after removing a slot, walk the probe chain and move back any
entry whose home position allows it, so chains never contain holes. (`order_book.hpp`,
`erase`)

**How do you keep a local order book in sync with Binance?**
Buffer the diff stream, fetch a REST snapshot, refetch if the snapshot is older than the
first buffered update, drop updates with `u <= lastUpdateId`, then require each update's
`U` to be `local + 1`; any skip means a lost message, so discard the book and resync.
Tested against a model exchange with in-flight messages, stale snapshots and lost updates.
(`binance/book_sync.hpp`)

**Why integers for prices?**
Floating point cannot represent 0.01 exactly, so sums drift and equality breaks. Prices
are ticks, quantities lots, both `int64`, converted from Binance's decimal strings exactly;
a value off the tick grid is rejected, not rounded.

**How do you know your backtest isn't lying?**
Three ways. (1) Live/backtest equivalence: a recorded session replays to the same orders and
PnL. (2) Null test: on a random walk every strategy loses about its costs. (3) Planted
signal: on data with a real trend the backtester finds it and it survives out of sample.
Plus an independent review of the fill model, which caught liquidity being reused across
consecutive taker orders.

**How do you avoid overfitting a backtest?**
Walk-forward: choose parameters only on data before each test period, report only the test
periods. Keep grids small and count every idea tried. Require a minimum number of trades
before a setting can be chosen (one walk-forward picked a setting with 3 trades in 3 years).
Compare with the right benchmark, here holding the same exposure. Keep a period you never
look at until the end.

**What is look-ahead bias? Give an example you found.**
Using information that wasn't available at decision time. Replaying a candle as
open→low→high→close for up bars decides the path using the close. A dip-buyer then buys the
exact low of every up bar: +38% in a week, versus −30% on the real trade sequence.

**What is queue position and how do you model it?**
At a price level, orders fill first-in-first-out. A new order joins behind everything
displayed. Trades at that price consume the queue ahead first; unexplained shrinkage is
treated as cancellations spread evenly. Fill only when the queue ahead is gone, or when
the market trades through the price. (`paper_exchange.hpp`)

**What are markouts?**
The mid price move N seconds after each fill, signed by our side. Consistently negative
markouts mean adverse selection: we get filled just before the price moves against us,
which is what happens to slow market makers.

**Tick-to-trade vs round trip?**
Tick-to-trade is internal reaction time: the triggering packet in at the NIC to our order out
at the NIC. Round trip is order out to ack back, dominated by the exchange. This project's
latency numbers are in-process; real tick-to-trade needs NIC hardware timestamps.

**What would you change for production?**
Kernel-bypass networking (ef_vi / DPDK / OpenOnload) with hardware timestamps; binary
feeds (SBE); `mmap`-backed journal; isolated cores with busy-polling and `_mm_pause`;
multiple orders per side with replace messages; a low-latency order gateway (WebSocket or
FIX order entry, user-data stream for fills) in place of REST polling.

**An order times out. What do you do?**
Never resend blindly: the order may have executed. `cpeed_trader` saves the client order id
before sending; on a timeout, 5xx or `-1007` it queries the order by that id. "Does not
exist" only counts after two lookups a second apart (the order may still be in flight);
if the outcome stays unknown, it halts with the order still recorded as pending, and the
next start resolves it. Only a 429 (rejected before the matching engine) is retried.

**How do you know your position is right?**
Two sources of truth that must agree: the state file (every fill, net of commission in
whichever asset it was charged) and the exchange balance. If the account holds less than
the program believes it bought, it halts rather than trading on a wrong position.

**How do you keep backtest and live trading from diverging?**
One engine and one code path: live and backtest differ only in where bytes come from, and a
recorded session replays to the same orders and PnL. Strategies computed outside the C++
code reach the trader only as a target-weights file, which it validates and executes with
its own safety rails.

## Be ready to say what it is not

It has not traded real money yet (the trader runs on testnet first). Speed numbers are
from a cloud VM, in-process. The strategies included are examples that exercise the engine,
not a claim of profit. Saying this plainly reads as competence in these interviews.
