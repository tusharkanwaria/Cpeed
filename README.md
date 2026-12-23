# cpeed

A low-latency trading system in C++20: a deterministic event-driven engine, an L3 order book,
a Binance market-data adapter and order gateway written from the socket up, a realistic paper
exchange, and a backtester that reproduces live sessions bit for bit.

Everything runs on one engine: a simulated exchange, live Binance market data with paper
fills, a backtester over recorded or historical data, and an order gateway that trades on
Binance (paper → testnet → live). Same engine, same strategies, same risk checks everywhere.

> **Real orders only on request.** `cpeed_trader` defaults to paper trading. Testnet needs
> testnet keys; real money needs real keys, `--confirm-real-money` and an explicit
> `--max-position`. See [docs/TRADING.md](docs/TRADING.md).

## What's in it

| Area | Highlights |
|---|---|
| **Hot path** | Event → L3 book → strategy → pre-trade risk → OMS in one call chain: **~50–70 ns/event** mean, p99 ~270 ns. No allocation, no locks, no virtual calls (strategies are template parameters). |
| **Order book** | Open-addressing order table + flat price ladder; **~15 ns** per add/cancel; O(1) clear via generation counter. |
| **Market data** | Binary A/B multicast-style feed with arbitration, gap detection and snapshot recovery (simulator). Binance WebSocket adapter implementing Binance's snapshot + diff-depth sync, with resync on gaps. |
| **Networking** | Own TLS (OpenSSL) + HTTP/1.1 + RFC 6455 WebSocket client, proxy support, reconnect with backoff. |
| **Order gateway** | Signed Binance REST (HMAC-SHA256), exchange filters, marketable limit IOC orders, idempotent client order ids, crash recovery from an atomically written state file, unknown-status (`-1007`) resolution, rate-limit handling, balance reconciliation, position/turnover/loss limits, STOP file. |
| **Paper exchange** | Fees (maker/taker), order latency, **queue-position model**, depth-walking taker fills that never reuse liquidity, cancel/fill races. Independently reviewed; every finding fixed with a regression test. |
| **Risk** | Size, notional, price collar, position incl. open orders, self-cross, rate throttle, loss-based kill switch (net of fees). |
| **Backtesting** | Backtests on recorded L2 sessions, Binance historical trades and klines; parallel parameter grids; walk-forward and hold-out evaluation; daily Sharpe, t-stats, drawdown, buy-and-hold benchmark, fill markouts (adverse selection). |
| **Strategies** | Market maker (microprice, inventory skew), trend following (long/short or long-only), channel breakout, mean reversion, order-book imbalance. |
| **Correctness** | Journal replay and recording replay are bit-exact; tests under ASan/UBSan and TSan in CI; randomized model-based tests of the book and the feed sync; failure-injection tests against fake Binance servers: market data (stale snapshots, lost updates, fragmented frames, dropped connections) and trading (rate limits, unknown order status, crashes mid-order, partial fills, bad signatures). |

## Quick start

Linux, CMake ≥ 3.20, GCC 12+ or Clang 15+, OpenSSL dev headers (`sudo apt install libssl-dev`).
Python 3 (standard library only) runs the integration tests against fake exchanges.

```bash
cmake -B build && cmake --build build -j && ctest --test-dir build

./build/cpeed_sim                                   # everything simulated
./build/cpeed_bench                                 # microbenchmarks
./build/cpeed_live --duration 600 --record btc.rec  # live Binance data, paper fills
./build/cpeed_backtest --recording btc.rec          # replays it exactly
./build/cpeed_trader                                # trend filter on live BTC prices, paper fills
```

Backtests on free historical data:

```bash
K=$(scripts/fetch_binance_klines.sh BTCUSDT 2023-01 2026-11 15m)   # downloads, prints --klines args
./build/cpeed_backtest $K --capital 1000 --quote-value 200 --max-position 100000 \
    --strategy trend --param fast_s=86400 --param slow_s=604800,1209600 --walk-forward 4
```

`--help` on any program lists every option; strategies and their parameters are listed there too.

## Programs

| Program | Purpose |
|---|---|
| `cpeed_sim` | Whole stack against a simulated matching engine: binary feed on lossy A/B lines, order-entry protocol, drop copy, journal. `--threaded --core N` runs the engine on its own pinned thread with SPSC queues. |
| `cpeed_live` | Engine on live Binance spot data with the paper exchange. `--strategy`, `--latency-ms`, fees, `--record` (raw session), `--journal` (engine inputs). |
| `cpeed_backtest` | Same engine over `--recording` files, `--trades` or `--klines` CSVs. Grids run in parallel; `--walk-forward K` and `--split F` keep results out of sample; `--equity-csv`, `--results-csv`. |
| `cpeed_trader` | Runs a slow strategy on live Binance candles and keeps a position in line with it: `--mode paper` (default), `testnet` or `live`; or holds the weights of an external target-weights file (`--targets`); trade journal, Telegram alerts. `scripts/run_portfolio.sh` runs it across coins, `scripts/trader_report.py` turns the journals into FIFO gains by financial year. Runbook: [docs/TRADING.md](docs/TRADING.md). |
| `cpeed_bench` | Microbenchmarks; prints a Markdown table. |

## Architecture

```
            live: Binance WebSocket + REST           backtest: recording / trades CSV
                         │                                       │
                         ▼                                       ▼
            binance::Driver (parse, BookSync, window)    backtest::TradeTape
                         └──────────────┬────────────────────────┘
                                        ▼   InputEvent (56 bytes, trivially copyable)
   ┌──────────────────── Pipeline: one clock = exchange event time ─────────────────────┐
   │  BasicEngine<Strategy>:  OrderBook → Strategy → PreTradeRisk → OrderManager        │
   │        ▲ fills / acks                                    │ OrderRequest            │
   │        └──────────── PaperExchange (latency, queue, fees) ◄┘                        │
   └────────────────────────────────────────────────────────────────────────────────────┘
        │ every input event                 │ fills, mids              │ order stream
        ▼                                   ▼                          ▼
   JournalWriter (SPSC → thread)     PerformanceTracker          OrderHash (replay check)
```

The simulator (`cpeed_sim`) uses the same engine with its own binary feed handler, wire
protocols and matching engine. Details and the reasoning behind each choice:
[docs/DESIGN.md](docs/DESIGN.md).

## Performance

On a shared 2-vCPU cloud VM (noisy; a tuned box with isolated cores does better). Full
table and method: [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

| Benchmark | Result |
|---|---|
| Engine, market data event → decision (mean) | 50–70 ns |
| Engine per event, distribution | p50 ~95 ns, p99 ~270 ns |
| Order book add/cancel | ~15 ns |
| SPSC queue | 130–240 M msgs/s; round trip between threads p50 ~500–700 ns |
| Binance message → book sync → engine → paper fill | ~0.78 µs (~1.3 M msgs/s backtest speed) |

Over the internet the engine is not the bottleneck: from India, Binance (AWS Tokyo) is
~70–100 ms away, about a million times the engine's reaction time. The live summary reports
both, so you can see where time goes.

## Testing

- Unit and model-based tests for the book, the feed synchronisation, the OMS, risk, the paper
  exchange and the backtester (`tests/*.cpp`), run under ASan/UBSan and TSan in CI.
- Live/backtest equivalence: a recorded session replays to the same order hash and PnL.
- `tests/live_integration.py` runs `cpeed_live` against a fake Binance market-data server
  that injects stale snapshots, lost updates, fragmented frames and dropped connections.
- `tests/trader_integration.py` runs `cpeed_trader` against a fake Binance REST API that
  checks signatures, filters and balances and injects rate limits, unknown order status,
  partial fills and crashes mid-order.

## Documentation

- [docs/DESIGN.md](docs/DESIGN.md): architecture, hot path, determinism, the paper exchange model, testing
- [docs/TRADING.md](docs/TRADING.md): running the trader on paper, testnet and live; safety rails; how it is tested
- [docs/BENCHMARKS.md](docs/BENCHMARKS.md): numbers and how they were measured
- [docs/INTERVIEW.md](docs/INTERVIEW.md): talking points and likely questions

## Limitations

- One working order per side per instrument; no replace messages (cancel + new).
- No historical spot order book exists for free, so `--trades` and `--klines` backtests use a
  synthetic book. Queue-sensitive strategies need recorded sessions (`cpeed_live --record`).
  Candles are replayed open → close only, which avoids look-ahead but hides intrabar moves.
- Positions open at the end of a backtest window are marked to mid, not liquidated.
- `cpeed_trader` is for slow strategies (REST polling, IOC orders, one symbol per process).
  Quoting strategies would need the WebSocket user-data stream and order amendments.
