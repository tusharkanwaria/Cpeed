# Benchmarks

`./build/cpeed_bench` prints this table. Machine: shared cloud VM, 2 vCPU Intel Xeon @ 2.1 GHz,
GCC 13, `-O2`, no core isolation or frequency pinning. Absolute numbers on a tuned box
(isolated cores, `performance` governor, `-O3 -march=native`) will be lower and much steadier.

| Benchmark | Result | Notes |
|---|---|---|
| Order book add/cancel (L3, ~2k live orders) | 13–16 ns/op | hash table + flat price ladder, no allocation |
| Engine: market data event → decision (mean) | 51–70 ns/event | book update + strategy + risk + OMS (market maker) |
| Engine per event, distribution | p50 ~95 ns, p99 ~270 ns, p99.9 ~450 ns | per-call timing, includes ~20 ns timer cost |
| Binance depth JSON parse (20 levels) | ~950 ns/msg | allocation-free pull parser, exact decimals |
| Decimal string → integer ticks | ~16 ns | no floating point |
| Binance message → book sync → engine → paper exchange | ~0.78 µs/msg | ≈1.3 M msgs/s per core (backtest speed) |
| SPSC queue throughput (2 threads) | 130–240 M msgs/s | cached head/tail, 64-byte separated |
| SPSC round trip between threads | p50 ~500–700 ns | two cross-core cache-line transfers |

Ranges are across three runs. On this VM the noise is mostly the hypervisor.

## How each number is measured

- **Means** (`best_mean_ns`): time a loop of N operations, best of 5 repetitions. The best
  run is the one least disturbed by the scheduler, which is the right estimate of the code's
  own cost.
- **Distributions** time every call with `steady_clock` into a log-linear histogram
  (`metrics.hpp`, ~6% resolution). The ~20 ns cost of reading the clock is included, so
  p50 here is higher than the mean above.
- **Engine input** is a 300,000-step simulator session (adds, cancels, executions across 4
  instruments) captured once and replayed into a fresh engine, so the strategy, risk checks
  and OMS all do real work.
- **SPSC round trip** bounces a value between two threads through two queues; it measures
  cross-core cache-line transfer, which on a VM depends on where the vCPUs land.

## What these numbers mean, and don't

- This is **in-process** time. Tick-to-trade on real hardware adds the NIC, PCIe, kernel
  (or kernel-bypass) stack and the wire, and is measured with NIC hardware timestamps or
  a network tap. The README's live numbers separate network latency from local processing.
- Over the internet, the engine is irrelevant to latency: Binance is ~70–100 ms from India
  and a few ms from AWS Tokyo. The engine's speed matters for backtest throughput (millions
  of events per second per core) and would matter in a colocated setup.
- JSON parsing (~1 µs) is the slowest step on the Binance path. Binance's binary SBE
  streams would remove most of it.

## Where the time went (optimisations that mattered)

- **O(1) order book clear** (generation counter instead of wiping a 2 MB table): the Binance
  adapter re-centres the book window often, and this made trade-file backtests 8× faster
  (16.7 s → 2.1 s for 1.2 M trades).
- **Backward-shift deletion** in the order table: no tombstones, so lookups stay short
  under heavy add/cancel churn.
- **Batch flag on multi-level updates**: the strategy runs once per Binance update instead
  of once per changed level.
- **Static strategy dispatch**: strategies are template parameters, so calls inline.

## Live run against Binance

49 minutes of BTCUSDT + ETHUSDT from a cloud VM, December 2026 (`cpeed_live`, 258,688
messages, one disconnect with automatic resync, 0 book errors, positions reconciled):

| Measurement | p50 | p99 |
|---|---:|---:|
| Network: Binance event time → received here (trades) | 86 ms | 111 ms |
| Decode + book sync per message (TLS, JSON, exact decimals) | 1.0 µs | 131 µs |
| Engine per event | 320 ns | 2.3 µs |

The network is ~100,000× the engine's time. Under live load the engine is slower than in the
microbenchmark because its caches are shared with TLS, JSON and the kernel on two vCPUs.
