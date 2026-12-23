#!/usr/bin/env bash
# What latency and fees cost the fast strategies, on a real recorded order book.
# Replays one recording (cpeed_live --record) under different latencies and fee levels.
#
#   scripts/latency_study.sh session.rec [build_dir] [out_csv]
set -euo pipefail
REC=${1:?recording}; B=${2:-build}/cpeed_backtest; OUT=${3:-data/latency.csv}
mkdir -p "$(dirname "$OUT")"
echo "strategy,latency_ms,maker_bps,taker_bps,pnl,fees,volume,fills,maker_fills,taker_fills,markout_1s,markout_10s,markout_60s" > "$OUT"
for strat in mm imbalance; do
  for fee in "0 0" "7.5 7.5" "10 10"; do
    set -- $fee
    for lat in 5 50 150 300; do
      tmp=$(mktemp)
      $B --recording "$REC" --strategy "$strat" --latency-ms "$lat" --maker-bps "$1" --taker-bps "$2" \
         --max-loss 100000 --results-csv "$tmp" > /dev/null
      tail -1 "$tmp" | awk -F, -v s="$strat" -v l="$lat" -v m="$1" -v t="$2" \
        'BEGIN{OFS=","} {print s,l,m,t,$6,$15,$16,$12,$13,$14,$18,$19,$20}' >> "$OUT"
      rm -f "$tmp"
    done
  done
done
python3 -c "import csv,sys; r=list(csv.reader(open(sys.argv[1]))); w=[max(len(x[i]) for x in r) for i in range(len(r[0]))]; [print('  '.join(c.rjust(w[i]) for i,c in enumerate(x))) for x in r]" "$OUT"
python3 scripts/plot_latency.py "$OUT" docs/img/latency.png
