# Trading with cpeed_trader

`cpeed_trader` runs a slow strategy on Binance spot and keeps a position in line with it.
By default it runs a long-only trend filter: hold a fixed
amount of the coin while its 1-day average is above its 14-day average (with a 50 bps
band), hold nothing otherwise.

It has three modes, meant to be used in this order:

| Mode | Orders go to | Money | Keys |
|---|---|---|---|
| `paper` (default) | nowhere: fills are simulated at the live best price, with fees | none | none |
| `testnet` | Binance Spot Test Network | fake | testnet key |
| `live` | Binance | **real** | real key, plus `--confirm-real-money` and `--max-position` |

The three modes share all the code except the last call that sends an order, so a week of
testnet trading exercises everything live trading will do.

## How it decides

1. On start it downloads 60 days of 15-minute candles and replays them through the same
   engine, strategy and candle replay as `cpeed_backtest` (the "shadow engine"). The
   shadow's position is the **target**.
2. Each cycle (default every 60 s) it adds newly closed candles, reads the best bid/ask and
   compares the target with what this program holds.
3. If they differ by more than 5% of the exposure and by more than Binance's minimum order
   value, it sends one **limit IOC** order priced 20 bps through the touch (a marketable
   limit: it fills now or not at all, and never at a worse price than the limit).

The strategy trades rarely: in the 2023–2026 study about once every week or two per coin.
Most cycles do nothing.

## Safety rails

| Rail | Default | What happens |
|---|---|---|
| Position cap | live: required (`--max-position`); else 1.5 × exposure | target is cut to the cap |
| Long only, own coins only | always | never shorts; never sells more than this program bought, so coins you already held are not touched |
| Daily turnover | 4 × exposure | no more buying or selling that day (exits on a halt are exempt) |
| Daily orders | 20 | same |
| Loss limit | 0.5 × exposure | sells what it bought and halts |
| STOP file | `./STOP` | halts; with `--flatten-on-stop` also sells first |
| Balance reconciliation | testnet/live | halts if the account holds less of the coin than this program thinks it bought |
| Unknown order outcome | always | looks the order up by its client id; if still unknown, halts (never resends blindly) |
| Rejections for balance, key or signature | always | halts |
| Rate limits (429/418) | always | waits for `Retry-After`; stops on a ban |

A halt is saved in the state file and survives restarts. After checking why, start again
with `--resume`. (After a loss-limit halt, `--resume` alone halts again at once: the loss is
still there. Raise `--max-loss` deliberately or start a new state file.)

**State file** (`cpeed_trader_<SYMBOL>_<mode>.state`): what this program bought, its cash
flow and fees, daily counters, halt status, and the client id of any order in flight. It
is written atomically before and after each order, so a crash at any point is recovered on
the next start: the in-flight order is looked up on Binance and booked once. Keep one state
file per symbol and mode, and do not trade the same symbol by hand from the same account
while it runs (it would not know about those trades, and reconciliation might halt it).

## Step 1: paper

```bash
./build/cpeed_trader                          # BTCUSDT, 100 USDT exposure, runs until Ctrl-C
./build/cpeed_trader --symbol ETHUSDT --once  # one cycle, then exit
```

Each cycle prints one line: bid/ask, target, holding, PnL, fees, and the reason for acting
or not (`at target`, `below target`, `daily order limit reached`, ...).

## Step 2: Binance testnet (fake money, real exchange software)

1. Open https://testnet.binance.vision, log in with GitHub, and choose
   *Generate HMAC_SHA256 Key*. Copy the API key and the secret (the secret is shown once).
   The testnet account comes with test balances; Binance resets them from time to time
   (if the coin balance drops below what the trader holds, it halts: start a fresh state).
2. Put the keys in the environment, not on the command line (command lines are visible to
   other users and end up in shell history):

   ```bash
   read -rs BINANCE_TESTNET_API_KEY && export BINANCE_TESTNET_API_KEY
   read -rs BINANCE_TESTNET_API_SECRET && export BINANCE_TESTNET_API_SECRET
   ./build/cpeed_trader --mode testnet --symbol BTCUSDT --exposure 100
   ```

3. Let it run for at least two weeks, long enough to see a buy *and* a sell. Try a
   restart in the middle, a `touch STOP`, and `--flatten`.

## Step 3: live (real money)

Only once paper and testnet behaved for weeks, and only with money you can afford to lose.

1. On Binance: API Management → create a key with **Enable Reading** and **Enable Spot &
   Margin Trading** only. **Never enable withdrawals.** Restrict the key to your IP
   address. A key that can only trade spot cannot move money out of the account.
2. Start small, below the size you eventually want:

   ```bash
   read -rs BINANCE_API_KEY && export BINANCE_API_KEY
   read -rs BINANCE_API_SECRET && export BINANCE_API_SECRET
   ./build/cpeed_trader --mode live --confirm-real-money \
       --symbol BTCUSDT --exposure 50 --max-position 60 --max-loss 15 --dry-run --once
   ```

   `--dry-run` prints what it would do without sending anything. Remove it to trade.

## Target-weights mode (strategies computed elsewhere)

A multi-coin strategy can be computed by any external job (for example a daily Python
script) and handed to the trader as a small text file:

```
strategy momentum_majors
asof_ms 1797379199999
BTCUSDT 0.500000
ETHUSDT 0.000000
```

`cpeed_trader --targets FILE --capital V` holds weight × V of each symbol, with every
safety rail above, per symbol: one state file and journal each in `--state-dir`, sells
before buys, and a symbol dropped from the file is sold. Extra rules for a portfolio:

- weights must be non-negative and add up to at most 1; anything else is refused;
- targets older than 36 hours (`--max-target-age-h`) are not traded, and an alert says the
  signal job may have stopped;
- a halt on any symbol (STOP, loss limit on the whole portfolio, reconciliation, unknown
  order) halts all of them; `--resume` clears it;
- live mode still needs `--confirm-real-money` and an explicit `--max-position` (per symbol).

Run the signal job first and the trader after it; if the signal job fails, leave the old
file in place: once it is older than 36 hours nothing is traded and positions stay as they are.

## Running the portfolio

The default portfolio is BTC, ETH, SOL and BNB in equal weights. `scripts/run_portfolio.sh`
runs one cycle per coin, each with its own state file and journal in `./trading`:

```bash
MODE=paper scripts/run_portfolio.sh                       # 100 USDT per coin
MODE=testnet EXPOSURE=250 scripts/run_portfolio.sh
MODE=live EXPOSURE=50 scripts/run_portfolio.sh --confirm-real-money --max-position 60
touch trading/STOP                                        # halts every coin
```

All coins share the account's USDT. Make sure it holds at least the sum of the exposures.

## Records and alerts

- **Trade journal**: every fill is appended to `<state name>.trades.csv` (time, side,
  client order id, quantity, average price, fee, holding after, reason). It is written
  before the state file, so a crash can repeat a row (same client id) but never lose one.
- **Report**: `python3 scripts/trader_report.py trading/*.trades.csv` prints trades, fees,
  holdings at cost and realised gains matched first-in-first-out, by Indian financial year
  (April to March), with losses listed separately because they cannot offset gains. Keep
  the journals: every sell is a taxable event.
- **Telegram alerts** on every fill and every new halt (a halt that persists is not
  repeated on every scheduled run):
  1. In Telegram, message `@BotFather`, send `/newbot`, and copy the token it gives you.
  2. Send any message to your new bot, then open
     `https://api.telegram.org/bot<TOKEN>/getUpdates` in a browser and copy
     `"chat":{"id":...}`.
  3. `export TELEGRAM_BOT_TOKEN=<token> TELEGRAM_CHAT_ID=<id>` next to the API keys.

  A failed alert is reported on stderr and never stops trading. The token is never printed.

## Running it without a server

The strategy works on daily-scale signals, so it does not need to run every second. Two
ways that work on a laptop:

- **Continuously** in a terminal (`tmux` or a spare window). Close it whenever; on the next
  start it catches up from the candles.
- **On a schedule** with `--once`, e.g. cron every 15 minutes:

  ```
  */15 * * * * cd ~/cpeed && . ./trader.env && MODE=testnet scripts/run_portfolio.sh >> trader.log 2>&1
  ```

  (`trader.env` exports the keys; make it readable only by you: `chmod 600 trader.env`, and
  never commit it.) Exit codes: 0 fine, 1 error (bad option, cannot reach Binance), 3 halted.

On Windows, build and run inside WSL (Ubuntu).

## What to expect

- A trend filter is a risk-reduction rule, not a money machine: it tends to cut drawdowns
  compared with holding the same amount, earns less in strong bull markets and loses money
  in choppy ones (whipsaws cost fees each time).
- Past results do not guarantee future ones. This is software, not financial advice.
- Taxes: in India, gains on crypto are taxed as virtual digital assets (currently a flat
  30%, losses cannot be set off against other income, plus 1% TDS on transfers). Every
  sell is a taxable event. Check the rules with a tax professional.

## How it is tested

`tests/trader_integration.py` runs the real binary against a local fake of Binance's REST
API that checks what Binance checks (API key, HMAC signature, timestamp window, price,
lot and notional filters, balances) and keeps a virtual clock so weeks pass between runs.
Every step restarts the program from its state file and reconciles it with the exchange:

- buy in an uptrend, no duplicate on restart, sell in a downtrend, the account's own coins untouched
- 429 with Retry-After (retried, one order), `-1007` after execution (looked up, booked
  once), `-1007` without execution (confirmed missing, retried next cycle)
- crash between sending and recording (recovered from the state file, not resent)
- partial fill of an IOC order, then a top-up
- balance lower than the bought position, STOP file, loss limit, insufficient balance,
  wrong secret: each halts, and the halt persists until `--resume`
- live mode refuses to start without `--confirm-real-money` and `--max-position`
- paper mode needs no keys and sends nothing

The target-weights mode is tested the same way, with BTC and ETH on the fake exchange:
one buy per symbol, no orders when re-run at target, a symbol dropped from the file is
sold, stale and over-100% targets are refused, STOP flattens and halts every symbol, the
halt persists, and live mode needs `--max-position`.

The same test checks that the trade journal has exactly one row per executed order and
adds up to the position, that the FIFO report accounts for every cash flow, that Telegram
alerts arrive for every fill and every new halt (and not again for a persisting one), and
that `run_portfolio.sh` runs.

`tests/test_trading.cpp` covers request signing (Binance's documented example), response
parsing, the rebalancing rules (caps, tick and lot rounding, minimum order value,
tolerance, daily limits), fee accounting and the state file.
