#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <thread>
#include <vector>
#include "cpeed/session.hpp"

using namespace cpeed;

static int failures = 0;
#define CHECK(c) \
    do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static InputEvent ev(EventType t, OrderId id, Qty qty = 0, Qty leaves = 0, Price price = 0,
                     Side side = Side::Buy) {
    InputEvent e{};
    e.type = t; e.id = id; e.qty = qty; e.leaves = leaves; e.price = price; e.side = side;
    return e;
}

static void test_spsc() {
    auto q = std::make_unique<SpscQueue<int, 8>>();
    constexpr int n = 100000;
    std::thread producer([&] {
        for (int i = 0; i < n; ++i)
            while (!q->try_push(i)) std::this_thread::yield();
    });
    for (int i = 0, v = 0; i < n; ++i) {
        while (!q->try_pop(v)) std::this_thread::yield();
        if (v != i) { CHECK(v == i); break; }
    }
    producer.join();
}

// Randomised comparison against a simple std::map model.
static void test_book() {
    auto book = std::make_unique<OrderBook>();
    struct O { Side side; Price price; Qty qty; };
    std::map<OrderId, O> model;
    std::mt19937 rng(7);
    OrderId next = 0;
    for (int step = 0; step < 50000; ++step) {
        if (model.size() < 5 || rng() % 2) {
            const Side s = rng() % 2 ? Side::Buy : Side::Sell;
            const O o{s, static_cast<Price>(s == Side::Buy ? 9990 + rng() % 10 : 10001 + rng() % 10),
                      static_cast<Qty>(1 + rng() % 20)};
            CHECK(book->add(++next, o.side, o.price, o.qty));
            model[next] = o;
        } else {
            auto it = model.begin();
            std::advance(it, rng() % model.size());
            const Qty by = 1 + rng() % 20;
            CHECK(book->reduce(it->first, by));
            if (by >= it->second.qty) model.erase(it);
            else it->second.qty -= by;
        }
        if (step % 97) continue;
        Price bid = 0, ask = 1 << 30;
        for (const auto& [id, o] : model)
            if (o.side == Side::Buy) bid = std::max(bid, o.price);
            else ask = std::min(ask, o.price);
        Qty bq = 0;
        for (const auto& [id, o] : model)
            if (o.side == Side::Buy && o.price == bid) bq += o.qty;
        CHECK(book->order_count() == model.size());
        if (bid) CHECK(book->best_bid() == bid && book->bid_qty() == bq);
        if (ask != (1 << 30)) CHECK(book->best_ask() == ask);
    }
    CHECK(!book->reduce(999999999, 1));
    CHECK(!book->add(1u << 30, Side::Buy, 1, 1));  // outside the price window
}

static void test_feed() {
    auto feed = std::make_unique<FeedHandler>();
    std::vector<std::uint64_t> got;
    bool stale = false;
    auto sink = [&](const InputEvent& e) {
        if (e.type == EventType::FeedStale) stale = true;
        else got.push_back(e.seq);
    };
    auto send = [&](std::uint64_t seq) {
        InputEvent e{};
        e.seq = seq;
        feed->on_packet(e, sink);
    };
    send(1); send(1); send(3); send(3); send(2);
    CHECK((got == std::vector<std::uint64_t>{1, 2, 3}));
    CHECK(feed->stats().duplicates == 2);
    for (std::uint64_t s = 5; s <= 20; ++s) send(s);  // 4 never arrives
    CHECK(stale && feed->stale());
    feed->recovered(20);
    send(21);
    CHECK(!feed->stale() && got.back() == 21);
}

static void test_oms() {
    OrderManager oms;
    const OrderId id = oms.open(2, Side::Sell, 100, 10);
    CHECK(oms.apply(ev(EventType::Ack, id)));
    oms.cancel_sent(2, Side::Sell);
    CHECK(oms.apply(ev(EventType::Fill, id, 4, 6, 100)));  // fills while cancel is in flight
    CHECK(oms.position(2) == -4 && oms.cash(2) == 400);
    CHECK(oms.order(2, Side::Sell).state == OrderState::PendingCancel);
    CHECK(oms.apply(ev(EventType::Cancelled, id)));
    CHECK(oms.order(2, Side::Sell).state == OrderState::Idle);
    CHECK(!oms.apply(ev(EventType::CancelRejected, id)));
}

static void test_risk() {
    RiskLimits l;
    l.max_orders_per_window = 2;
    PreTradeRisk risk(l);
    RiskContext c{10000, 0, 0, false, 0, 0};
    CHECK(risk.check(Side::Buy, 10000, 101, c) == RiskResult::OrderQty);
    CHECK(risk.check(Side::Buy, 10100, 10, c) == RiskResult::PriceCollar);
    c.position = 495;
    CHECK(risk.check(Side::Buy, 10000, 10, c) == RiskResult::Position);
    CHECK(risk.check(Side::Sell, 10000, 10, c) == RiskResult::Ok);
    c.has_own_opposite = true;
    c.own_opposite_price = 10001;
    c.position = 0;
    CHECK(risk.check(Side::Buy, 10001, 10, c) == RiskResult::SelfCross);
    c.has_own_opposite = false;
    CHECK(risk.check(Side::Buy, 10000, 10, c) == RiskResult::Ok);
    CHECK(risk.check(Side::Buy, 10000, 10, c) == RiskResult::Rate);
    risk.kill();
    CHECK(risk.check(Side::Buy, 10000, 10, c) == RiskResult::Killed);
}

static void test_kill_and_stale() {
    auto engine = std::make_unique<Engine>(EngineConfig{});
    std::vector<OrderRequest> sent;
    auto send = [&](const OrderRequest& r) { sent.push_back(r); };
    engine->on_event(ev(EventType::MdAdd, 1, 10, 0, 9998, Side::Buy), send);
    engine->on_event(ev(EventType::MdAdd, 2, 10, 0, 10002, Side::Sell), send);
    CHECK(sent.size() == 2);
    const auto first = sent;
    engine->on_event(ev(EventType::Ack, first[0].cl_id), send);
    engine->on_event(ev(EventType::FeedStale, 0), send);  // pull quotes on stale data
    CHECK(sent.size() == 3 && sent.back().type == RequestType::Cancel);
    engine->on_event(ev(EventType::Kill, 0), send);
    engine->on_event(ev(EventType::SnapshotEnd, 0), send);
    engine->on_event(ev(EventType::Ack, first[1].cl_id), send);  // late ack after kill
    CHECK(sent.size() == 4 && sent.back().type == RequestType::Cancel);
}

static void test_protocol() {
    InputEvent md{123, 77, 9001, 10005, 42, 0, EventType::MdReduce, Side::Sell, 3, 0};
    const auto mb = wire::encode_md(md);
    InputEvent got;
    CHECK(wire::decode_md(mb.data(), mb.size(), got));
    CHECK(got.ts == 123 && got.seq == 77 && got.id == 9001 && got.price == 10005 && got.qty == 42 &&
          got.type == EventType::MdReduce && got.side == Side::Sell && got.instrument == 3);
    CHECK(!wire::decode_md(mb.data(), mb.size() - 1, got));  // truncated
    auto bad = mb;
    bad[0] = std::byte{'Z'};
    CHECK(!wire::decode_md(bad.data(), bad.size(), got));

    const OrderRequest o{555, 9999, 7, 12, 2, Side::Buy, RequestType::Cancel};
    OrderRequest o2;
    const auto ob = wire::encode_order(o);
    CHECK(wire::decode_order(ob.data(), ob.size(), o2));
    CHECK(o2.cl_id == 555 && o2.price == 9999 && o2.qty == 7 && o2.session_seq == 12 &&
          o2.instrument == 2 && o2.side == Side::Buy && o2.type == RequestType::Cancel);

    // Exchange order id survives the ack round trip; sequence gaps are detected.
    OrderGateway gw;
    ExchangeSession ex;
    InputEvent ack{5, 31337, 555, 9999, 7, 7, EventType::Ack, Side::Buy, 2, 0};
    CHECK(gw.decode(ex.encode(ack), got));
    CHECK(got.type == EventType::Ack && got.seq == 31337 && got.id == 555 && got.leaves == 7);
    ex.encode(ack);  // lost in transit
    CHECK(gw.decode(ex.encode(ack), got));
    CHECK(gw.stats().report_gaps == 1);
    OrderRequest r;
    CHECK(ex.decode(wire::encode_order({1, 1, 1, 1, 0, Side::Buy, RequestType::New}), r));
    CHECK(ex.decode(wire::encode_order({2, 1, 1, 3, 0, Side::Buy, RequestType::New}), r));
    CHECK(ex.stats().out_of_sequence == 1);
}

static void test_end_to_end() {
    for (const bool threaded : {false, true}) {
        SessionOptions opt;
        opt.steps = 50000;
        opt.loss = 0.02;
        opt.threaded = threaded;
        const auto r = run_session(opt);
        CHECK(r.reconciled);
        CHECK(r.engine.fills > 0);
        CHECK(r.feed.gaps > 0);
        CHECK(r.engine.book_errors == 0);
        CHECK(r.engine.unknown_reports <= r.engine.cancels);  // cancel raced a fill
        CHECK(r.engine.risk[static_cast<std::size_t>(RiskResult::Rate)] == 0);  // no order churn
        CHECK(r.feed.malformed == 0 && r.gateway.malformed == 0 && r.gateway.report_gaps == 0);
        CHECK(r.exchange_session.out_of_sequence == 0 && r.exchange_session.malformed == 0);
        CHECK(r.gateway.sent == r.engine.new_orders + r.engine.cancels);
    }
}

static void test_loss_limit() {
    SessionOptions opt;
    opt.steps = 50000;
    opt.engine.risk.max_loss = 100;  // tiny: any adverse move trips it
    const auto r = run_session(opt);
    CHECK(r.killed);
    CHECK(r.engine.risk[static_cast<std::size_t>(RiskResult::Killed)] > 0 || r.engine.new_orders > 0);
    CHECK(r.reconciled);
}

static void test_replay() {
    const auto path = (std::filesystem::temp_directory_path() / "cpeed_test.journal").string();
    SessionOptions opt;
    opt.steps = 30000;
    opt.loss = 0.02;
    opt.threaded = true;
    opt.kill_at = 25000;
    SessionResult live;
    {
        JournalWriter journal(path);
        opt.journal = &journal;
        live = run_session(opt);
        CHECK(journal.close());
    }
    auto engine = std::make_unique<Engine>(opt.engine);
    OrderHash hash;
    const auto n = replay_journal(path, [&](const InputEvent& e) {
        engine->on_event(e, [&](const OrderRequest& r) { hash.add(r); });
    });
    CHECK(n == live.engine.events);
    CHECK(hash.value == live.order_hash);
    CHECK(engine->pnl() == live.pnl);
    CHECK(live.killed);
    std::filesystem::remove(path);
}

int main() {
    test_spsc();
    test_book();
    test_feed();
    test_oms();
    test_risk();
    test_kill_and_stale();
    test_protocol();
    test_end_to_end();
    test_loss_limit();
    test_replay();
    std::printf(failures ? "%d check(s) failed\n" : "all tests passed\n", failures);
    return failures != 0;
}
