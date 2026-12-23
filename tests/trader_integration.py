#!/usr/bin/env python3
"""End-to-end test of cpeed_trader against a local fake of Binance's spot REST API.

The fake checks what the real exchange checks (API key, HMAC signature, timestamp window,
price/lot/notional filters, balances) and keeps a virtual clock, so weeks of market can
pass between two runs of the trader. It can also misbehave on request: answer -1007
("execution status unknown") after executing or without executing an order, rate-limit
with 429 + Retry-After, fill only part of an order, or lose part of the balance.

Each step runs `cpeed_trader --once`, so every step also restarts the program from its
state file. After every step the test reconciles the trader's state with the exchange.

    python3 tests/trader_integration.py build/cpeed_trader
    python3 tests/trader_integration.py --serve 8099     # just run the fake, for manual tests
"""
import hashlib, hmac, json, math, os, random, subprocess, sys, tempfile, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qsl, urlsplit

KEY, SECRET = "testkey" + "A" * 57, "testsecret" + "B" * 54
TG_TOKEN, TG_CHAT = "123456:telegram-token", "-1001234"
BAR_MS = 15 * 60 * 1000
E8 = 10**8
TICK, STEP = 10**6, 1000          # 0.01 USDT, 0.00001 BTC (in units of 1e-8)
MIN_NOTIONAL = 5 * E8


def s8(v):
    """Integer scaled by 1e8 -> Binance's 8-decimal string."""
    sign = "-" if v < 0 else ""
    v = abs(v)
    return f"{sign}{v // E8}.{v % E8:08d}"


class Exchange:
    def __init__(self, seed=11):
        self.lock = threading.Lock()
        self.rng = random.Random(seed)
        self.bars = []                     # [open_ms, o, h, l, c, volume] prices in 1e-8
        self.price = 97_000 * E8
        self.next_open = 1_760_000_000_000 - 1_760_000_000_000 % BAR_MS
        self.set_clock(self.next_open)
        self.balances = {"BTC": 1 * E8, "USDT": 10_000 * E8, "BNB": 0, "ETH": 10 * E8}
        # A second market for the multi-symbol (target weights) tests. BTC stays the default.
        self.eth = {"price": 3_000 * E8, "bars": [], "rng": random.Random(seed + 1)}
        self.orders = []                   # dicts, newest last
        self.trades = []
        self.next_order_id = 1000
        self.next_trade_id = 1
        self.ask_qty = 10 * E8             # depth available at the touch
        self.faults = []                   # queued misbehaviours for POST /api/v3/order
        self.hide_next_lookups = 0         # answer -2013 to this many order queries
        self.requests = []
        self.alerts = []                   # Telegram messages received
        # History: ~55 days of noise, then 15 days of decline (the trend filter is flat).
        self.advance(55 * 96, 0.0)
        self.advance(15 * 96, -0.0006)

    def advance(self, bars, drift):
        for _ in range(bars):
            o = self.price
            path = [o]
            for _ in range(3):
                path.append(int(path[-1] * math.exp(drift / 3 + self.rng.gauss(0, 0.0012))))
            c = path[-1] // TICK * TICK
            self.bars.append([self.next_open, o, max(path + [c]), min(path + [c]), c, self.rng.randint(1, 50) * E8])
            self.price = c
            eo = self.eth["price"]
            ec = int(eo * math.exp(drift + self.eth["rng"].gauss(0, 0.002))) // TICK * TICK
            self.eth["bars"].append([self.next_open, eo, max(eo, ec), min(eo, ec), ec, 100 * E8])
            self.eth["price"] = ec
            self.next_open += BAR_MS
        # The clock restarts just after the last bar closed and then runs in real time, so
        # within one run of the trader no further bar closes.
        self.set_clock(self.next_open)

    def set_clock(self, virtual_ms):
        self.clock_base, self.real_base = virtual_ms, time.monotonic()

    @property
    def now(self):
        return self.clock_base + int((time.monotonic() - self.real_base) * 1000)

    def top(self, symbol="BTCUSDT"):
        px = self.eth["price"] if symbol == "ETHUSDT" else self.price
        return px - TICK, px

    def market(self, symbol):
        """(base asset, lot step) of a symbol."""
        return ("ETH", 10 * STEP) if symbol == "ETHUSDT" else ("BTC", STEP)

    # ---- order handling ----------------------------------------------------------
    def place(self, p):
        side, qty, price = p["side"], int(round(float(p["quantity"]) * E8)), int(round(float(p["price"]) * E8))
        symbol = p.get("symbol", "BTCUSDT")
        base, step = self.market(symbol)
        if p.get("type") != "LIMIT" or p.get("timeInForce") != "IOC":
            return 400, {"code": -1102, "msg": "test fake only takes LIMIT IOC"}
        if qty % step or price % TICK or qty < step:
            return 400, {"code": -1013, "msg": "Filter failure: LOT_SIZE or PRICE_FILTER"}
        if qty * price // E8 < MIN_NOTIONAL:
            return 400, {"code": -1013, "msg": "Filter failure: NOTIONAL"}
        if side == "BUY" and self.balances["USDT"] < qty * price // E8:
            return 400, {"code": -2010, "msg": "Account has insufficient balance for requested action."}
        if side == "SELL" and self.balances[base] < qty:
            return 400, {"code": -2010, "msg": "Account has insufficient balance for requested action."}
        bid, ask = self.top(symbol)
        fills = []
        executed = 0
        if side == "BUY" and price >= ask:
            executed = min(qty, self.ask_qty) // step * step
            px = ask
        elif side == "SELL" and price <= bid:
            executed = min(qty, self.ask_qty) // step * step
            px = bid
        order = {"symbol": symbol, "orderId": self.next_order_id, "orderListId": -1,
                 "clientOrderId": p["newClientOrderId"], "transactTime": self.now, "price": s8(price),
                 "origQty": s8(qty), "executedQty": s8(executed), "cummulativeQuoteQty": "0.00000000",
                 "status": "EXPIRED" if executed < qty else "FILLED", "timeInForce": "IOC",
                 "type": "LIMIT", "side": side, "workingTime": self.now, "selfTradePreventionMode": "EXPIRE_MAKER"}
        self.next_order_id += 1
        if executed:
            value = executed * px // E8
            if side == "BUY":
                fee, asset = executed // 1000, base             # 0.1% taken from what is bought
                self.balances["USDT"] -= value
                self.balances[base] += executed - fee
            else:
                fee, asset = value // 1000, "USDT"
                self.balances[base] -= executed
                self.balances["USDT"] += value - fee
            fill = {"price": s8(px), "qty": s8(executed), "commission": s8(fee), "commissionAsset": asset,
                    "tradeId": self.next_trade_id}
            self.trades.append({"symbol": symbol, "id": self.next_trade_id, "orderId": order["orderId"],
                                "price": s8(px), "qty": s8(executed), "quoteQty": s8(value), "commission": s8(fee),
                                "commissionAsset": asset, "time": self.now, "isBuyer": side == "BUY",
                                "isMaker": False, "isBestMatch": True})
            self.next_trade_id += 1
            fills.append(fill)
            order["cummulativeQuoteQty"] = s8(value)
        self.orders.append(order)
        return 200, dict(order, fills=fills)


EX = Exchange()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def reply(self, status, obj, headers=()):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self): self.handle_any("GET")
    def do_POST(self): self.handle_any("POST")
    def do_DELETE(self): self.handle_any("DELETE")

    def handle_any(self, method):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n).decode() if n else ""
        url = urlsplit(self.path)
        params = dict(parse_qsl(url.query, keep_blank_values=True))
        if url.path.startswith("/bot"):  # Telegram Bot API
            with EX.lock:
                ok = url.path == f"/bot{TG_TOKEN}/sendMessage" and dict(parse_qsl(body)).get("chat_id") == TG_CHAT
                if ok:
                    EX.alerts.append(dict(parse_qsl(body))["text"])
            self.reply(200 if ok else 401, {"ok": ok})
            return
        with EX.lock:
            EX.requests.append((method, url.path))
            status, obj, headers = self.route(method, url.path, url.query, params)
        self.reply(status, obj, headers)

    def check_signature(self, query, params):
        if self.headers.get("X-MBX-APIKEY") != KEY:
            return {"code": -2015, "msg": "Invalid API-key, IP, or permissions for action."}
        if "&signature=" not in query:
            return {"code": -1102, "msg": "Mandatory parameter 'signature' was not sent."}
        payload, sig = query.rsplit("&signature=", 1)
        if not hmac.compare_digest(hmac.new(SECRET.encode(), payload.encode(), hashlib.sha256).hexdigest(), sig):
            return {"code": -1022, "msg": "Signature for this request is not valid."}
        ts, window = int(params.get("timestamp", 0)), int(params.get("recvWindow", 5000))
        if ts > EX.now + 1000 or EX.now - ts > window:
            return {"code": -1021, "msg": "Timestamp for this request is outside of the recvWindow."}
        return None

    def route(self, method, path, query, p):
        if path == "/api/v3/time":
            return 200, {"serverTime": EX.now}, ()
        if path == "/api/v3/exchangeInfo":
            sym = p.get("symbol", "BTCUSDT")
            if sym not in ("BTCUSDT", "ETHUSDT"):
                return 400, {"code": -1121, "msg": "Invalid symbol."}, ()
            base, step = EX.market(sym)
            return 200, {"timezone": "UTC", "serverTime": EX.now, "symbols": [{
                "symbol": sym, "status": "TRADING", "baseAsset": base, "quoteAsset": "USDT",
                "filters": [
                    {"filterType": "PRICE_FILTER", "minPrice": "0.01000000", "maxPrice": "1000000.00000000", "tickSize": "0.01000000"},
                    {"filterType": "LOT_SIZE", "minQty": s8(step), "maxQty": "9000.00000000", "stepSize": s8(step)},
                    {"filterType": "NOTIONAL", "minNotional": "5.00000000", "applyMinToMarket": True,
                     "maxNotional": "9000000.00000000", "avgPriceMins": 5}]}]}, ()
        if path == "/api/v3/ticker/bookTicker":
            bid, ask = EX.top(p.get("symbol", "BTCUSDT"))
            return 200, {"symbol": p.get("symbol", "BTCUSDT"), "bidPrice": s8(bid), "bidQty": s8(EX.ask_qty),
                         "askPrice": s8(ask), "askQty": s8(EX.ask_qty)}, ()
        if path == "/api/v3/klines":
            start, limit = int(p.get("startTime", 0)), min(int(p.get("limit", 500)), 1000)
            bars = EX.eth["bars"] if p.get("symbol") == "ETHUSDT" else EX.bars
            rows = [b for b in bars if b[0] >= start][:limit]
            return 200, [[b[0], s8(b[1]), s8(b[2]), s8(b[3]), s8(b[4]), s8(b[5]), b[0] + BAR_MS - 1,
                          "0", 1, "0", "0", "0"] for b in rows], ()
        if path.startswith("/admin/"):
            return self.admin(path, p)

        err = self.check_signature(query, p)
        if err:
            return (401 if err["code"] == -2015 else 400), err, ()
        if path == "/api/v3/account":
            return 200, {"canTrade": True, "balances": [
                {"asset": a, "free": s8(v), "locked": "0.00000000"} for a, v in EX.balances.items()
                if v or p.get("omitZeroBalances") != "true"]}, ()
        if path == "/api/v3/order" and method == "POST":
            fault = EX.faults.pop(0) if EX.faults else None
            if fault == "429":
                return 429, {"code": -1003, "msg": "Too many requests."}, (("Retry-After", "1"),)
            if fault == "unknown_executed":
                EX.place(p)
                return 503, {"code": -1007, "msg": "Timeout waiting for response from backend server. "
                             "Send status unknown; execution status unknown."}, ()
            if fault == "unknown_lost":
                return 503, {"code": -1007, "msg": "Timeout waiting for response from backend server. "
                             "Send status unknown; execution status unknown."}, ()
            if fault == "partial":
                saved, EX.ask_qty = EX.ask_qty, 30 * STEP
                status, obj = EX.place(p)
                EX.ask_qty = saved
                return status, obj, ()
            status, obj = EX.place(p)
            return status, obj, ()
        if path == "/api/v3/order" and method == "GET":
            cid = p.get("origClientOrderId")
            match = [o for o in EX.orders if o["clientOrderId"] == cid]
            if not match or EX.hide_next_lookups > 0:
                EX.hide_next_lookups = max(0, EX.hide_next_lookups - 1)
                return 400, {"code": -2013, "msg": "Order does not exist."}, ()
            return 200, match[-1], ()
        if path == "/api/v3/myTrades":
            oid = int(p.get("orderId", -1))
            return 200, [t for t in EX.trades if t["orderId"] == oid], ()
        return 404, {"code": -1, "msg": "not in the fake: " + path}, ()

    def admin(self, path, p):
        if path == "/admin/advance":
            EX.advance(int(p["bars"]), float(p["drift"]))
        elif path == "/admin/fault":
            EX.faults.append(p["kind"])
        elif path == "/admin/balance":
            EX.balances[p["asset"]] = int(p["e8"])
        elif path == "/admin/crash":
            EX.advance(1, math.log(float(p["factor"])))
        elif path == "/admin/place":  # an order as if sent by a trader that then crashed
            return (200, EX.place({"side": p["side"], "quantity": p["quantity"], "price": p["price"], "type": "LIMIT",
                                   "timeInForce": "IOC", "newClientOrderId": p["id"]})[1], ())
        return 200, {"now": EX.now, "price": s8(EX.price), "balances": EX.balances, "orders": len(EX.orders)}, ()


def serve(port):
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


# ---- the test -------------------------------------------------------------------------
def main(trader):
    srv = serve(0)
    base = f"http://127.0.0.1:{srv.server_address[1]}"
    work = tempfile.mkdtemp(prefix="cpeed_trader_")
    state = os.path.join(work, "t.state")
    stop = os.path.join(work, "STOP")
    env = dict(os.environ, BINANCE_TESTNET_API_KEY=KEY, BINANCE_TESTNET_API_SECRET=SECRET,
               TELEGRAM_BOT_TOKEN=TG_TOKEN, TELEGRAM_CHAT_ID=TG_CHAT, TELEGRAM_API_URL=base)
    failures = []

    def check(cond, what):
        print(("ok    " if cond else "FAIL  ") + what)
        if not cond:
            failures.append(what)

    def admin(path, **kw):
        with EX.lock:
            Handler.admin(None, path, {k: str(v) for k, v in kw.items()})

    def run(*extra, mode="testnet", environ=None, state_file=None):
        cmd = [trader, "--mode", mode, "--rest-url", base, "--once", "--state", state_file or state, "--stop-file", stop,
               "--exposure", "100", "--warmup-days", "60", "--max-loss", "1000"] + list(extra)
        r = subprocess.run(cmd, env=environ or env, capture_output=True, text=True, timeout=120)
        out = r.stdout + r.stderr
        if os.environ.get("VERBOSE"):
            print(out)
        return r.returncode, out

    def read_state(path=None):
        kv = {}
        with open(path or state) as f:
            for line in f:
                k, _, v = line.rstrip("\n").partition("=")
                kv[k] = v
        return kv

    btc0 = EX.balances["BTC"]

    def reconciled(label):
        st = read_state()
        held = EX.balances["BTC"] - btc0
        check(int(st["managed_qty_e8"]) == held,
              f"{label}: state holds {s8(int(st['managed_qty_e8']))} BTC, exchange shows {s8(held)} bought")
        return st

    # 1. Declining market: the filter is flat, nothing is sent.
    code, out = run()
    check(code == 0 and len(EX.orders) == 0, "downtrend: no order")
    reconciled("downtrend")

    # 2. Ten days of rally: buy about 100 USDT worth, once.
    admin("/admin/advance", bars=960, drift=0.0006)
    code, out = run()
    check(code == 0 and len(EX.orders) == 1 and EX.orders[0]["side"] == "BUY" and EX.orders[0]["status"] == "FILLED",
          "uptrend: one buy, filled")
    st = reconciled("after buy")
    value = int(st["managed_qty_e8"]) * EX.price / E8 / E8
    check(85 < value < 115, f"position worth {value:.2f} USDT for exposure 100")

    # 3. Run again without new information: no second order.
    code, out = run()
    check(code == 0 and len(EX.orders) == 1, "restart at target: no duplicate order")

    # 4. Decline: sell everything this program bought, and nothing else.
    admin("/admin/advance", bars=960, drift=-0.0006)
    code, out = run()
    check(code == 0 and len(EX.orders) == 2 and EX.orders[1]["side"] == "SELL", "downtrend again: one sell")
    st = reconciled("after sell")
    # Binance only trades whole lot steps: what is left is dust below one step.
    check(int(st["managed_qty_e8"]) < STEP, "flat after the sell (dust below one lot step)")
    check(EX.balances["BTC"] >= btc0, "the account's own BTC was not touched")

    # 5. Rate limited on the order: retried after Retry-After, exactly one order.
    admin("/admin/advance", bars=960, drift=0.0006)
    admin("/admin/fault", kind="429")
    code, out = run()
    check(code == 0 and len(EX.orders) == 3, "429 + Retry-After: retried, one order")
    reconciled("after 429")

    # 6. Status unknown (-1007) but the order executed: found by client id, not resent.
    admin("/admin/advance", bars=960, drift=-0.0006)
    admin("/admin/fault", kind="unknown_executed")
    code, out = run()
    check(code == 0 and len(EX.orders) == 4 and EX.orders[3]["side"] == "SELL", "-1007 after execution: one sell, recovered")
    st = reconciled("after -1007 (executed)")
    check(st["pending_client_id"] == "", "no order left pending")

    # 7. Status unknown and the order never reached the matching engine: confirmed missing
    #    twice, recorded as not filled, and the next run trades normally.
    admin("/admin/advance", bars=960, drift=0.0006)
    admin("/admin/fault", kind="unknown_lost")
    code, out = run()
    check(code == 0 and len(EX.orders) == 4, "-1007 without execution: no order exists")
    reconciled("after -1007 (lost)")
    code, out = run()
    check(code == 0 and len(EX.orders) == 5 and EX.orders[4]["side"] == "BUY", "next run buys")
    reconciled("after retry")

    # 8. Crash between sending and recording: the state names an order the trader never
    #    heard back about; the next start looks it up and books it.
    admin("/admin/advance", bars=960, drift=-0.0006)
    st = read_state()
    held = int(st["managed_qty_e8"]) // STEP * STEP
    bid = EX.price - TICK
    admin("/admin/place", side="SELL", quantity=s8(held), price=s8(bid), id="cpeedt_crash_1")
    check(EX.orders[-1]["clientOrderId"] == "cpeedt_crash_1" and EX.orders[-1]["status"] == "FILLED",
          "crash recovery: the order sent before the crash executed on the exchange")
    text = open(state).read().replace("pending_client_id=\n", "pending_client_id=cpeedt_crash_1\n")
    text = text.replace("pending_side=\n", "pending_side=SELL\n")
    open(state, "w").write(text)
    code, out = run()
    check(code == 0 and "recovering order cpeedt_crash_1" in out and "recovered: FILLED" in out,
          "crash recovery: pending order looked up and booked as filled")
    check(len(EX.orders) == 6, "crash recovery: the sell was not sent twice")
    st = reconciled("after crash recovery")
    check(int(st["managed_qty_e8"]) < STEP, "crash recovery: flat")

    # 9. Partial fill (thin book): the part that filled is booked; the next run tops up.
    admin("/admin/advance", bars=960, drift=0.0006)
    admin("/admin/fault", kind="partial")
    code, out = run()
    check(code == 0 and EX.orders[-1]["status"] == "EXPIRED" and EX.orders[-1]["executedQty"] == s8(30 * STEP),
          "partial fill: IOC remainder expired")
    reconciled("after partial fill")
    n = len(EX.orders)
    code, out = run()
    check(code == 0 and len(EX.orders) == n + 1 and EX.orders[-1]["side"] == "BUY", "partial fill: topped up next run")
    reconciled("after top-up")

    # 10. Someone sells coins out of the account: the trader refuses to continue.
    real_btc = EX.balances["BTC"]
    admin("/admin/balance", asset="BTC", e8=int(read_state()["managed_qty_e8"]) // 2)
    code, out = run()
    check(code == 3 and "reconcile" in out, "balance below managed position: halted")
    alerts_before = len(EX.alerts)
    code, out = run()
    check(code == 3 and "HALTED" in out, "halt persists across restarts")
    check(len(EX.alerts) == alerts_before, "a persisting halt is not alerted again on every run")
    EX.balances["BTC"] = real_btc
    code, out = run("--resume")
    check(code == 0, "--resume clears the halt once reconciled")

    # 11. STOP file with --flatten-on-stop: sells and halts.
    open(stop, "w").close()
    n = len(EX.orders)
    code, out = run("--flatten-on-stop")
    check(code == 3 and len(EX.orders) == n + 1 and EX.orders[-1]["side"] == "SELL", "STOP file: flattened and halted")
    st = reconciled("after STOP")
    check(int(st["managed_qty_e8"]) < STEP and st["halted"] == "1", "STOP: flat and halted in the state file")
    os.remove(stop)
    code, out = run("--resume")
    check(code == 0, "resume after STOP")
    reconciled("after resume")

    # 12. Loss limit: a crash takes the position below -max-loss; sells and halts.
    if int(read_state()["managed_qty_e8"]) < STEP:
        admin("/admin/advance", bars=960, drift=0.0006)
        run()
    admin("/admin/crash", factor=0.5)
    st = read_state()
    pnl = (int(st["cash_e8"]) + int(st["managed_qty_e8"]) * EX.price // E8) / E8
    check(pnl < -20, f"after the crash the trader is down {pnl:.2f} USDT")
    n = len(EX.orders)
    code, out = run("--max-loss", f"{-pnl - 10:.2f}")
    check(code == 3 and "loss limit" in out and len(EX.orders) == n + 1, "loss limit: flattened and halted")
    reconciled("after loss limit")

    # Trade journal: one row per executed order of this state file, matching the exchange.
    import csv
    rows = list(csv.DictReader(open(os.path.join(work, "t.trades.csv"))))
    executed = {o["clientOrderId"] for o in EX.orders if o["executedQty"] != s8(0)}
    check({r["client_id"] for r in rows} == executed and len(rows) == len(executed),
          f"journal: {len(rows)} rows, one per executed order")
    held = sum(int(round(float(r["net_base"]) * E8)) for r in rows)
    check(held == int(read_state()["managed_qty_e8"]), "journal: net quantities add up to the position")
    check(any(r["reason"] == "recovered after restart" for r in rows), "journal: the recovered order is recorded")
    fills = [a for a in EX.alerts if " bought " in a or " sold " in a]
    halts = [a for a in EX.alerts if "HALTED" in a]
    check(len(fills) == len(rows), f"alerts: {len(fills)} fill messages for {len(rows)} fills")
    check(len(halts) == 3 and all(TG_TOKEN not in a for a in EX.alerts), f"alerts: {len(halts)} halt messages "
          "(balance, STOP, loss limit)")

    # The report's FIFO gains and losses account for every quote flow in the journal.
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts"))
    import trader_report, io, contextlib
    with contextlib.redirect_stdout(io.StringIO()) as buf:
        totals = trader_report.report([os.path.join(work, "t.trades.csv")])
    realised = sum(t["gains"] + t["losses"] for t in totals.values())
    flows = sum(float(r["net_quote"]) for r in rows)
    cost_held = float(buf.getvalue().split("at cost ")[1].split()[0]) if "at cost" in buf.getvalue() else 0.0
    check(abs(realised - (flows + cost_held)) < 0.02, f"report: realised {realised:.2f} = cash flows {flows:.2f} "
          f"+ cost of what is still held {cost_held:.2f}")

    # Portfolio runner (the fake lists one symbol).
    r = subprocess.run(["bash", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts", "run_portfolio.sh"),
                        "--rest-url", base], env=dict(env, BIN=trader, MODE="testnet", SYMBOLS="BTCUSDT",
                        DIR=os.path.join(work, "portfolio")), capture_output=True, text=True, timeout=120)
    check(r.returncode == 0 and os.path.exists(os.path.join(work, "portfolio", "BTCUSDT-testnet.state")),
          "run_portfolio.sh: runs each coin with its own state")

    # 13. Insufficient balance: rejected, halted (needs a human).
    st2 = os.path.join(work, "t2.state")
    EX.balances["USDT"], saved = 1 * E8, EX.balances["USDT"]
    admin("/admin/advance", bars=2880, drift=0.0006)  # long enough for the slow average to forget the crash
    code, out = run(state_file=st2)
    check(code == 3 and "-2010" in out, "insufficient balance: rejected and halted")
    EX.balances["USDT"] = saved

    # 14. Wrong secret: the exchange rejects the signature, nothing trades.
    bad = dict(env, BINANCE_TESTNET_API_SECRET="x" * 64)
    n = len(EX.orders)
    code, out = run(state_file=os.path.join(work, "t3.state"), environ=bad)
    check(code != 0 and len(EX.orders) == n and ("-1022" in out), "bad signature: rejected, nothing traded")

    # 15. Live mode needs explicit consent and an explicit cap; then it is the same code.
    live_env = dict(os.environ, BINANCE_API_KEY=KEY, BINANCE_API_SECRET=SECRET)
    code, out = run(mode="live", environ=live_env, state_file=os.path.join(work, "l.state"))
    check(code == 1 and "--confirm-real-money" in out, "live without --confirm-real-money refused")
    code, out = run("--confirm-real-money", mode="live", environ=live_env, state_file=os.path.join(work, "l.state"))
    check(code == 1 and "--max-position" in out, "live without --max-position refused")
    code, out = run("--confirm-real-money", "--max-position", "150", "--dry-run", mode="live", environ=live_env,
                    state_file=os.path.join(work, "l.state"))
    check(code == 0 and "REAL MONEY" in out and len(EX.orders) == n, "live --dry-run: decides, sends nothing")

    # 16. Paper mode: market data only, simulated fills, no keys needed.
    n = len(EX.orders)
    code, out = run(mode="paper", environ=dict(os.environ), state_file=os.path.join(work, "p.state"))
    pst = read_state(os.path.join(work, "p.state"))
    check(code == 0 and len(EX.orders) == n and int(pst["managed_qty_e8"]) > 0, "paper: simulated buy, nothing sent")

    # 17. Target-weights mode: a portfolio of BTC and ETH from a targets file.
    tdir = os.path.join(work, "targets_state")
    tfile = os.path.join(work, "targets.txt")

    def write_targets(weights, age_h=1.0, strategy="test_targets"):
        with open(tfile, "w") as f:
            f.write(f"# test\nstrategy {strategy}\nasof_ms {EX.now - int(age_h * 3600e3)}\n")
            for sym, w in weights.items():
                f.write(f"{sym} {w}\n")

    def run_targets(*extra, mode="testnet", environ=None):
        cmd = [trader, "--mode", mode, "--rest-url", base, "--once", "--targets", tfile, "--capital", "400",
               "--state-dir", tdir, "--stop-file", stop, "--max-loss", "1000"] + list(extra)
        r = subprocess.run(cmd, env=environ or env, capture_output=True, text=True, timeout=120)
        if os.environ.get("VERBOSE"):
            print(r.stdout + r.stderr)
        return r.returncode, r.stdout + r.stderr

    def held(sym):
        path = os.path.join(tdir, f"{sym}-testnet.state")
        if not os.path.exists(path):
            return 0
        return int(read_state(path)["managed_qty_e8"])

    n = len(EX.orders)
    write_targets({"BTCUSDT": 0.5, "ETHUSDT": 0.5})
    code, out = run_targets()
    new = EX.orders[n:]
    check(code == 0 and sorted(o["symbol"] for o in new) == ["BTCUSDT", "ETHUSDT"] and all(o["side"] == "BUY" for o in new),
          "targets: one buy per symbol")
    btc_val = held("BTCUSDT") * EX.price / E8 / E8
    eth_val = held("ETHUSDT") * EX.eth["price"] / E8 / E8
    check(185 < btc_val < 205 and 185 < eth_val < 205, f"targets: half of 400 USDT in each ({btc_val:.1f}, {eth_val:.1f})")
    n = len(EX.orders)
    code, out = run_targets()
    check(code == 0 and len(EX.orders) == n, "targets: rerun with the same weights sends nothing")
    write_targets({"ETHUSDT": 0.5})
    code, out = run_targets()
    new = EX.orders[n:]
    check(code == 0 and len(new) == 1 and new[0]["symbol"] == "BTCUSDT" and new[0]["side"] == "SELL"
          and held("BTCUSDT") < STEP, "targets: a symbol dropped from the file is sold")
    n = len(EX.orders)
    write_targets({"BTCUSDT": 0.5, "ETHUSDT": 0.5}, age_h=48)
    code, out = run_targets()
    check(code == 0 and len(EX.orders) == n and "hours old" in out, "targets: stale weights are not traded")
    write_targets({"BTCUSDT": 0.7, "ETHUSDT": 0.6})
    code, out = run_targets()
    check(code == 1 and "more than 1" in out and len(EX.orders) == n, "targets: weights above 100% are refused")
    write_targets({"BTCUSDT": 0.5, "ETHUSDT": 0.5})
    code, out = run_targets("--strategy", "trend")
    check(code == 1 and "alternatives" in out, "targets: cannot be combined with --strategy")
    open(stop, "w").close()
    code, out = run_targets("--flatten-on-stop")
    new = EX.orders[n:]
    st_btc = read_state(os.path.join(tdir, "BTCUSDT-testnet.state"))
    st_eth = read_state(os.path.join(tdir, "ETHUSDT-testnet.state"))
    check(code == 3 and any(o["symbol"] == "ETHUSDT" and o["side"] == "SELL" for o in new) and held("ETHUSDT") < 10 * STEP
          and st_btc["halted"] == "1" and st_eth["halted"] == "1", "targets: STOP flattens and halts every symbol")
    os.remove(stop)
    code, out = run_targets()
    check(code == 3, "targets: the portfolio halt persists until --resume")
    live_env = dict(os.environ, BINANCE_API_KEY=KEY, BINANCE_API_SECRET=SECRET)
    code, out = run_targets("--confirm-real-money", mode="live", environ=live_env)
    check(code == 1 and "--max-position" in out, "targets: live mode needs an explicit --max-position")

    # No signed request ever failed on the timestamp or the filters.
    srv.shutdown()
    print(f"{len(EX.orders)} orders, {len(EX.requests)} requests")
    if failures:
        print(f"{len(failures)} check(s) failed")
        return 1
    print("trader integration test passed")
    return 0


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--serve":
        serve(int(sys.argv[2]))
        print(f"fake Binance REST on http://127.0.0.1:{sys.argv[2]}  key {KEY}  secret {SECRET}")
        while True:
            time.sleep(3600)
    sys.exit(main(sys.argv[1]))
