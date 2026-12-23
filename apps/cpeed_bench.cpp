// cpeed_bench: microbenchmarks of the latency-critical pieces.
// Prints a Markdown table (paste into docs/BENCHMARKS.md). Numbers depend heavily on
// the machine: pin to an isolated core and disable frequency scaling for stable results.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "cpeed/binance/driver.hpp"
#include "cpeed/engine.hpp"
#include "cpeed/session.hpp"

using namespace cpeed;
namespace bn = cpeed::binance;

namespace {

volatile std::uint64_t g_sink;  // defeats dead-code elimination

struct Row {
    std::string name, result, note;
};
std::vector<Row> g_rows;

void add(const std::string& name, const std::string& result, const std::string& note) {
    g_rows.push_back({name, result, note});
    std::fprintf(stderr, "  %-44s %s\n", name.c_str(), result.c_str());
}

std::string fmt(const char* f, double a, double b = 0, double c = 0) {
    char buf[128];
    std::snprintf(buf, sizeof buf, f, a, b, c);
    return buf;
}

// Mean cost per operation over many runs, best of 5 (filters scheduler noise).
template <class F>
double best_mean_ns(std::size_t ops, F&& f) {
    double best = 1e300;
    for (int rep = 0; rep < 5; ++rep) {
        const Nanos t0 = now_ns();
        f();
        best = std::min(best, static_cast<double>(now_ns() - t0) / static_cast<double>(ops));
    }
    return best;
}

void bench_order_book() {
    constexpr std::size_t kOps = 1'000'000;
    std::mt19937_64 rng(1);
    struct Op {
        bool add;
        OrderId id;
        Side side;
        Price price;
        Qty qty;
    };
    // A realistic mix around the touch: adds and cancels, keeping ~2,000 live orders.
    std::vector<Op> ops;
    std::vector<OrderId> live;
    OrderId next = 0;
    for (std::size_t k = 0; k < kOps; ++k) {
        if (live.size() < 2000 || rng() % 2) {
            const Side s = rng() % 2 ? Side::Buy : Side::Sell;
            const Price p = s == Side::Buy ? 9990 + static_cast<Price>(rng() % 10) : 10001 + static_cast<Price>(rng() % 10);
            ops.push_back({true, ++next, s, p, static_cast<Qty>(1 + rng() % 50)});
            live.push_back(next);
        } else {
            const std::size_t j = rng() % live.size();
            ops.push_back({false, live[j], Side::Buy, 0, 1000});
            live[j] = live.back();
            live.pop_back();
        }
    }
    auto book = std::make_unique<OrderBook>();
    const double ns = best_mean_ns(kOps, [&] {
        book->clear();
        for (const Op& o : ops) {
            if (o.add) book->add(o.id, o.side, o.price, o.qty);
            else book->reduce(o.id, o.qty);
        }
        g_sink = static_cast<std::uint64_t>(book->best_bid());
    });
    add("Order book add/cancel (L3, ~2k live orders)", fmt("%.1f ns/op", ns), "hash table + flat price ladder, no allocation");
}

void bench_spsc() {
    constexpr std::uint64_t kMsgs = 10'000'000;
    auto q = std::make_unique<SpscQueue<std::uint64_t, 4096>>();
    const Nanos t0 = now_ns();
    std::thread producer([&] {
        for (std::uint64_t k = 0; k < kMsgs; ++k)
            while (!q->try_push(k)) {
            }
    });
    std::uint64_t v = 0, sum = 0;
    for (std::uint64_t k = 0; k < kMsgs; ++k) {
        while (!q->try_pop(v)) {
        }
        sum += v;
    }
    producer.join();
    g_sink = sum;
    const double secs = static_cast<double>(now_ns() - t0) / 1e9;
    add("SPSC queue throughput (2 threads)", fmt("%.0f M msgs/s", kMsgs / secs / 1e6), "cached head/tail, 64-byte separated");

    // Round trip: ping thread A -> B -> A through two queues, busy-polling.
    auto a2b = std::make_unique<SpscQueue<std::uint64_t, 64>>();
    auto b2a = std::make_unique<SpscQueue<std::uint64_t, 64>>();
    constexpr int kRounds = 200'000;
    std::thread echo([&] {
        std::uint64_t x;
        for (int k = 0; k < kRounds; ++k) {
            while (!a2b->try_pop(x)) {
            }
            while (!b2a->try_push(x)) {
            }
        }
    });
    LatencyHistogram rtt;
    for (int k = 0; k < kRounds; ++k) {
        const Nanos s = now_ns();
        a2b->try_push(static_cast<std::uint64_t>(k));
        std::uint64_t x;
        while (!b2a->try_pop(x)) {
        }
        rtt.record(now_ns() - s);
    }
    echo.join();
    add("SPSC round trip between threads", fmt("p50 %.0f ns, p99 %.0f ns", static_cast<double>(rtt.percentile(50)),
                                                static_cast<double>(rtt.percentile(99))),
        "two cache-line transfers; includes timer cost");
}

void bench_engine() {
    // Market-data events from the simulator, replayed into a fresh engine.
    std::vector<InputEvent> events;
    {
        EngineConfig cfg;
        auto e = std::make_unique<Engine>(cfg);
        std::deque<InputEvent> in;
        auto md = [&](const InputEvent& m) { in.push_back(m); };
        auto rep = [&](const InputEvent&) {};
        SimExchange ex(cfg.instruments, 7, md, rep);
        for (int s = 0; s < 300'000; ++s) ex.step();
        events.assign(in.begin(), in.end());
    }
    EngineConfig cfg;
    std::uint64_t orders = 0;
    const double ns = best_mean_ns(events.size(), [&] {
        auto e = std::make_unique<Engine>(cfg);
        for (const auto& ev : events) e->on_event(ev, [&](const OrderRequest&) { ++orders; });
    });
    g_sink = orders;
    add("Engine: market data event -> decision", fmt("%.0f ns/event", ns),
        "book update + strategy + risk + OMS (market maker)");
    // Distribution, per call (includes ~20 ns of timer overhead).
    auto e = std::make_unique<Engine>(cfg);
    LatencyHistogram h;
    for (const auto& ev : events) {
        const Nanos t0 = now_ns();
        e->on_event(ev, [&](const OrderRequest&) { ++orders; });
        h.record(now_ns() - t0);
    }
    add("Engine per event, distribution", fmt("p50 %.0f ns, p99 %.0f ns, p99.9 %.0f ns",
                                              static_cast<double>(h.percentile(50)), static_cast<double>(h.percentile(99)),
                                              static_cast<double>(h.percentile(99.9))),
        "per-call timing");
}

std::string level(Price p, Qty q) {
    return "[\"" + format_e8(p * 1'000'000) + "\",\"" + format_e8(q * 1000) + "\"]";
}

void bench_binance() {
    // A typical diff-depth message: 10 changed levels per side.
    std::string b, a;
    for (int k = 0; k < 10; ++k) {
        b += (k ? "," : "") + level(9'700'000 - k, 1000 + k);
        a += (k ? "," : "") + level(9'700'001 + k, 2000 + k);
    }
    const std::string depth = R"({"e":"depthUpdate","E":1700000000000,"s":"BTCUSDT","U":1001,"u":1002,"b":[)" + b +
                              "],\"a\":[" + a + "]}";
    const bn::Scale sc{1'000'000, 1000};
    bn::DepthUpdate u;
    constexpr std::size_t kN = 200'000;
    const double parse = best_mean_ns(kN, [&] {
        for (std::size_t k = 0; k < kN; ++k) bn::parse_depth_update(depth, sc, u);
        g_sink = u.bids.size();
    });
    add("Binance depth JSON parse (20 levels)", fmt("%.0f ns/msg", parse), "allocation-free pull parser, exact decimals");
    std::int64_t v = 0;
    const double dec = best_mean_ns(kN, [&] {
        for (std::size_t k = 0; k < kN; ++k) parse_e8("97123.45000000", v);
        g_sink = static_cast<std::uint64_t>(v);
    });
    add("Decimal string -> integer ticks", fmt("%.1f ns", dec), "no floating point");

    // Whole adapter path over a synthetic session: envelope + parse + book sync +
    // engine + paper exchange, i.e. what a backtest does per message.
    std::vector<std::string> msgs;
    std::mt19937_64 rng(3);
    Price mid = 9'700'000;
    std::uint64_t id = 1000;
    std::map<Price, Qty> bids, asks;
    for (int k = 1; k <= 50; ++k) bids[mid - k] = asks[mid + k] = 1000;
    std::string snap = "{\"lastUpdateId\":1000,\"bids\":[";
    for (auto it = bids.rbegin(); it != bids.rend(); ++it) snap += (it == bids.rbegin() ? "" : ",") + level(it->first, it->second);
    snap += "],\"asks\":[";
    for (auto it = asks.begin(); it != asks.end(); ++it) snap += (it == asks.begin() ? "" : ",") + level(it->first, it->second);
    snap += "]}";
    for (int k = 0; k < 100'000; ++k) {
        mid += static_cast<Price>(rng() % 3) - 1;
        std::string bb, aa;
        for (int j = 1; j <= 3; ++j) {
            bb += (j > 1 ? "," : "") + level(mid - j, static_cast<Qty>(rng() % 3000) + 1);
            aa += (j > 1 ? "," : "") + level(mid + j, static_cast<Qty>(rng() % 3000) + 1);
        }
        msgs.push_back(R"({"stream":"btcusdt@depth@100ms","data":{"e":"depthUpdate","E":)" +
                       std::to_string(1'700'000'000'000ll + k * 10) + ",\"U\":" + std::to_string(id + 1) + ",\"u\":" +
                       std::to_string(id + 1) + ",\"b\":[" + bb + "],\"a\":[" + aa + "]}}");
        ++id;
    }
    bn::Symbol s;
    s.info = {"BTCUSDT", "BTC", "USDT", 1'000'000, 1000};
    s.scale = {s.info.tick_e8, s.info.step_e8};
    s.lower = "btcusdt";
    s.ref_price_e8 = 9'700'000'000'000;
    const EngineConfig cfg = bn::build_config({s}, {}, StrategyParams{});
    double per_msg = 1e300;
    for (int rep = 0; rep < 3; ++rep) {
        auto engine = std::make_unique<Engine>(cfg);
        PaperExchange paper(PaperConfig{5'000'000, true});
        Pipeline<Engine> pipe(*engine, paper, {nullptr, nullptr, false});
        bn::Driver<Engine> d({s}, pipe);
        d.connected(0);
        d.message(msgs[0], 0);
        d.snapshot(0, snap, 0);
        const Nanos t0 = now_ns();
        for (std::size_t k = 1; k < msgs.size(); ++k) d.message(msgs[k], 0);
        per_msg = std::min(per_msg, static_cast<double>(now_ns() - t0) / static_cast<double>(msgs.size() - 1));
        g_sink = engine->stats().new_orders;
    }
    add("Binance message -> engine -> paper fill", fmt("%.2f us/msg", per_msg / 1000),
        fmt("%.0f k msgs/s per core: backtest speed", 1e6 / per_msg));
}

}  // namespace

int main() {
    std::fprintf(stderr, "running benchmarks (single run, %u hardware threads)...\n", std::thread::hardware_concurrency());
    bench_order_book();
    bench_engine();
    bench_binance();
    bench_spsc();
    std::printf("| Benchmark | Result | Notes |\n|---|---|---|\n");
    for (const auto& r : g_rows) std::printf("| %s | %s | %s |\n", r.name.c_str(), r.result.c_str(), r.note.c_str());
    return 0;
}
