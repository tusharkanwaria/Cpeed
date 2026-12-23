// Tests for the backtest stack: fees, strategies, trading windows, analytics,
// recordings (live vs backtest equivalence) and historical trade files.
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>
#include "cpeed/backtest/trades.hpp"
#include "cpeed/binance/driver.hpp"
#include "cpeed/engine.hpp"

using namespace cpeed;
namespace bn = cpeed::binance;

static int failures = 0;
#define CHECK(c) \
    do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static InputEvent md(EventType t, OrderId id, Side s, Price p, Qty q, Nanos ts, std::uint32_t flags = 0) {
    return InputEvent{ts, 0, id, p, q, 0, t, s, 0, flags};
}

static void test_fees() {
    EngineConfig cfg;
    cfg.instruments = 1;
    cfg.per_instrument[0].unit_value = 100;
    cfg.per_instrument[0].maker_fee_bps = 2;
    cfg.per_instrument[0].taker_fee_bps = 10;
    auto e = std::make_unique<Engine>(cfg);
    std::vector<OrderRequest> sent;
    auto send = [&](const OrderRequest& r) { sent.push_back(r); };
    e->on_event(md(EventType::MdAdd, 1, Side::Buy, 9990, 50, 1), send);
    e->on_event(md(EventType::MdAdd, 2, Side::Sell, 10010, 50, 2), send);
    CHECK(sent.size() == 2);
    const OrderId bid = sent[0].cl_id, ask = sent[1].cl_id;
    e->on_event(InputEvent{3, 77, bid, 0, 0, 0, EventType::Ack, Side::Buy, 0, 0}, send);
    e->on_event(InputEvent{3, 78, ask, 0, 0, 0, EventType::Ack, Side::Sell, 0, 0}, send);
    e->on_event(InputEvent{4, 1, bid, 10000, 10, 0, EventType::Fill, Side::Buy, 0, 0}, send);           // maker
    e->on_event(InputEvent{5, 2, ask, 10002, 10, 0, EventType::Fill, Side::Sell, 0, kTakerFill}, send);  // taker
    // notional * unit: 10000*10*100 = 1e7 and 10002*10*100 = 10'002'000
    CHECK(e->volume(0) == 10'000'000 + 10'002'000);
    CHECK(e->fees(0) == 2'000 + 10'002);                                     // 2 bps and 10 bps
    CHECK(e->gross_pnl(0) == 20 * 100 && e->instrument_pnl(0) == 2'000 - 12'002);
    CHECK(e->stats().maker_fills == 1 && e->stats().taker_fills == 1);
}

static void test_trading_window() {
    EngineConfig cfg;
    cfg.instruments = 1;
    cfg.trade_from = 100;
    cfg.trade_until = 200;
    auto e = std::make_unique<Engine>(cfg);
    std::vector<OrderRequest> sent;
    auto send = [&](const OrderRequest& r) { sent.push_back(r); };
    e->on_event(md(EventType::MdAdd, 1, Side::Buy, 9990, 50, 10), send);
    e->on_event(md(EventType::MdAdd, 2, Side::Sell, 10010, 50, 20), send);
    CHECK(sent.empty());
    e->on_event(md(EventType::MdAdd, 3, Side::Buy, 9989, 5, 150), send);
    CHECK(sent.size() == 2);
    e->on_event(InputEvent{151, 77, sent[0].cl_id, 0, 0, 0, EventType::Ack, Side::Buy, 0, 0}, send);
    e->on_event(md(EventType::MdAdd, 4, Side::Buy, 9988, 5, 250), send);  // window closed: pull the quote
    CHECK(sent.size() == 3 && sent.back().type == RequestType::Cancel);
}

// A price path through a synthetic tape (one trade per second), returns final position.
template <class S>
static Qty run_tape(const std::vector<double>& prices, StrategyParams sp, Nanos step = 1'000'000'000) {
    bn::Symbol sym;
    sym.info = {"TESTUSDT", "TEST", "USDT", 1'000'000, 100'000'000};  // tick 0.01, step 1
    sym.scale = {sym.info.tick_e8, sym.info.step_e8};
    sym.ref_price_e8 = static_cast<std::int64_t>(prices[0] * 1e8);
    bn::Sizing z;
    z.quote_value = prices[0];  // one unit per order
    z.max_position_value = prices[0] * 100;
    z.max_loss = 1e9;
    z.maker_fee_bps = z.taker_fee_bps = 0;
    const EngineConfig cfg = bn::build_config({sym}, z, sp);
    auto engine = std::make_unique<BasicEngine<S>>(cfg);
    PaperConfig pc;
    pc.fill_on_cross = false;
    PaperExchange paper(pc);
    Pipeline<BasicEngine<S>> pipe(*engine, paper, {nullptr, nullptr, false});
    backtest::TradeTape<BasicEngine<S>> tape(sym, pipe);
    for (std::size_t k = 0; k < prices.size(); ++k) {
        const auto p = static_cast<std::int64_t>(std::llround(prices[k] * 100)) * 1'000'000;
        tape.on_trade({k + 1, p, 100'000'000, static_cast<Nanos>(k + 1) * step, k % 2 == 0});
    }
    CHECK(engine->stats().book_errors == 0);
    CHECK(engine->oms().position(0) == paper.position(0));
    return engine->oms().position(0);
}

static void test_strategies() {
    StrategyKind k;
    CHECK(parse_strategy("trend", k) && k == StrategyKind::Trend);
    CHECK(!parse_strategy("nope", k));
    StrategyParams sp;
    sp.kind = StrategyKind::Trend;
    CHECK(set_param(sp, "fast_s", 30) && sp.extra[0] == 30);
    CHECK(!set_param(sp, "entry_z", 1));  // a mean-reversion parameter

    // Trend: a steady climb ends long, a steady fall ends short.
    std::vector<double> up, down;
    for (int s = 0; s < 3000; ++s) {
        up.push_back(100 + 0.01 * s);
        down.push_back(130 - 0.01 * s);
    }
    StrategyParams trend;
    trend.kind = StrategyKind::Trend;
    set_param(trend, "fast_s", 30);
    set_param(trend, "slow_s", 300);
    // units = 5 orders of value, sized at the current price (5 lots at the start price)
    const Qty long_pos = run_tape<TrendFollower>(up, trend), short_pos = run_tape<TrendFollower>(down, trend);
    CHECK(long_pos >= 3 && long_pos <= 5);
    CHECK(short_pos <= -5 && short_pos >= -7);
    StrategyParams long_only = trend;
    set_param(long_only, "long_only", 1);
    CHECK(run_tape<TrendFollower>(down, long_only) == 0);  // never short
    CHECK(run_tape<TrendFollower>(up, long_only) > 0);

    // Volatility targeting: hourly prices, uptrend with 0.5% hourly noise (~47% a year).
    // Sized for 23.5% volatility the position is about half the fixed size; a target far
    // above the realised volatility is capped at the fixed size (vol_cap 1).
    {
        std::mt19937 vrng(11);
        std::normal_distribution<double> hourly(0.0005, 0.005);
        std::vector<double> path{100};
        for (int h = 0; h < 3000; ++h) path.push_back(path.back() * std::exp(hourly(vrng)));
        StrategyParams v;
        v.kind = StrategyKind::Trend;
        set_param(v, "fast_s", 86400);
        set_param(v, "slow_s", 864000);
        set_param(v, "units", 80);
        set_param(v, "long_only", 1);
        const Nanos hour = 3'600'000'000'000;
        const Qty fixed = run_tape<TrendFollower>(path, v, hour);
        set_param(v, "vol_target", 0.235);
        const Qty half = run_tape<TrendFollower>(path, v, hour);
        set_param(v, "vol_target", 5.0);
        const Qty capped = run_tape<TrendFollower>(path, v, hour);
        std::printf("vol targeting: fixed %lld, vol 0.235 %lld, vol 5 %lld lots\n", (long long)fixed, (long long)half, (long long)capped);
        CHECK(fixed >= 10);
        CHECK(half * 10 >= fixed * 3 && half * 10 <= fixed * 7);
        CHECK(capped * 10 >= fixed * 9 && capped * 10 <= fixed * 11);
    }

    // Mean reversion: noise around 100, then a sharp jump up: it sells the stretch.
    std::mt19937 rng(3);
    std::normal_distribution<double> noise(0, 0.05);
    std::vector<double> path;
    for (int s = 0; s < 3000; ++s) path.push_back(100 + noise(rng));
    for (int s = 0; s < 20; ++s) path.push_back(101.5);
    StrategyParams mr;
    mr.kind = StrategyKind::MeanReversion;
    set_param(mr, "tau_s", 300);
    CHECK(run_tape<MeanReversion>(path, mr) == -5);
    // Breakout: a range, then a break above it goes long.
    std::vector<double> range;
    for (int s = 0; s < 4000; ++s) range.push_back(100 + 0.5 * std::sin(s / 50.0));
    for (int s = 0; s < 50; ++s) range.push_back(101 + 0.01 * s);
    StrategyParams bo;
    bo.kind = StrategyKind::Breakout;
    set_param(bo, "lookback_s", 2000);
    set_param(bo, "exit_s", 1000);
    CHECK(run_tape<Breakout>(range, bo) == 5);
}

static void test_imbalance() {
    EngineConfig cfg;
    cfg.instruments = 1;
    cfg.strategy.kind = StrategyKind::Imbalance;
    auto e = std::make_unique<BasicEngine<ImbalanceTrader>>(cfg);
    std::vector<OrderRequest> sent;
    auto send = [&](const OrderRequest& r) { sent.push_back(r); };
    e->on_event(md(EventType::MdAdd, 1, Side::Buy, 9999, 900, 1'000'000'000), send);
    e->on_event(md(EventType::MdAdd, 2, Side::Sell, 10001, 100, 2'000'000'000), send);  // imbalance +0.8
    CHECK(sent.size() == 1 && sent[0].side == Side::Buy && sent[0].price == 10001 + 2 && sent[0].qty == 20);
}

static void test_analytics() {
    PerformanceTracker t(1.0, 1'000'000'000);
    for (int s = 0; s <= 100; ++s) t.on_time(static_cast<Nanos>(s) * 1'000'000'000, s % 10 == 9 ? s - 5 : s);
    const auto sum = t.summary(100, 1, 10, 3, 2, 1);
    CHECK(sum.samples == 101);
    CHECK(sum.max_drawdown == 4);  // e.g. 8 -> 4 (the value at 9 is 9 - 5)
    CHECK(sum.sharpe > 0);
    PerformanceTracker m;
    m.on_fill(0, Side::Buy, 10000, 1, 0);
    m.on_fill(0, Side::Sell, 10000, 3, 0);
    m.on_mid(0, 10100, 1'000'000'000);  // +100 bps for the buy, -100 for the sell
    const auto ms = m.summary(0, 0, 0, 2, 0, 2);
    CHECK(ms.markout_n[0] == 2 && std::abs(ms.markout_bps[0] - (100 * 1 - 100 * 3) / 4.0) < 1e-9);
    CHECK(ms.markout_n[1] == 0);
}

// Synthetic Binance session: depth updates and trades as JSON, plus REST snapshots.
struct FakeBinance {
    std::mt19937_64 rng{9};
    std::map<Price, Qty> bids, asks;
    Price mid = 1'000'000;  // 10000.00 at tick 0.01
    std::uint64_t id = 100;
    Nanos t = 1'700'000'000'000'000'000ull;

    static std::string px(Price p) { return "\"" + format_e8(p * 1'000'000) + "\""; }
    static std::string qt(Qty q) { return "\"" + format_e8(q * 1000) + "\""; }

    FakeBinance() {
        for (int k = 1; k <= 20; ++k) bids[mid - k] = asks[mid + k] = 1000;
    }
    std::string snapshot() const {
        std::string s = "{\"lastUpdateId\":" + std::to_string(id) + ",\"bids\":[";
        bool first = true;
        for (auto it = bids.rbegin(); it != bids.rend(); ++it, first = false)
            s += std::string(first ? "" : ",") + "[" + px(it->first) + "," + qt(it->second) + "]";
        s += "],\"asks\":[";
        first = true;
        for (auto& [p, q] : asks) s += std::string(first ? "" : ",") + "[" + px(p) + "," + qt(q) + "]", first = false;
        return s + "]}";
    }
    // Next message: a depth update, sometimes followed by a trade.
    std::vector<std::string> step() {
        t += 50'000'000;
        const long ms = static_cast<long>(t / 1'000'000);
        std::string b, a;
        auto set = [&](std::map<Price, Qty>& m, std::string& out, Price p, Qty q) {
            if (q) m[p] = q; else m.erase(p);
            out += std::string(out.empty() ? "" : ",") + "[" + px(p) + "," + qt(q) + "]";
        };
        mid += static_cast<Price>(rng() % 3) - 1;
        for (auto it = bids.lower_bound(mid); it != bids.end();) { const Price p = (it++)->first; set(bids, b, p, 0); }
        for (auto it = asks.begin(); it != asks.end() && it->first <= mid;) { const Price p = (it++)->first; set(asks, a, p, 0); }
        for (int k = 1; k <= 3; ++k) {
            set(bids, b, mid - k, static_cast<Qty>(rng() % 2000) + 1);
            set(asks, a, mid + k, static_cast<Qty>(rng() % 2000) + 1);
        }
        const std::uint64_t first = id + 1;
        id += 1 + rng() % 2;
        std::vector<std::string> out{"{\"stream\":\"testusdt@depth@100ms\",\"data\":{\"e\":\"depthUpdate\",\"E\":" +
                                     std::to_string(ms) + ",\"s\":\"TESTUSDT\",\"U\":" + std::to_string(first) +
                                     ",\"u\":" + std::to_string(id) + ",\"b\":[" + b + "],\"a\":[" + a + "]}}"};
        if (rng() % 2) {
            const bool sell = rng() % 2;
            const Price p = sell ? bids.rbegin()->first - static_cast<Price>(rng() % 2)
                                 : asks.begin()->first + static_cast<Price>(rng() % 2);
            out.push_back("{\"stream\":\"testusdt@trade\",\"data\":{\"e\":\"trade\",\"E\":" + std::to_string(ms) +
                          ",\"s\":\"TESTUSDT\",\"t\":" + std::to_string(id) + ",\"p\":" + px(p) + ",\"q\":" +
                          qt(static_cast<Qty>(rng() % 3000) + 1) + ",\"T\":" + std::to_string(ms) +
                          ",\"m\":" + (sell ? "true" : "false") + "}}");
        }
        return out;
    }
};

struct SessionOutcome {
    std::uint64_t hash;
    std::int64_t pnl;
    std::uint64_t fills, book_errors;
    bool reconciled;
};

template <class S>
static SessionOutcome run_session(const std::vector<bn::Symbol>& syms, const EngineConfig& cfg,
                                  const bn::Recording* replay, const std::string& record_to) {
    auto engine = std::make_unique<BasicEngine<S>>(cfg);
    PaperExchange paper(PaperConfig{80'000'000, true});
    PerformanceTracker perf(bn::kPnlUnit);
    Pipeline<BasicEngine<S>> pipe(*engine, paper, {nullptr, &perf, false});
    std::unique_ptr<bn::RecordingWriter> w;
    if (!record_to.empty()) {
        w = std::make_unique<bn::RecordingWriter>(record_to);
        w->write(bn::RecordKind::Meta, 0, 0, bn::encode_meta(syms));
    }
    bn::Driver<BasicEngine<S>> d(syms, pipe, w.get());
    if (replay) {
        d.replay(*replay);
    } else {  // "live": messages arrive, snapshots are fetched when the adapter asks
        FakeBinance fb;
        Nanos recv = 1;
        d.connected(recv);
        for (int k = 0; k < 4000; ++k) {
            for (const auto& m : fb.step()) d.message(m, ++recv);
            if (d.wants_snapshot(0) && k % 5 == 4) d.snapshot(0, fb.snapshot(), ++recv);
            if (k == 2000) d.connected(++recv);  // a reconnect mid-session
        }
    }
    pipe.finish();
    if (w) CHECK(w->close());
    return {pipe.hash().value, engine->pnl(), engine->stats().fills, engine->stats().book_errors,
            engine->oms().position(0) == paper.position(0)};
}

static void test_recording_equivalence() {
    bn::Symbol s;
    s.info = {"TESTUSDT", "TEST", "USDT", 1'000'000, 1000};
    s.scale = {s.info.tick_e8, s.info.step_e8};
    s.lower = "testusdt";
    s.ref_price_e8 = 1'000'000'000'000;
    const std::vector<bn::Symbol> syms{s};
    bn::Sizing z;
    z.max_loss = 1e6;
    StrategyParams sp;
    sp.half_spread = 1;
    const EngineConfig cfg = bn::build_config(syms, z, sp);
    const auto path = (std::filesystem::temp_directory_path() / "cpeed_test.rec").string();

    const auto live = run_session<MarketMaker>(syms, cfg, nullptr, path);
    CHECK(live.fills > 0 && live.book_errors == 0 && live.reconciled);
    bn::Recording rec(path);
    CHECK(bn::decode_meta(rec.meta()).at(0).info.symbol == "TESTUSDT");
    const auto again = run_session<MarketMaker>(syms, cfg, &rec, "");
    CHECK(again.hash == live.hash && again.pnl == live.pnl && again.fills == live.fills);
    Nanos t0, t1;
    CHECK(bn::recording_time_range(rec, t0, t1) && t1 > t0 && (t1 - t0) / 1'000'000'000 > 150);
    std::filesystem::remove(path);
    std::printf("recording: live and replayed sessions identical (%llu fills, pnl %lld)\n",
                (unsigned long long)live.fills, (long long)live.pnl);
}

static void test_klines_csv() {
    const auto path = (std::filesystem::temp_directory_path() / "cpeed_klines.csv").string();
    {
        std::FILE* f = std::fopen(path.c_str(), "w");
        // an up bar (ms timestamps) and a down bar (us timestamps, as Binance uses from 2025)
        std::fputs("1735689600000,100.00,105.00,99.00,104.00,8.0,1735689659999,0,0,0,0,0\n", f);
        std::fputs("1735689660000000,104.00,104.50,101.00,102.00,4.0,1735689719999999,0,0,0,0,0\n", f);
        std::fclose(f);
    }
    const auto oc = backtest::load_klines_csv(path);
    CHECK(oc.size() == 4);
    CHECK(oc[0].price_e8 == 10000000000 && oc[0].t == 1735689600000ull * 1'000'000);
    CHECK(oc[1].price_e8 == 10400000000 && oc[1].t == 1735689660000ull * 1'000'000 - 1 && !oc[1].buyer_is_maker);
    CHECK(oc[3].price_e8 == 10200000000 && oc[3].buyer_is_maker && oc[3].qty_e8 == 200000000);
    const auto ohlc = backtest::load_klines_csv(path, backtest::KlinePath::Ohlc);
    CHECK(ohlc.size() == 8);
    CHECK(ohlc[1].price_e8 == 9900000000 && ohlc[2].price_e8 == 10500000000);  // up bar: low before high
    CHECK(ohlc[5].price_e8 == 10450000000 && ohlc[6].price_e8 == 10100000000);  // down bar: high before low
    for (std::size_t k = 1; k < ohlc.size(); ++k) CHECK(ohlc[k].t > ohlc[k - 1].t);
    std::filesystem::remove(path);
}

static void test_trades_csv() {
    const auto dir = std::filesystem::temp_directory_path();
    const auto a = (dir / "cpeed_trades.csv").string(), b = (dir / "cpeed_agg.csv").string();
    {
        std::FILE* f = std::fopen(a.c_str(), "w");
        std::fputs("id,price,qty,quote_qty,time,is_buyer_maker,is_best_match\n", f);
        std::fputs("1,97000.01000000,0.00100000,97.00001,1735689600000,true,true\n", f);
        std::fputs("2,97000.02,0.002,194.00004,1735689600500000,false,true\n", f);  // microseconds
        std::fclose(f);
        f = std::fopen(b.c_str(), "w");
        std::fputs("7,97000.03,0.003,10,12,1735689601000,True,True\n", f);
        std::fclose(f);
    }
    const auto r = backtest::load_trades_csv(a);
    CHECK(r.size() == 2 && r[0].id == 1 && r[0].price_e8 == 9700001000000 && r[0].qty_e8 == 100000 &&
          r[0].buyer_is_maker && r[0].t == 1735689600000ull * 1'000'000);
    CHECK(r[1].t == 1735689600500000ull * 1000 && !r[1].buyer_is_maker);
    const auto g = backtest::load_trades_csv(b);
    CHECK(g.size() == 1 && g[0].id == 7 && g[0].t == 1735689601000ull * 1'000'000 && g[0].buyer_is_maker);
    std::filesystem::remove(a);
    std::filesystem::remove(b);
}

int main() {
    test_fees();
    test_trading_window();
    test_strategies();
    test_imbalance();
    test_analytics();
    test_recording_equivalence();
    test_trades_csv();
    test_klines_csv();
    std::printf(failures ? "%d check(s) failed\n" : "all backtest tests passed\n", failures);
    return failures != 0;
}
