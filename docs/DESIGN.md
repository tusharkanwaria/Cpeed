# Design

How cpeed is put together and why. Each section names the files involved.

## 1. One event type, one clock

Every input to the engine is an `InputEvent` (`types.hpp`): a 56-byte, trivially copyable
struct for market data, execution reports, trades, recovery and operator commands. The
engine has **no other input**: no clock reads, no randomness, no I/O. Consequences:

- **Replay is exact.** Writing every event to a journal (`journal.hpp`) and replaying it
  reproduces the order stream bit for bit; tests compare an order-stream hash.
- **Time is the exchange's.** The engine's notion of "now" is the latest event timestamp.
  Risk rate windows, strategy EMAs and trading windows all run on it.
- **Live and backtest share one code path.** `Pipeline` (`pipeline.hpp`) connects a feed
  adapter, the engine and the paper exchange on exchange event time. `cpeed_live` and
  `cpeed_backtest` differ only in where bytes come from. A recorded live session replayed
  through `cpeed_backtest` gives the same orders, fills and PnL (checked in
  `test_backtest.cpp` and the integration test).

## 2. The hot path

`BasicEngine<Strategy>::on_event` (`engine.hpp`) is one call chain:

```
book update → (batch complete?) → strategy.on_book → strategy.quote → reconcile with OMS
            → PreTradeRisk::check (new orders only) → OrderRequest
```

- **No allocation after construction**, no locks, no syscalls, no exceptions.
- **Static dispatch.** The strategy is a template parameter, so `on_book`/`quote` calls are
  direct and inlinable. Apps choose a strategy at run time once, with
  `with_strategy(kind, []<class S>{...})` (a C++20 templated lambda); everything below is
  instantiated per strategy.
- **Batches.** A Binance depth update can change 20 levels. Events carry `kMoreInBatch` on
  all but the last, so the strategy reacts once to the finished book, never to a
  half-applied (possibly crossed) one.
- **Integer prices.** Prices are ticks and quantities are lots (`int64`). Binance's decimal
  strings are converted exactly (`decimal.hpp`); a value that does not land on the tick grid
  is rejected, never rounded. PnL is an integer count of pico-units of the quote currency
  (`unit_value = tick_e8 · step_e8 / 10⁴` per tick·lot).

### Order book (`order_book.hpp`)

- Order-by-order input, aggregated output. Orders live in an open-addressing hash table
  (65,536 slots, Fibonacci hashing, linear probing with **backward-shift deletion**, so no
  tombstones degrade lookups). Levels are a flat array of 4,096 ticks per side indexed by
  `price − base`; best bid/ask are cached indices, rescanned only when the best level empties.
- `clear()` is O(levels touched): slots are invalidated by bumping a generation counter
  instead of wiping 2 MB. This made backtests 8× faster, because the Binance adapter
  re-centres the window often (BTC moves 4,096 ticks = $41 in minutes).
- `best_excluding()` lets the market maker compute fair value from *other people's*
  liquidity, so its own quotes do not drag its fair value around.

### OMS and risk (`oms.hpp`, `risk.hpp`)

- One working order per side per instrument. States: `PendingNew → Live → PendingCancel`.
  An order is only gone when the exchange says so; fills that arrive during a pending cancel
  are applied, and a cancel reject restores `Live`.
- The strategy states *what it wants working*; the engine cancels orders that are no longer
  wanted, repriced, or larger than wanted, and sends new ones. Strategies never track order
  state, which removes a whole class of bugs ("I sent a cancel, so it's gone").
- Every new order passes `PreTradeRisk::check`: size, notional, price collar, position
  including open orders, self-cross, rate throttle. Cancels are never blocked, so the kill
  switch can always pull quotes. The loss limit is checked on every book update as well as
  on fills, on PnL net of fees.

## 3. The paper exchange (`paper_exchange.hpp`)

A backtest is only as honest as its fill model. The paper exchange sees the public book and
public trades and nothing else, and models the three things that kill naive strategies:

1. **Latency.** Requests take effect `latency` after the engine sent them. Because the
   engine runs on exchange time, this one number must cover *market data latency + decision
   + order latency* (≈ 2 × one-way when far from the exchange). Reports then arrive with no
   extra delay on that shifted clock. A cancel can lose the race against a fill.
2. **Queue position.** A passive order joins the back of the queue: `queue_ahead` = displayed
   size at its price. Trades at that price consume the queue first. When the displayed size
   drops by more than the trades explain, the difference is treated as cancellations spread
   evenly through the queue (we lose the same share of what is ahead of us). Trades *through*
   our price, or the opposite side moving onto it, fill us outright.
3. **Taking liquidity.** A marketable order walks the visible levels up to its limit, paying
   each level's price, flagged taker. The public book cannot show what we took, so the venue
   remembers it per level and will not sell the same displayed size twice; that memory fades
   as the feed shows the level shrinking. The remainder is cancelled (IOC), and the engine
   waits for the next market update before trying again.
4. **Being crossed.** If the other side moves onto a resting order's price, it fills up to
   the size displayed at or through that price (not the whole order). For synthetic books
   built from trade files this is switched off (`fill_on_cross`): only real trades count.
5. **Event ordering.** If the depth feed shows a level shrink before the trade message
   arrives, the drop is first treated as cancellations; a trade at that price within a second
   is matched against it, so the same quantity is never taken off the queue twice.

Fills are flagged maker or taker and the engine charges the matching fee. The paper venue
keeps its own position (a drop copy); every run checks the engine reconciles with it.

**Known simplifications:** one order per side; our resting orders do not change the public
book (our size is assumed small); the proportional-cancel assumption is a model, not a fact.

An independent review of this model found three optimistic-fill bugs (liquidity reused by
consecutive taker orders; a crossing synthetic quote filling a whole order; a trade filling
the order it triggered at zero latency). All are fixed, with regression tests in
`test_binance.cpp` (`test_paper_exchange`).

## 4. Market data

### Simulator feed (`feed_handler.hpp`, `protocol.hpp`, `sim_exchange.hpp`)

Fixed-layout little-endian messages in the spirit of ITCH/OUCH, copied with `memcpy` (no
unaligned-access UB). The feed handler takes the first copy of each sequence number from
lines A and B, buffers out-of-order messages in a window, and declares a gap (pull quotes,
fetch a snapshot) when a hole does not fill.

### Binance (`binance/`)

- `messages.hpp`: allocation-free pull JSON parser (`json_reader.hpp`) + exact decimals.
- `book_sync.hpp`: Binance's documented procedure: buffer diff updates, fetch a REST
  snapshot, refetch if it is older than the first buffered update, drop stale updates,
  resync whenever `U > local + 1`. Binance sends price levels, the engine wants orders, so
  each level becomes one synthetic order (growth = replace, shrink = partial reduce). The
  adapter keeps the full book and feeds the engine a 4,096-tick window, re-centred when the
  touch nears an edge.
- `driver.hpp`: routes combined-stream messages, records raw input, measures network latency.
- `net/`: TLS with certificate and hostname verification, HTTPS proxy via CONNECT, HTTP/1.1
  (content-length and chunked), RFC 6455 client (masking, fragmentation, ping/pong, close).

## 5. Threading

The engine is single-threaded by design: tick-to-trade is one call chain with no cross-core
hops, and the whole engine is deterministic. Work that must not block it goes through
SPSC queues (`spsc_queue.hpp`: cached head/tail indices, each on its own cache line):

- the journal writer thread (`journal.hpp`);
- in `cpeed_sim --threaded --core N`, the engine runs on its own pinned thread, connected
  to the exchange side by SPSC queues in both directions.

To scale out, shard instruments across several engines, one per core.

## 6. Backtesting tooling

- **Recording** (`binance/recording.hpp`): raw messages and snapshots, length-prefixed with
  receive time, plus symbol metadata. Read whole into memory and shared read-only by
  parallel backtest threads.
- **Trades backtests** (`backtest/trades.hpp`): Binance's free trade files contain no order
  book, so a one-level book is synthesised around each trade. Takers pay the spread; makers
  fill only on trade-throughs. Good for minute-scale strategies, wrong for queue games.
- **Trading window**: `EngineConfig::trade_from/until`. Out-of-sample runs replay from the
  start with trading disabled, so books and signals are warm when the window opens, using
  only past data.
- **Analytics** (`analytics.hpp`): equity sampled on a fixed exchange-time grid → annualised
  Sharpe and max drawdown; markouts at 1 s / 10 s / 60 s after each fill (qty-weighted) to
  measure adverse selection.

## 7. Order gateway (`binance/rest.hpp`, `trading/`, `apps/cpeed_trader.cpp`)

Built for slow strategies: long-only, a few trades a month.
That shapes the choices: REST polling instead of the WebSocket user-data stream, one
marketable limit IOC order at a time instead of resting quotes, and correctness over speed.

- **Shadow engine.** The strategy runs inside `BasicEngine<S>` fed by the same candle
  replay (`append_kline`) as the backtester, with the paper exchange filling it. Its
  position is the target. Live decisions therefore come from exactly the code that was
  backtested; the gateway only decides *how* to reach the target.
- **Planner** (`plan_rebalance`, pure function): caps the target, floors quantities to the
  lot step, prices the limit through the touch with integer arithmetic, rounds to the tick
  in the safe direction, applies the exchange's minimum order value, a tolerance band and
  daily limits. Spot only: never short, never sell more than this program bought.
- **Venue** interface with two implementations: `PaperVenue` (simulated fills at the live
  touch, Binance's fee conventions) and `BinanceVenue` (signed requests; testnet and live
  differ only in base URL and keys).
- **Exactly-once bookkeeping.** Before sending, the client order id is written to the state
  file (temp file + `rename`, so it is never half-written). Every outcome is classified as
  filled, not filled, rejected or **unknown**. Unknown (timeout after the request may have
  been sent, 5xx, `-1007`) is resolved by querying the order by client id, and `-2013`
  "does not exist" only counts when seen twice. Fills are booked from the exchange's fill
  list, with commission subtracted from whichever asset paid it. Writes are retried only on
  429 (rejected before matching); reads are retried on transient errors.
- **Halts are sticky.** Loss limit, STOP file, a balance below the booked position, an
  unresolved order, or a rejection that needs a human (balance, key, signature) write
  `halted=1` to the state file; the program refuses to trade until restarted with `--resume`.

## 8. Testing

| Test | What it proves |
|---|---|
| Book vs `std::map` model, 50k random ops | ladder, best prices, deletion |
| Feed handler: duplicates, reordering, gaps | A/B arbitration and recovery |
| BookSync vs model exchange, 20k updates with in-flight messages, stale snapshots, lost updates, 3,000-tick jumps | Binance sync procedure, window re-centring |
| Paper exchange scenarios | queue consumption, no double count, proportional cancels, depth walk, IOC, latency race |
| Fees, trading window, strategies on synthetic paths | accounting and strategy logic |
| Journal replay; recording replay | bit-exact determinism, live = backtest |
| `live_integration.py` against a fake Binance (TLS) | the real binary end to end, failure injection, 451 handling, certificate rejection |
| `test_trading.cpp` | request signing (Binance's documented vector), response parsers, the rebalancing planner, fee accounting, state file |
| `trader_integration.py` against a fake Binance REST API | `cpeed_trader` end to end across restarts: signature and filter checks, 429, `-1007` with and without execution, crash mid-order, partial fills, every halt, live-mode guards; state reconciled with the exchange after each step |
| CI: plain, ASan+UBSan, TSan | memory and thread safety |
