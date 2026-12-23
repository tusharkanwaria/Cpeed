#!/usr/bin/env python3
"""End-to-end test of cpeed_live against a local fake Binance (TLS, REST + WebSocket).

The fake follows Binance's wire formats and also misbehaves on purpose: the first depth
snapshot is stale, one depth update is never sent (a gap), the price jumps far enough to
force the book window to move, messages arrive fragmented, and the connection drops once.

    python3 tests/live_integration.py build/cpeed_live
    python3 tests/live_integration.py --serve 8443      # just run the fake, for manual tests
"""
import base64, hashlib, json, os, random, re, socket, ssl, struct, subprocess, sys, tempfile, threading, time

TICK = 100      # price ticks per 1.0 (tick size 0.01)
LOT = 100000    # lots per 1.0 (step size 0.00001)


def price_str(p):
    return f"{p // TICK}.{p % TICK:02d}000000"


def qty_str(q):
    return f"{q // LOT}.{q % LOT:05d}000"


class Market:
    """The fake exchange's true book, advanced one depth update at a time."""

    def __init__(self, seed=7):
        self.rng = random.Random(seed)
        self.lock = threading.Lock()
        self.mid = 9_700_000                      # 97000.00
        self.update_id = 1000
        self.bids, self.asks = {}, {}
        for k in range(1, 40):
            self.bids[self.mid - k] = self.rng.randint(1, 50000)
            self.asks[self.mid + k] = self.rng.randint(1, 50000)
        self.stale = self.snapshot()              # served once, then it is too old
        self.stale_served = False
        self.steps = 0
        self.gaps = self.jumps = 0

    def snapshot(self):
        return {"lastUpdateId": self.update_id,
                "bids": [[price_str(p), qty_str(q)] for p, q in sorted(self.bids.items(), reverse=True)],
                "asks": [[price_str(p), qty_str(q)] for p, q in sorted(self.asks.items())]}

    def step(self):
        """Returns (depth_update_payload or None if 'lost', list of trade payloads)."""
        self.steps += 1
        r = self.rng
        b, a = {}, {}

        def setb(p, q):
            b[p] = q
            if q: self.bids[p] = q
            else: self.bids.pop(p, None)

        def seta(p, q):
            a[p] = q
            if q: self.asks[p] = q
            else: self.asks.pop(p, None)

        move = r.randint(-2, 2)
        if self.steps in (150, 400):              # big jump: forces the window to re-centre
            move = 3000 if self.steps == 150 else -3000
            self.jumps += 1
        self.mid += move
        for p in [p for p in self.bids if p >= self.mid]: setb(p, 0)
        for p in [p for p in self.asks if p <= self.mid]: seta(p, 0)
        for _ in range(r.randint(1, 4)):
            setb(self.mid - r.randint(1, 30), r.randint(0, 50000))
            seta(self.mid + r.randint(1, 30), r.randint(0, 50000))
        for k in (1, 2):                          # keep the touch populated
            if self.mid - k not in self.bids: setb(self.mid - k, r.randint(1, 50000))
            if self.mid + k not in self.asks: seta(self.mid + k, r.randint(1, 50000))
        first = self.update_id + 1
        self.update_id += r.randint(1, 3)
        now = int(time.time() * 1000)
        upd = {"e": "depthUpdate", "E": now, "s": "BTCUSDT", "U": first, "u": self.update_id,
               "b": [[price_str(p), qty_str(q)] for p, q in b.items()],
               "a": [[price_str(p), qty_str(q)] for p, q in a.items()]}
        trades = []
        if self.steps % 3 == 0:                   # aggressive flow that trades through the touch
            bid, ask = max(self.bids), min(self.asks)
            trades.append({"e": "trade", "E": now, "s": "BTCUSDT", "t": self.steps, "p": price_str(bid - 1),
                           "q": qty_str(r.randint(100, 5000)), "T": now - 1, "m": True, "M": True})
            trades.append({"e": "trade", "E": now, "s": "BTCUSDT", "t": self.steps + 1, "p": price_str(ask + 1),
                           "q": qty_str(r.randint(100, 5000)), "T": now - 1, "m": False, "M": True})
        if self.steps == 250:                     # lost in transit
            self.gaps += 1
            return None, trades
        return upd, trades


class Conn:
    def __init__(self, sock, server):
        self.sock, self.server = sock, server
        self.wlock = threading.Lock()

    def send_frame(self, opcode, payload, fin=True):
        n = len(payload)
        head = bytes([(0x80 if fin else 0) | opcode])
        if n < 126: head += bytes([n])
        elif n <= 0xFFFF: head += bytes([126]) + struct.pack(">H", n)
        else: head += bytes([127]) + struct.pack(">Q", n)
        with self.wlock:
            self.sock.sendall(head + payload)

    def recv_exact(self, n):
        out = b""
        while len(out) < n:
            chunk = self.sock.recv(n - len(out))
            if not chunk: raise ConnectionError("closed")
            out += chunk
        return out

    def reader(self):
        """Reads client frames: they must be masked; pongs must echo our pings."""
        try:
            while True:
                h = self.recv_exact(2)
                opcode, masked, n = h[0] & 0x0F, h[1] & 0x80, h[1] & 0x7F
                if n == 126: n = struct.unpack(">H", self.recv_exact(2))[0]
                elif n == 127: n = struct.unpack(">Q", self.recv_exact(8))[0]
                if not masked:
                    self.server.errors.append("client frame not masked")
                    return
                mask = self.recv_exact(4)
                data = bytes(c ^ mask[i % 4] for i, c in enumerate(self.recv_exact(n)))
                if opcode == 0xA:
                    if data in self.server.ping_payloads: self.server.pongs += 1
                    else: self.server.errors.append(f"pong payload mismatch {data!r}")
                elif opcode == 0x8:
                    self.server.client_closes += 1
                    return
        except (ConnectionError, OSError, ssl.SSLError):
            pass


class FakeBinance:
    def __init__(self, port, certfile, keyfile, drop_after=None):
        self.market = Market()
        self.port = port
        self.drop_after = drop_after              # seconds into the first connection
        self.errors, self.ping_payloads = [], set()
        self.pongs = self.client_closes = self.connections = 0
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(certfile, keyfile)
        self.lsock = socket.create_server(("127.0.0.1", port))
        self.port = self.lsock.getsockname()[1]
        self.stop = threading.Event()

    def serve_forever(self):
        self.lsock.settimeout(0.2)
        while not self.stop.is_set():
            try:
                raw, _ = self.lsock.accept()
            except socket.timeout:
                continue
            raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)  # no Nagle delay on small frames
            threading.Thread(target=self.handle, args=(raw,), daemon=True).start()

    def handle(self, raw):
        try:
            sock = self.ctx.wrap_socket(raw, server_side=True)
        except (ssl.SSLError, OSError):
            return
        try:
            req = b""
            while b"\r\n\r\n" not in req:
                chunk = sock.recv(4096)
                if not chunk: return
                req += chunk
            head = req.split(b"\r\n\r\n")[0].decode()
            target = head.split(" ")[1]
            headers = {l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip() for l in head.split("\r\n")[1:] if ":" in l}
            if target.startswith("/stream"):
                self.websocket(sock, headers, target)
            else:
                self.rest(sock, target)
        except (ConnectionError, OSError, ssl.SSLError):
            pass
        finally:
            try: sock.close()
            except OSError: pass

    def rest(self, sock, target):
        m = self.market
        status, chunked = 200, False
        if "symbol=BLOCKED" in target:
            status, body = 451, {"code": 0, "msg": "Service unavailable from a restricted location"}
        elif target.startswith("/api/v3/exchangeInfo") and "symbol=BTCUSDT" in target:
            chunked = True
            body = {"timezone": "UTC", "serverTime": int(time.time() * 1000), "rateLimits": [], "exchangeFilters": [],
                    "symbols": [{"symbol": "BTCUSDT", "status": "TRADING", "baseAsset": "BTC", "quoteAsset": "USDT",
                                 "filters": [{"filterType": "PRICE_FILTER", "minPrice": "0.01000000",
                                              "maxPrice": "1000000.00000000", "tickSize": "0.01000000"},
                                             {"filterType": "LOT_SIZE", "minQty": "0.00001000",
                                              "maxQty": "9000.00000000", "stepSize": "0.00001000"}]}]}
        elif target.startswith("/api/v3/ticker/price"):
            body = {"symbol": "BTCUSDT", "price": price_str(m.mid)}
        elif target.startswith("/api/v3/depth"):
            with m.lock:
                if not m.stale_served:
                    m.stale_served = True
                    body = m.stale
                else:
                    body = m.snapshot()
        else:
            status, body = 400, {"code": -1121, "msg": "Invalid symbol."}
        data = json.dumps(body, separators=(",", ":")).encode()
        reason = {200: "OK", 400: "Bad Request", 451: "Unavailable For Legal Reasons"}[status]
        if chunked:
            half = len(data) // 2
            payload = b"".join(b"%x\r\n%s\r\n" % (len(c), c) for c in (data[:half], data[half:])) + b"0\r\n\r\n"
            sock.sendall(f"HTTP/1.1 {status} {reason}\r\nContent-Type: application/json\r\n"
                         f"Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n".encode() + payload)
        else:
            sock.sendall(f"HTTP/1.1 {status} {reason}\r\nContent-Type: application/json\r\n"
                         f"Content-Length: {len(data)}\r\nConnection: close\r\n\r\n".encode() + data)

    def websocket(self, sock, headers, target):
        key = headers.get("sec-websocket-key", "")
        accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        sock.sendall(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode())
        self.connections += 1
        first_connection = self.connections == 1
        conn = Conn(sock, self)
        threading.Thread(target=conn.reader, daemon=True).start()
        m = self.market
        started = last_ping = time.time()
        n = 0
        while not self.stop.is_set():
            if first_connection and self.drop_after and time.time() - started > self.drop_after:
                sock.shutdown(socket.SHUT_RDWR)   # abrupt drop: no close frame
                return
            with m.lock:
                upd, trades = m.step()
            n += 1
            if upd is not None:
                msg = json.dumps({"stream": "btcusdt@depth@100ms", "data": upd}, separators=(",", ":")).encode()
                if n % 7 == 0:                    # fragmented, with a ping in the middle
                    third = len(msg) // 3
                    conn.send_frame(0x1, msg[:third], fin=False)
                    payload = os.urandom(8)
                    self.ping_payloads.add(payload)
                    conn.send_frame(0x9, payload)
                    conn.send_frame(0x0, msg[third:2 * third], fin=False)
                    conn.send_frame(0x0, msg[2 * third:], fin=True)
                else:
                    conn.send_frame(0x1, msg)
            for t in trades:
                conn.send_frame(0x1, json.dumps({"stream": "btcusdt@trade", "data": t}, separators=(",", ":")).encode())
            if n == 30:                           # one very large message (64-bit length path)
                now = int(time.time() * 1000)
                big = {"stream": "btcusdt@trade", "data": {"e": "trade", "E": now, "s": "BTCUSDT", "t": 1,
                       "p": price_str(m.mid), "q": "0.00000000", "T": now, "m": True, "M": True, "pad": "x" * 70000}}
                conn.send_frame(0x1, json.dumps(big).encode())
            if time.time() - last_ping > 0.5:
                payload = os.urandom(8)
                self.ping_payloads.add(payload)
                conn.send_frame(0x9, payload)
                last_ping = time.time()
            time.sleep(0.005)


def make_cert(directory):
    cert, key = os.path.join(directory, "cert.pem"), os.path.join(directory, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-keyout", key,
                    "-out", cert, "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"],
                   check=True, capture_output=True)
    return cert, key


def main():
    if len(sys.argv) >= 3 and sys.argv[1] == "--serve":
        d = tempfile.mkdtemp()
        cert, key = make_cert(d)
        srv = FakeBinance(int(sys.argv[2]), cert, key)
        print(f"fake binance on https://localhost:{srv.port} (CA: {cert})")
        srv.serve_forever()
        return 0

    binary = sys.argv[1]
    backtest = os.path.join(os.path.dirname(binary), "cpeed_backtest")
    failures = []
    with tempfile.TemporaryDirectory() as d:
        cert, key = make_cert(d)
        srv = FakeBinance(0, cert, key, drop_after=2.0)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        env = dict(os.environ, SSL_CERT_FILE=cert)
        base = ["--rest-url", f"https://localhost:{srv.port}", "--ws-url", f"wss://localhost:{srv.port}"]
        journal = os.path.join(d, "live.journal")
        recording = os.path.join(d, "live.rec")
        run = subprocess.run([binary, *base, "--duration", "5", "--status", "1", "--journal", journal,
                              "--record", recording],
                             capture_output=True, text=True, env=env, timeout=60)
        out = run.stdout + run.stderr
        srv.stop.set()

        def num(pattern):
            m = re.search(pattern, out)
            return int(m.group(1)) if m else -1

        def check(cond, what):
            if not cond: failures.append(what)

        check(run.returncode == 0, f"exit code {run.returncode}")
        check(len(re.findall(r"BTCUSDT in sync at update", out)) >= 2, "synced at least twice (start, then after gap/reconnect)")
        check(num(r"too old (\d+)") >= 1, "stale snapshot detected")
        check(num(r"resyncs (\d+)") >= 1, "gap detected and resynced")
        check(num(r"recentres (\d+)") >= 1, "book window re-centred after the price jump")
        check(num(r"(\d+) reconnects") >= 1, "reconnected after the dropped connection")
        check(num(r"fills=(\d+)") > 0, "paper fills happened")
        check(num(r"book_errors=(\d+)") == 0, "no book errors")
        check(num(r"malformed=(\d+)") == 0, "no malformed messages")
        check("reconciliation=OK" in out, "positions reconcile with the paper venue")
        check(re.search(r"depth update\s+n=\d+", out) is not None, "depth latency measured")
        check(srv.pongs >= 2, f"pongs echoed pings ({srv.pongs})")
        check(not srv.errors, f"protocol errors seen by server: {srv.errors}")
        live_hash = re.search(r"order hash=([0-9a-f]+)", out)

        rep = subprocess.run([binary, "--replay", journal], capture_output=True, text=True, timeout=60)
        rep_hash = re.search(r"order hash=([0-9a-f]+)", rep.stdout)
        check(live_hash and rep_hash and live_hash.group(1) == rep_hash.group(1),
              "replay of the journal reproduces the live order stream")

        # Backtesting the recording reproduces the live paper session exactly.
        if os.path.exists(backtest):
            bt = subprocess.run([backtest, "--recording", recording], capture_output=True, text=True, timeout=60)
            bt_hash = re.search(r"order hash=([0-9a-f]+)", bt.stdout)
            check(bt.returncode == 0 and live_hash and bt_hash and live_hash.group(1) == bt_hash.group(1),
                  f"backtest of the recording reproduces the live session\n{bt.stdout}{bt.stderr}")
            live_pnl = re.search(r"performance \(net of fees\):\n  pnl ([+-][0-9.]+)", out)
            bt_pnl = re.search(r"performance \(net of fees\):\n  pnl ([+-][0-9.]+)", bt.stdout)
            check(live_pnl and bt_pnl and live_pnl.group(1) == bt_pnl.group(1), "same PnL live and in backtest")
        else:
            failures.append("cpeed_backtest not built next to cpeed_live")

        # A region Binance does not serve: clear error, non-zero exit.
        srv2 = FakeBinance(0, cert, key)
        threading.Thread(target=srv2.serve_forever, daemon=True).start()
        blocked = subprocess.run([binary, "--rest-url", f"https://localhost:{srv2.port}", "--ws-url",
                                  f"wss://localhost:{srv2.port}", "--symbols", "blocked"],
                                 capture_output=True, text=True, env=env, timeout=30)
        srv2.stop.set()
        check(blocked.returncode == 1 and "refused this location" in blocked.stderr, "HTTP 451 reported clearly")

        # Certificate verification is on: without the test CA the handshake must fail.
        env_nocert = {k: v for k, v in os.environ.items() if k not in ("SSL_CERT_FILE", "SSL_CERT_DIR")}
        srv3 = FakeBinance(0, cert, key)
        threading.Thread(target=srv3.serve_forever, daemon=True).start()
        untrusted = subprocess.run([binary, "--rest-url", f"https://localhost:{srv3.port}", "--ws-url",
                                    f"wss://localhost:{srv3.port}"], capture_output=True, text=True,
                                   env=env_nocert, timeout=30)
        srv3.stop.set()
        check(untrusted.returncode == 1 and "certificate" in untrusted.stderr, "untrusted certificate rejected")

    print(out)
    print(f"server: {srv.connections} connections, {srv.pongs} pongs, market steps {srv.market.steps}")
    if failures:
        print("FAILED:\n  " + "\n  ".join(failures))
        return 1
    print("live integration test passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
