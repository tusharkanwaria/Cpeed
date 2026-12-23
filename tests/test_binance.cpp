#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <vector>
#include "cpeed/binance/book_sync.hpp"
#include "cpeed/engine.hpp"
#include "cpeed/paper_exchange.hpp"

using namespace cpeed;
using namespace cpeed::binance;

static int failures = 0;
#define CHECK(c) \
    do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void test_decimal() {
    std::int64_t v;
    CHECK(parse_e8("97123.45", v) && v == 9712345000000);
    CHECK(parse_e8("0.00001000", v) && v == 1000);
    CHECK(parse_e8("5", v) && v == 500000000);
    CHECK(parse_e8("0.123456780", v) && v == 12345678);  // trailing zero beyond 8 dp is exact
    CHECK(!parse_e8("0.123456789", v));                   // would need rounding
    CHECK(!parse_e8("", v) && !parse_e8(".", v) && !parse_e8("1.2.3", v) && !parse_e8("1e5", v));
    CHECK(!parse_e8("99999999999999999999", v));
    CHECK(format_e8(9712345000000) == "97123.45" && format_e8(1000) == "0.00001" && format_e8(-150000000) == "-1.5");
    Scale sc{1'000'000, 1000};  // tick 0.01, step 0.00001
    Price p;
    Qty q;
    CHECK(sc.price("97123.45000000", p) && p == 9712345);
    CHECK(!sc.price("97123.455", p));  // not a multiple of the tick
    CHECK(sc.qty("0.00123000", q) && q == 123);
}

static void test_json() {
    JsonReader r(R"( {"a": [1, {"x": "y\"z"}, [true, false, null]], "b": -42, "c": "s"} )");
    std::int64_t b = 0;
    std::string_view c;
    CHECK(r.begin_object());
    for (std::string_view k; r.next_key(k);) {
        if (k == "b") CHECK(r.integer(b));
        else if (k == "c") CHECK(r.string(c));
        else CHECK(r.skip());
    }
    CHECK(r.ok() && b == -42 && c == "s");

    for (const char* bad : {R"({"a":1 "b":2})", R"({,"a":1})", R"({"a":1,})", R"([1 2])", R"({"a":1.5})", R"({"a")"}) {
        JsonReader j(bad);
        std::int64_t x;
        bool good = j.begin_object() || j.begin_array();
        if (good) {
            if (bad[0] == '{') {
                for (std::string_view k; j.next_key(k);) j.integer(x);
            } else {
                while (j.next_element()) j.integer(x);
            }
        }
        CHECK(!j.ok());
    }
}

static void test_messages() {
    const Scale sc{1'000'000, 1000};
    std::string_view stream, data;
    const char* env =
        R"({"stream":"btcusdt@depth@100ms","data":{"e":"depthUpdate","E":1700000000123,"s":"BTCUSDT",)"
        R"("U":157,"u":160,"b":[["97000.01","0.50000000"],["96999.99","0.00000000"]],"a":[["97000.02","1.25000000"]]}})";
    CHECK(parse_envelope(env, stream, data));
    CHECK(stream == "btcusdt@depth@100ms");
    DepthUpdate u;
    CHECK(parse_depth_update(data, sc, u));
    CHECK(u.first_id == 157 && u.last_id == 160 && u.event_ns == 1700000000123000000ull);
    CHECK(u.bids.size() == 2 && u.bids[0].price == 9700001 && u.bids[0].qty == 50000 && u.bids[1].qty == 0);
    CHECK(u.asks.size() == 1 && u.asks[0].qty == 125000);

    Trade t;
    CHECK(parse_trade(R"({"e":"trade","E":1700000000200,"s":"BTCUSDT","t":12345,"p":"97000.02",)"
                      R"("q":"0.00100000","T":1700000000199,"m":true,"M":true})", sc, t));
    CHECK(t.id == 12345 && t.price == 9700002 && t.qty == 100 && t.buyer_is_maker &&
          t.trade_ns == 1700000000199000000ull);

    Snapshot s;
    CHECK(parse_snapshot(R"({"lastUpdateId":1027024,"bids":[["4.00000000","431.00000000"]],)"
                         R"("asks":[["4.00000200","12.00000000"]]})", Scale{1, 1000}, s));
    CHECK(s.last_update_id == 1027024 && s.bids.size() == 1 && s.bids[0].price == 400000000 &&
          s.asks[0].price == 400000200 && s.asks[0].qty == 1200000);

    SymbolInfo info;
    const char* ex = R"({"timezone":"UTC","serverTime":1,"rateLimits":[{"rateLimitType":"REQUEST_WEIGHT"}],)"
                     R"("exchangeFilters":[],"symbols":[{"symbol":"BTCUSDT","status":"TRADING","baseAsset":"BTC",)"
                     R"("quoteAsset":"USDT","orderTypes":["LIMIT"],"filters":[{"filterType":"PRICE_FILTER",)"
                     R"("minPrice":"0.01000000","maxPrice":"1000000.00000000","tickSize":"0.01000000"},)"
                     R"({"filterType":"LOT_SIZE","minQty":"0.00001000","maxQty":"9000.00000000",)"
                     R"("stepSize":"0.00001000"},{"filterType":"NOTIONAL","minNotional":"5.00000000"}]}]})";
    CHECK(parse_exchange_info(ex, "BTCUSDT", info));
    CHECK(info.tick_e8 == 1'000'000 && info.step_e8 == 1000 && info.base_asset == "BTC" && info.quote_asset == "USDT");
    CHECK(!parse_exchange_info(ex, "ETHUSDT", info));
    std::int64_t px;
    CHECK(parse_ticker_price(R"({"symbol":"BTCUSDT","price":"97000.01000000"})", px) && px == 9700001000000);
}

// Applies BookSync output the way the engine does, and checks the invariants.
struct Replica {
    std::unique_ptr<OrderBook> book = std::make_unique<OrderBook>();
    bool ready = false, open_batch = false;
    int errors = 0;
    void operator()(const InputEvent& e) {
        switch (e.type) {
            case EventType::InstrumentStale: ready = false; break;
            case EventType::BookReset: book->reset(e.price); break;
            case EventType::BookReady: ready = true; break;
            case EventType::SnapshotOrder:
            case EventType::MdAdd: if (!book->add(e.id, e.side, e.price, e.qty)) ++errors; break;
            case EventType::MdReduce: if (!book->reduce(e.id, e.qty)) ++errors; break;
            default: ++errors;
        }
        open_batch = e.flags & kMoreInBatch;
    }
};

// Randomised check of the sync procedure against a model "exchange" book, with
// in-flight messages, stale snapshots, dropped updates (gaps) and large price jumps.
static void test_book_sync() {
    std::mt19937_64 rng(11);
    auto pick = [&](int lo, int hi) { return lo + static_cast<int>(rng() % static_cast<std::uint64_t>(hi - lo + 1)); };
    std::map<Price, Qty> bids, asks;  // the exchange's true book
    Price mid = 1'000'000;
    std::uint64_t id = 500;
    auto snapshot = [&] {
        Snapshot s;
        s.last_update_id = id;
        for (auto& [p, q] : bids) s.bids.push_back({p, q});
        for (auto& [p, q] : asks) s.asks.push_back({p, q});
        return s;
    };
    for (int k = 1; k <= 30; ++k) {
        bids[mid - k] = pick(1, 100);
        asks[mid + k] = pick(1, 100);
    }
    const Snapshot stale = snapshot();

    BookSync sync(0);
    Replica rep;
    std::deque<DepthUpdate> in_flight;
    int checks = 0, stale_served = 0, dropped = 0, jumps = 0;
    sync.start(0, rep);
    for (int step = 0; step < 20000; ++step) {
        // The exchange changes its book and publishes one update.
        DepthUpdate u;
        u.first_id = id + 1;
        id += static_cast<std::uint64_t>(pick(1, 3));
        u.last_id = id;
        u.event_ns = static_cast<Nanos>(step) * 1000;
        auto setb = [&](Price p, Qty q) { if (q) bids[p] = q; else bids.erase(p); u.bids.push_back({p, q}); };
        auto seta = [&](Price p, Qty q) { if (q) asks[p] = q; else asks.erase(p); u.asks.push_back({p, q}); };
        Price move = pick(-2, 2);
        if (pick(0, 999) == 0) {
            move = pick(0, 1) ? 3000 : -3000;
            ++jumps;
        }
        mid += move;
        for (auto it = bids.lower_bound(mid); it != bids.end();) setb((it++)->first, 0);
        for (auto it = asks.begin(); it != asks.end() && it->first <= mid;) seta((it++)->first, 0);
        for (int n = pick(1, 4); n > 0; --n) {
            setb(mid - pick(1, 30), pick(0, 100));
            seta(mid + pick(1, 30), pick(0, 100));
        }
        if (bids.empty()) setb(mid - 1, 10);
        if (asks.empty()) seta(mid + 1, 10);
        if (pick(0, 499) == 0) ++dropped;  // lost in transit
        else in_flight.push_back(u);

        // Deliver some of what is in flight.
        for (int n = pick(0, 3); n > 0 && !in_flight.empty(); --n) {
            sync.on_update(in_flight.front(), rep);
            in_flight.pop_front();
        }
        if (sync.wants_snapshot() && pick(0, 3) == 0) {
            const bool serve_stale = stale_served < 3 && pick(0, 1);
            stale_served += serve_stale;
            const auto r = sync.on_snapshot(serve_stale ? stale : snapshot(), rep);
            if (serve_stale) CHECK(r == BookSync::SnapshotResult::TooOld);
        }
        // With nothing in flight, the replica must equal the exchange inside the window.
        if (in_flight.empty() && sync.synced() && sync.local_update_id() == id) {
            ++checks;
            CHECK(rep.ready && !rep.open_batch);
            const Price base = rep.book->window_base();
            std::size_t in_window = 0;
            bool equal = true;
            for (auto& [p, q] : bids)
                if (p >= base && p < base + BookSync::kWindow) {
                    ++in_window;
                    equal &= rep.book->level_qty(Side::Buy, p) == q;
                }
            for (auto& [p, q] : asks)
                if (p >= base && p < base + BookSync::kWindow) {
                    ++in_window;
                    equal &= rep.book->level_qty(Side::Sell, p) == q;
                }
            CHECK(equal && rep.book->order_count() == in_window);
            CHECK(rep.book->has_bid() && rep.book->best_bid() == bids.rbegin()->first);
            CHECK(rep.book->has_ask() && rep.book->best_ask() == asks.begin()->first);
            if (!equal) break;
        }
    }
    CHECK(rep.errors == 0);
    CHECK(checks > 1000);
    CHECK(sync.stats().resyncs >= 1 && dropped >= 1);
    CHECK(sync.stats().too_old >= 1);
    CHECK(sync.stats().recenters >= 1 && jumps >= 1);
    std::printf("book sync: %d checks, %llu resyncs, %llu recentres, %llu snapshots\n", checks,
                (unsigned long long)sync.stats().resyncs, (unsigned long long)sync.stats().recenters,
                (unsigned long long)sync.stats().snapshots);
}

static void test_paper_exchange() {
    auto book = std::make_unique<OrderBook>();
    book->reset(9000);
    book->add(1, Side::Buy, 9998, 50);
    book->add(2, Side::Sell, 10002, 5);
    book->add(3, Side::Sell, 10003, 7);
    std::vector<InputEvent> out;
    auto rep = [&](const InputEvent& e) { out.push_back(e); };
    auto book_of = [&](InstrumentId) -> const OrderBook& { return *book; };

    // Queue position: join behind 50 at 9998.
    PaperExchange px;
    px.submit({(1 << 8) | 0, 9998, 10, 1, 0, Side::Buy, RequestType::New}, 1);
    CHECK(px.advance(1, book_of, rep));
    CHECK(out.size() == 1 && out[0].type == EventType::Ack && out[0].seq > PaperExchange::kPaperIdBase);
    CHECK(px.queue_ahead(0, Side::Buy) == 50);
    px.on_trade(0, 9998, 30, Side::Sell, 2, rep);  // eats 30 of the queue ahead of us
    CHECK(out.size() == 1 && px.queue_ahead(0, Side::Buy) == 20);
    book->reduce(1, 30);                             // the depth feed shows that trade...
    px.on_book(0, *book, 3, rep);
    CHECK(px.queue_ahead(0, Side::Buy) == 20);       // ...which is not counted twice
    book->reduce(1, 10);                             // a cancel: half of the remaining level
    px.on_book(0, *book, 4, rep);
    CHECK(px.queue_ahead(0, Side::Buy) == 10);       // assumed spread evenly: half of ours goes
    const Nanos later = 2'000'000'000;                // well after that drop (it was a cancel)
    px.on_trade(0, 9998, 15, Side::Sell, later, rep);  // 10 clears the queue, 5 fills us
    CHECK(out.size() == 2 && out[1].type == EventType::Fill && out[1].qty == 5 && out[1].leaves == 5 &&
          !(out[1].flags & kTakerFill));
    px.on_trade(0, 9997, 100, Side::Sell, later + 1, rep);  // trades through our price
    CHECK(out.size() == 3 && out[2].qty == 5 && out[2].price == 9998 && out[2].leaves == 0);
    CHECK(px.position(0) == 10);

    // Taking: walk 10002 x5 and 10003 x7, remainder expires.
    out.clear();
    px.submit({(2 << 8) | 0, 10003, 20, 2, 0, Side::Buy, RequestType::New}, 7);
    px.advance(7, book_of, rep);
    CHECK(out.size() == 4);
    CHECK(out[1].type == EventType::Fill && out[1].price == 10002 && out[1].qty == 5 && (out[1].flags & kTakerFill));
    CHECK(out[2].type == EventType::Fill && out[2].price == 10003 && out[2].qty == 7 && out[2].leaves == 8);
    CHECK(out[3].type == EventType::Cancelled && px.stats().ioc_remainders == 1);
    CHECK(px.position(0) == 22 && !px.working(0, Side::Buy));

    // Latency: the cancel loses the race against a fill.
    PaperExchange slow(PaperConfig{100, true});
    out.clear();
    slow.submit({(3 << 8) | 1, 10010, 4, 3, 0, Side::Sell, RequestType::New}, 0);
    CHECK(!slow.advance(50, book_of, rep) && out.empty());  // still in flight
    CHECK(slow.advance(100, book_of, rep) && out.size() == 1 && out[0].ts == 100);
    slow.submit({(3 << 8) | 1, 0, 0, 4, 0, Side::Sell, RequestType::Cancel}, 150);
    slow.on_trade(0, 10011, 9, Side::Buy, 200, rep);  // trades through while the cancel travels
    CHECK(out.size() == 2 && out[1].type == EventType::Fill && out[1].qty == 4);
    slow.advance(250, book_of, rep);
    CHECK(out.size() == 3 && out[2].type == EventType::CancelRejected);
    CHECK(slow.position(0) == -4);

    // Liquidity we took is not sold to us twice while the feed still shows it.
    out.clear();
    px.submit({(5 << 8) | 0, 10003, 20, 6, 0, Side::Buy, RequestType::New}, 8);
    px.advance(8, book_of, rep);
    CHECK(out.size() == 2 && out[0].type == EventType::Ack && out[1].type == EventType::Cancelled);  // nothing left
    CHECK(px.position(0) == 22);
    book->reduce(2, 5);  // the feed catches up: 10002 is gone, then a new seller arrives
    px.on_book(0, *book, 9, rep);
    book->add(4, Side::Sell, 10002, 4);
    px.on_book(0, *book, 10, rep);
    out.clear();
    px.submit({(6 << 8) | 0, 10002, 4, 7, 0, Side::Buy, RequestType::New}, 11);
    px.advance(11, book_of, rep);
    CHECK(out.size() == 2 && out[1].type == EventType::Fill && out[1].qty == 4 && px.position(0) == 26);

    // Depth update shows a trade before the trade message arrives: count it once.
    auto book2 = std::make_unique<OrderBook>();
    book2->reset(9000);
    book2->add(1, Side::Buy, 9998, 100);
    book2->add(2, Side::Sell, 10002, 100);
    auto book2_of = [&](InstrumentId) -> const OrderBook& { return *book2; };
    PaperExchange q;
    out.clear();
    q.submit({(1 << 8) | 0, 9998, 10, 1, 0, Side::Buy, RequestType::New}, 1);
    q.advance(1, book2_of, rep);
    book2->reduce(1, 50);
    q.on_book(0, *book2, 10, rep);
    CHECK(q.queue_ahead(0, Side::Buy) == 50);       // treated as cancels for now
    q.on_trade(0, 9998, 50, Side::Sell, 20, rep);   // ...it was this trade: not consumed again
    CHECK(q.queue_ahead(0, Side::Buy) == 50 && out.size() == 1);
    q.on_trade(0, 9998, 60, Side::Sell, 30, rep);   // a new trade: 50 ahead, then 10 to us
    CHECK(out.size() == 2 && out[1].qty == 10 && q.queue_ahead(0, Side::Buy) == 0);

    // A resting order crossed by the other side fills only up to the size shown.
    PaperExchange c;
    out.clear();
    c.submit({(1 << 8) | 1, 10003, 30, 1, 0, Side::Sell, RequestType::New}, 1);
    c.advance(1, book2_of, rep);
    book2->add(3, Side::Buy, 10004, 7);
    c.on_book(0, *book2, 2, rep);
    CHECK(out.size() == 2 && out[1].qty == 7 && out[1].price == 10003 && out[1].leaves == 23);
    PaperExchange nc(PaperConfig{0, true, false});  // synthetic books: crossing is not a fill
    out.clear();
    nc.submit({(1 << 8) | 1, 10006, 30, 1, 0, Side::Sell, RequestType::New}, 3);  // best bid is 10004
    nc.advance(3, book2_of, rep);
    CHECK(out.size() == 1 && nc.working(0, Side::Sell));
    book2->add(4, Side::Buy, 10007, 9);
    nc.on_book(0, *book2, 4, rep);
    CHECK(out.size() == 1);

    // Without the queue model, any trade at our price fills.
    PaperExchange loose(PaperConfig{0, false});
    out.clear();
    loose.submit({(4 << 8) | 0, 9998, 3, 5, 0, Side::Buy, RequestType::New}, 0);
    loose.advance(0, book_of, rep);
    loose.on_trade(0, 9998, 1, Side::Sell, 1, rep);
    CHECK(out.size() == 2 && out[1].type == EventType::Fill && out[1].qty == 1);
}

// BookSync + engine + paper exchange together: the engine quotes only on finished
// updates and when the instrument is synced, and positions reconcile.
static void test_engine_on_l2() {
    EngineConfig cfg;
    cfg.instruments = 1;
    cfg.strategy.half_spread = 1;
    cfg.per_instrument[0].unit_value = 7;
    auto engine = std::make_unique<Engine>(cfg);
    PaperExchange px;
    std::deque<InputEvent> pending;
    std::uint64_t mid_batch_orders = 0;
    auto sink = [&](const InputEvent& e) { pending.push_back(e); };
    auto drain = [&] {
        while (!pending.empty()) {
            const InputEvent e = pending.front();
            pending.pop_front();
            std::vector<OrderRequest> reqs;
            engine->on_event(e, [&](const OrderRequest& r) { reqs.push_back(r); });
            if (!reqs.empty() && (e.flags & kMoreInBatch)) ++mid_batch_orders;
            for (const auto& r : reqs) px.submit(r, e.ts);
            px.advance(e.ts, [&](InstrumentId) -> const OrderBook& { return engine->book(0); }, sink);
            if ((e.type == EventType::MdAdd || e.type == EventType::MdReduce || e.type == EventType::BookReady) &&
                !(e.flags & kMoreInBatch))
                px.on_book(0, engine->book(0), e.ts, sink);
        }
    };
    BookSync sync(0);
    sync.start(0, sink);
    drain();
    CHECK(!engine->instrument_synced(0));
    std::mt19937_64 rng(5);
    Price mid = 50'000;
    std::uint64_t id = 10;
    std::map<Price, Qty> bids, asks;
    for (int k = 1; k <= 20; ++k) bids[mid - k] = asks[mid + k] = 20;
    for (int step = 0; step < 5000; ++step) {
        DepthUpdate u;
        u.first_id = id + 1;
        u.last_id = ++id;
        u.event_ns = static_cast<Nanos>(step + 1) * 1'000'000;
        mid += static_cast<Price>(rng() % 3) - 1;
        for (auto it = bids.lower_bound(mid); it != bids.end();) { u.bids.push_back({it->first, 0}); it = bids.erase(it); }
        for (auto it = asks.begin(); it != asks.end() && it->first <= mid;) { u.asks.push_back({it->first, 0}); it = asks.erase(it); }
        for (int k = 1; k <= 3; ++k) {
            const Qty q = static_cast<Qty>(rng() % 30) + 1;
            bids[mid - k] = q;
            asks[mid + k] = q;
            u.bids.push_back({mid - k, q});
            u.asks.push_back({mid + k, q});
        }
        sync.on_update(u, sink);
        if (sync.wants_snapshot()) {
            Snapshot s;
            s.last_update_id = id;
            for (auto& [p, q] : bids) s.bids.push_back({p, q});
            for (auto& [p, q] : asks) s.asks.push_back({p, q});
            sync.on_snapshot(s, sink);
        }
        drain();
        if (step % 7 == 0) {  // public trades on both sides
            px.on_trade(0, mid - 2, 5, Side::Sell, u.event_ns, sink);
            px.on_trade(0, mid + 2, 5, Side::Buy, u.event_ns, sink);
            drain();
        }
    }
    CHECK(engine->instrument_synced(0));
    CHECK(engine->stats().book_errors == 0);
    CHECK(engine->stats().new_orders > 0 && engine->stats().fills > 0);
    CHECK(mid_batch_orders == 0);
    CHECK(engine->oms().position(0) == px.position(0));
    CHECK(engine->instrument_pnl(0) % 7 == 0);
}

int main() {
    test_decimal();
    test_json();
    test_messages();
    test_book_sync();
    test_paper_exchange();
    test_engine_on_l2();
    std::printf(failures ? "%d check(s) failed\n" : "all binance tests passed\n", failures);
    return failures != 0;
}
