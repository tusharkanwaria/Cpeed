#!/usr/bin/env bash
# Download Binance spot trade history (free, no account) from data.binance.vision.
#
#   scripts/fetch_binance_trades.sh BTCUSDT 2025-11-01 2025-11-30 [aggTrades|trades]
#
# Writes data/<SYMBOL>-<type>-<date>.csv, one file per day, checksums verified.
# aggTrades (default) is much smaller than trades and fine for minute-scale strategies.
# Then: cpeed_backtest --trades data/BTCUSDT-aggTrades-2025-11-01.csv --trades ... (in date order)
set -euo pipefail
sym=${1:?symbol, e.g. BTCUSDT}; from=${2:?start date YYYY-MM-DD}; to=${3:?end date YYYY-MM-DD}; type=${4:-aggTrades}
command -v curl >/dev/null && command -v unzip >/dev/null || { echo "needs curl and unzip" >&2; exit 1; }
mkdir -p data
args=""
d="$from"
while [[ "$d" < "$to" || "$d" == "$to" ]]; do
  name="$sym-$type-$d"
  if [[ ! -f "data/$name.csv" ]]; then
    url="https://data.binance.vision/data/spot/daily/$type/$sym/$name.zip"
    echo "fetching $url"
    if curl -fsS -o "data/$name.zip" "$url" && curl -fsS -o "data/$name.zip.CHECKSUM" "$url.CHECKSUM"; then
      (cd data && sha256sum -c "$name.zip.CHECKSUM" >/dev/null) || { echo "checksum mismatch for $name" >&2; exit 1; }
      unzip -o -q "data/$name.zip" -d data && rm -f "data/$name.zip" "data/$name.zip.CHECKSUM"
    else
      echo "  not available (yet): $name" >&2
      rm -f "data/$name.zip" "data/$name.zip.CHECKSUM"
    fi
  fi
  [[ -f "data/$name.csv" ]] && args+="--trades data/$name.csv "
  d=$(date -u -d "$d + 1 day" +%F)
done
echo "$args"
