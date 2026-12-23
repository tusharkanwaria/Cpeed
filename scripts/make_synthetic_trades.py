#!/usr/bin/env python3
"""Synthetic Binance-format trade files for validating the backtester.

  random  : a random walk with BTC-like volatility. There is nothing to predict, so a
            correct backtester must show every strategy losing roughly its costs.
  trend   : the same, plus persistent drifts that switch every few hours. A trend
            follower should find this edge and keep it on held-out data.

Output columns match data.binance.vision spot trades:
  id,price,qty,quoteQty,time(ms),isBuyerMaker,isBestMatch
"""
import argparse
import numpy as np

p = argparse.ArgumentParser()
p.add_argument("kind", choices=["random", "trend"])
p.add_argument("out")
p.add_argument("--days", type=float, default=14)
p.add_argument("--seed", type=int, default=1)
p.add_argument("--trades-per-sec", type=float, default=1.0)
a = p.parse_args()

rng = np.random.default_rng(a.seed)
n = int(a.days * 86400 * a.trades_per_sec)
dt = 1.0 / a.trades_per_sec
vol_per_sec = 0.50 / np.sqrt(365 * 86400)          # 50% annualised
ret = rng.normal(0, vol_per_sec * np.sqrt(dt), n)
if a.kind == "trend":
    # Regimes of 2-8 hours with a drift of +/-0.6 bp per minute (strong, for a clear test).
    drift = np.empty(n)
    i = 0
    while i < n:
        length = int(rng.uniform(2, 8) * 3600 / dt)
        drift[i:i + length] = rng.choice([-1, 1]) * 0.6e-4 / 60 * dt
        i += length
    ret += drift
price = 97000 * np.exp(np.cumsum(ret))
price = np.round(price, 2)
qty = np.round(rng.exponential(0.01, n), 5) + 0.00001
t0 = 1_735_689_600_000  # 2025-01-01T00:00:00Z
times = t0 + np.cumsum(rng.exponential(dt * 1000, n)).astype(np.int64)
buyer_maker = rng.random(n) < 0.5
with open(a.out, "w") as f:
    for k in range(n):
        f.write(f"{k + 1},{price[k]:.2f},{qty[k]:.5f},{price[k] * qty[k]:.8f},{times[k]},"
                f"{'true' if buyer_maker[k] else 'false'},true\n")
print(f"wrote {n} trades over {a.days} days to {a.out}")
