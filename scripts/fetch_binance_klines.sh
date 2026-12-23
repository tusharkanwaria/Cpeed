#!/usr/bin/env bash
# Download Binance spot candles (klines) month by month from data.binance.vision.
#
#   scripts/fetch_binance_klines.sh BTCUSDT 2023-01 2026-11 [1m]
#
# Writes data/klines/<SYMBOL>-<interval>-<YYYY-MM>.csv, checksums verified, and prints
# the matching --klines arguments for cpeed_backtest.
set -euo pipefail
sym=${1:?symbol, e.g. BTCUSDT}; from=${2:?start YYYY-MM}; to=${3:?end YYYY-MM}; iv=${4:-1m}
command -v curl >/dev/null && command -v unzip >/dev/null || { echo "needs curl and unzip" >&2; exit 1; }
mkdir -p data/klines
args=""
m="$from"
while [[ "$m" < "$to" || "$m" == "$to" ]]; do
  name="$sym-$iv-$m"
  if [[ ! -f "data/klines/$name.csv" ]]; then
    url="https://data.binance.vision/data/spot/monthly/klines/$sym/$iv/$name.zip"
    if curl -fsS -o "data/klines/$name.zip" "$url" && curl -fsS -o "data/klines/$name.zip.CHECKSUM" "$url.CHECKSUM"; then
      (cd data/klines && sha256sum -c "$name.zip.CHECKSUM" >/dev/null) || { echo "checksum mismatch: $name" >&2; exit 1; }
      unzip -o -q "data/klines/$name.zip" -d data/klines && rm -f "data/klines/$name.zip" "data/klines/$name.zip.CHECKSUM"
    else
      echo "not available: $name" >&2
      rm -f "data/klines/$name.zip" "data/klines/$name.zip.CHECKSUM"
    fi
  fi
  [[ -f "data/klines/$name.csv" ]] && args+="--klines data/klines/$name.csv "
  m=$(date -u -d "$m-01 + 1 month" +%Y-%m)
done
echo "$args"
