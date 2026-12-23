#!/usr/bin/env python3
"""Summarise cpeed_trader trade journals: trades, fees, position and realised gains.

    python3 scripts/trader_report.py trading/*.trades.csv

Realised gains are matched FIFO (first in, first out) and grouped by Indian financial year
(1 April - 31 March, UTC dates). Costs include fees: a buy's cost is the quote spent, a
sell's proceeds the quote received net of fees. India taxes gains on crypto ("virtual
digital assets") at a flat 30% and does not let a loss offset other gains, so losses are
listed separately and the tax estimate uses gains only. This is arithmetic, not tax advice.
"""
import csv, sys
from collections import defaultdict, deque


def fy(utc_time):
    y, m = int(utc_time[:4]), int(utc_time[5:7])
    start = y if m >= 4 else y - 1
    return f"FY{start}-{(start + 1) % 100:02d}"


def report(paths):
    totals = defaultdict(lambda: {"gains": 0.0, "losses": 0.0, "proceeds": 0.0})
    out = []
    for path in paths:
        rows = list(csv.DictReader(open(path)))
        seen, lots = set(), defaultdict(deque)  # per symbol: [qty, cost]
        fees = 0.0
        n = 0
        for r in rows:
            if r["client_id"] in seen:  # a crash can repeat a row; the client id is unique
                continue
            seen.add(r["client_id"])
            n += 1
            sym, qty, quote = r["symbol"], float(r["net_base"]), float(r["net_quote"])
            fees += float(r["fee_quote"])
            if qty > 0:
                lots[sym].append([qty, -quote])
                continue
            to_sell, proceeds, cost = -qty, quote, 0.0
            while to_sell > 1e-12 and lots[sym]:
                lot = lots[sym][0]
                take = min(lot[0], to_sell)
                cost += lot[1] * take / lot[0]
                lot[1] -= lot[1] * take / lot[0]
                lot[0] -= take
                to_sell -= take
                if lot[0] <= 1e-12:
                    lots[sym].popleft()
            if to_sell > 1e-12:
                print(f"warning: {path}: sold {to_sell} {sym} more than the journal bought", file=sys.stderr)
            g = proceeds - cost
            t = totals[(r["mode"], fy(r["utc_time"]))]
            t["proceeds"] += proceeds
            t["gains" if g >= 0 else "losses"] += g
        held = {s: sum(l[0] for l in q) for s, q in lots.items()}
        cost_held = {s: sum(l[1] for l in q) for s, q in lots.items()}
        for s in held:
            out.append(f"{path}: {n} trades, fees {fees:.4f}, holding {held[s]:.8f} {s} at cost {cost_held[s]:.2f}")
        if not held:
            out.append(f"{path}: {n} trades, fees {fees:.4f}")
    for line in out:
        print(line)
    if totals:
        print()
        print(f"{'mode':<8} {'year':<10} {'proceeds':>12} {'gains':>10} {'losses':>10} {'30% of gains':>13}")
        for (mode, year), t in sorted(totals.items()):
            print(f"{mode:<8} {year:<10} {t['proceeds']:12.2f} {t['gains']:10.2f} {t['losses']:10.2f} {0.3 * t['gains']:13.2f}")
    return totals


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    report(sys.argv[1:])
