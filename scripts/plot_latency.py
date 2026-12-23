#!/usr/bin/env python3
"""Figure (docs/img/latency.png) from scripts/latency_study.sh output: gross edge per fill
(before fees) against latency, next to the fee per fill."""
import csv, sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

rows = [r for r in csv.DictReader(open(sys.argv[1])) if float(r["maker_bps"]) == 0]
fig, ax = plt.subplots(figsize=(7.5, 3.8), dpi=150)
for strat, color, label in (("imbalance", "#1a73e8", "order-book imbalance"), ("mm", "#d93025", "market maker")):
    pts = sorted((float(r["latency_ms"]), float(r["pnl"]) / float(r["volume"]) * 1e4) for r in rows if r["strategy"] == strat)
    ax.plot([p[0] for p in pts], [p[1] for p in pts], "o-", color=color, lw=1.6, label=f"{label}: edge per fill before fees")
for fee, style in ((10, "--"), (7.5, ":")):
    ax.axhline(fee, color="#5f6368", ls=style, lw=1)
    ax.text(5.3, fee + 0.25, f"Binance fee {fee:g} bps per fill", va="bottom", fontsize=8, color="#5f6368")
ax.axhline(0, color="#ccc", lw=0.8)
ax.set_xscale("log")
ax.set_xticks([5, 50, 150, 300]); ax.set_xticklabels(["5", "50", "150", "300"])
ax.set_xlabel("latency, ms (exchange event to our order at the exchange)")
ax.set_ylabel("bps of traded value")
ax.set_title("Real BTC + ETH order book, 49 minutes: the edge is tiny next to the fee", fontsize=10)
ax.legend(frameon=False, fontsize=8, loc="center left")
ax.grid(alpha=0.25)
for side in ("top", "right"):
    ax.spines[side].set_visible(False)
fig.tight_layout()
fig.savefig(sys.argv[2] if len(sys.argv) > 2 else "docs/img/latency.png")
print("wrote figure")
