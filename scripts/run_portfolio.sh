#!/usr/bin/env bash
# Run cpeed_trader once for each coin of a portfolio: meant for cron or a manual check-in.
# Default portfolio: BTC, ETH, SOL and BNB in equal weights, each with the trend filter.
#
#   MODE=paper    scripts/run_portfolio.sh                  # default: paper, 100 USDT per coin
#   MODE=testnet  EXPOSURE=250 scripts/run_portfolio.sh
#   MODE=live     EXPOSURE=50 scripts/run_portfolio.sh --confirm-real-money --max-position 60
#
# Each coin keeps its own state and journal in $DIR (default ./trading). Extra arguments go
# to every cpeed_trader call. Exit code: the worst of the runs (0 ok, 1 error, 3 halted).
set -uo pipefail
BIN=${BIN:-build/cpeed_trader}
MODE=${MODE:-paper}
EXPOSURE=${EXPOSURE:-100}
SYMBOLS=${SYMBOLS:-"BTCUSDT ETHUSDT SOLUSDT BNBUSDT"}
DIR=${DIR:-trading}
mkdir -p "$DIR"
worst=0
for sym in $SYMBOLS; do
  echo "== $sym"
  "$BIN" --mode "$MODE" --symbol "$sym" --exposure "$EXPOSURE" --once \
         --state "$DIR/$sym-$MODE.state" --stop-file "${STOP_FILE:-$DIR/STOP}" "$@"
  code=$?
  (( code > worst )) && worst=$code
done
exit $worst
