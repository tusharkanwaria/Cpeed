// cpeed_live: the trading engine on live Binance Spot market data, with paper fills.
// Nothing is ever sent to Binance except public market data requests.
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "app_common.hpp"
#include "cpeed/binance/driver.hpp"
#include "cpeed/engine.hpp"
#include "cpeed/journal.hpp"
#include "cpeed/net/websocket.hpp"

using namespace cpeed;
namespace bn = cpeed::binance;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

struct Options {
    app::CommonOptions common;
    std::vector<std::string> symbols{"btcusdt"};
    std::string rest = "https://data-api.binance.vision";
    std::string ws = "wss://data-stream.binance.vision";
    std::string depth_speed = "100ms";
    double duration_s = 0;  // 0 = until Ctrl-C
    int snapshot_limit = 5000;
    double status_s = 5;
    std::string journal, replay, record;
};

Nanos wall_ns() {
    return static_cast<Nanos>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count());
}

void usage() {
    std::printf(
        "usage: cpeed_live [options]\n"
        "  --symbols LIST        comma-separated Binance spot symbols (default btcusdt)\n"
        "  --duration SEC        stop after SEC seconds (default: run until Ctrl-C)\n"
        "  --record FILE         save the raw session for cpeed_backtest\n"
        "  --journal FILE        record every engine input (writes FILE and FILE.cfg)\n"
        "  --replay FILE         re-run a journal offline and print its order hash\n"
        "  --depth-speed S       100ms or 1000ms (default 100ms)\n"
        "  --snapshot-limit N    REST snapshot depth (default 5000)\n"
        "  --status SEC          status line interval (default 5)\n"
        "  --rest-url URL        default https://data-api.binance.vision\n"
        "  --ws-url URL          default wss://data-stream.binance.vision\n"
        "%s\n",
        app::kCommonHelp);
    app::print_strategies();
}

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

constexpr char kCfgMagic[8] = {'C', 'P', 'D', 'C', 'F', 'G', '0', '2'};
static_assert(std::is_trivially_copyable_v<EngineConfig>);

void save_config(const std::string& path, const EngineConfig& cfg) {
    std::ofstream f(path, std::ios::binary);
    const std::uint64_t n = sizeof cfg;
    f.write(kCfgMagic, sizeof kCfgMagic);
    f.write(reinterpret_cast<const char*>(&n), sizeof n);
    f.write(reinterpret_cast<const char*>(&cfg), sizeof cfg);
    if (!f) throw std::runtime_error("cannot write " + path);
}

EngineConfig load_config(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    char magic[8];
    std::uint64_t n = 0;
    EngineConfig cfg;
    f.read(magic, sizeof magic);
    f.read(reinterpret_cast<char*>(&n), sizeof n);
    if (!f || std::memcmp(magic, kCfgMagic, 8) != 0 || n != sizeof cfg)
        throw std::runtime_error("missing or incompatible " + path + " (replay needs the same build)");
    f.read(reinterpret_cast<char*>(&cfg), sizeof cfg);
    if (!f) throw std::runtime_error("truncated " + path);
    return cfg;
}

std::string fetch(const std::string& url) {
    const auto r = net::http_get(url);
    if (r.status == 451 || r.status == 403)
        throw std::runtime_error("Binance refused this location (HTTP " + std::to_string(r.status) +
                                 "). Binance does not serve some regions, including the US; "
                                 "run from an allowed region.");
    if (r.status != 200)
        throw std::runtime_error("HTTP " + std::to_string(r.status) + " from " + url + ": " + r.body.substr(0, 200));
    return r.body;
}

void print_hist(const char* name, const LatencyHistogram& h, double div, const char* unit) {
    if (h.count() == 0) {
        std::printf("  %-26s no samples\n", name);
        return;
    }
    std::printf("  %-26s n=%-8llu p50=%.3g %s  p99=%.3g %s  p99.9=%.3g %s  max=%.3g %s\n", name,
                (unsigned long long)h.count(), h.percentile(50) / div, unit, h.percentile(99) / div, unit,
                h.percentile(99.9) / div, unit, h.max() / div, unit);
}

int replay(const Options& opt) {
    const EngineConfig cfg = load_config(opt.replay + ".cfg");
    return with_strategy(cfg.strategy.kind, [&]<class S>() {
        auto engine = std::make_unique<BasicEngine<S>>(cfg);
        OrderHash hash;
        const auto n = replay_journal(opt.replay, [&](const InputEvent& e) {
            engine->on_event(e, [&](const OrderRequest& r) { hash.add(r); });
        });
        std::printf("replayed %zu events (strategy %s)\norders=%llu cancels=%llu fills=%llu\norder hash=%016llx\n", n,
                    std::string(S::kName).c_str(), (unsigned long long)engine->stats().new_orders,
                    (unsigned long long)engine->stats().cancels, (unsigned long long)engine->stats().fills,
                    (unsigned long long)hash.value);
        return 0;
    });
}

template <class S>
int run(const Options& opt, const std::vector<bn::Symbol>& syms, const EngineConfig& cfg) {
    const std::string ccy = syms[0].info.quote_asset;
    auto engine = std::make_unique<BasicEngine<S>>(cfg);
    PaperExchange paper(opt.common.paper);
    PerformanceTracker perf(bn::kPnlUnit);
    std::unique_ptr<JournalWriter> journal;
    if (!opt.journal.empty()) {
        journal = std::make_unique<JournalWriter>(opt.journal);
        save_config(opt.journal + ".cfg", cfg);
    }
    std::unique_ptr<bn::RecordingWriter> rec;
    if (!opt.record.empty()) {
        rec = std::make_unique<bn::RecordingWriter>(opt.record);
        rec->write(bn::RecordKind::Meta, 0, wall_ns(), bn::encode_meta(syms));
    }
    Pipeline<BasicEngine<S>> pipe(*engine, paper, {journal.get(), &perf, true});
    bn::Driver<BasicEngine<S>> driver(syms, pipe, rec.get());

    std::string stream_url = opt.ws + "/stream?streams=";
    for (std::size_t i = 0; i < syms.size(); ++i) {
        if (i) stream_url += "/";
        stream_url += syms[i].lower + (opt.depth_speed == "100ms" ? "@depth@100ms/" : "@depth/") + syms[i].lower + "@trade";
    }

    const auto started = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(); };
    auto time_up = [&] { return opt.duration_s > 0 && elapsed() >= opt.duration_s; };
    std::vector<std::chrono::steady_clock::time_point> next_snapshot(syms.size());
    auto next_status = std::chrono::steady_clock::now() + std::chrono::duration<double>(opt.status_s);
    std::uint64_t last_messages = 0, reconnects = 0;
    LatencyHistogram snapshot_ms;

    auto status = [&] {
        const auto& ds = driver.stats();
        std::printf("[%6.1fs] msgs %.0f/s  pnl %+.4f %s (fees %.4f)%s\n", elapsed(),
                    (ds.messages - last_messages) / opt.status_s, engine->pnl() * bn::kPnlUnit, ccy.c_str(),
                    engine->total_fees() * bn::kPnlUnit, engine->killed() ? "  KILLED" : "");
        last_messages = ds.messages;
        for (InstrumentId i = 0; i < cfg.instruments; ++i) {
            const OrderBook& b = engine->book(i);
            const bn::Symbol& s = syms[i];
            std::printf("          %-10s %s", s.info.symbol.c_str(), engine->instrument_synced(i) ? "" : "(syncing) ");
            if (b.has_bid() && b.has_ask())
                std::printf("%s / %s", format_e8(s.scale.price_e8(b.best_bid())).c_str(),
                            format_e8(s.scale.price_e8(b.best_ask())).c_str());
            const Order& ob = engine->oms().order(i, Side::Buy);
            const Order& os = engine->oms().order(i, Side::Sell);
            std::printf("  ours %s / %s  pos %s %s\n",
                        ob.state == OrderState::Idle ? "-" : format_e8(s.scale.price_e8(ob.price)).c_str(),
                        os.state == OrderState::Idle ? "-" : format_e8(s.scale.price_e8(os.price)).c_str(),
                        format_e8(s.scale.qty_e8(engine->oms().position(i))).c_str(), s.info.base_asset.c_str());
        }
        std::fflush(stdout);
    };

    net::WebSocket ws;
    std::string msg;
    int backoff_ms = 1000;
    while (!g_stop && !time_up() && !engine->killed()) {
        try {
            std::printf("connecting %s\n", stream_url.c_str());
            ws.connect(stream_url);
            backoff_ms = 1000;
            driver.connected(wall_ns());
            while (!g_stop && !time_up() && !engine->killed()) {
                for (std::size_t i = 0; i < syms.size(); ++i) {
                    if (!driver.wants_snapshot(i) || std::chrono::steady_clock::now() < next_snapshot[i]) continue;
                    const Nanos t0 = now_ns();
                    std::string body;
                    try {
                        body = fetch(opt.rest + "/api/v3/depth?symbol=" + syms[i].info.symbol +
                                     "&limit=" + std::to_string(opt.snapshot_limit));
                    } catch (const net::NetError& e) {
                        std::printf("snapshot %s failed: %s\n", syms[i].info.symbol.c_str(), e.what());
                        next_snapshot[i] = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                        continue;
                    }
                    snapshot_ms.record((now_ns() - t0) / 1'000'000);
                    const auto r = driver.snapshot(i, body, wall_ns());
                    if (r == bn::Driver<BasicEngine<S>>::SnapshotOutcome::Applied)
                        std::printf("%s in sync at update %llu (%zu levels)\n", syms[i].info.symbol.c_str(),
                                    (unsigned long long)driver.sync(i).local_update_id(), driver.sync(i).levels());
                    else
                        next_snapshot[i] = std::chrono::steady_clock::now() + std::chrono::milliseconds(
                            r == bn::Driver<BasicEngine<S>>::SnapshotOutcome::Malformed ? 5000 : 500);
                }
                if (ws.read_message(msg, 100)) driver.message(msg, wall_ns());
                if (std::chrono::steady_clock::now() >= next_status) {
                    status();
                    next_status += std::chrono::duration<double>(opt.status_s);
                }
            }
        } catch (const net::WebSocket::HandshakeError& e) {
            if (e.status == 451 || e.status == 403) {
                std::fprintf(stderr, "error: Binance refused this location (HTTP %d).\n", e.status);
                break;
            }
            std::printf("connection failed: %s\n", e.what());
        } catch (const net::NetError& e) {
            std::printf("connection lost: %s\n", e.what());
        }
        ws.close();
        if (g_stop || time_up() || engine->killed()) break;
        ++reconnects;
        std::printf("reconnecting in %d ms\n", backoff_ms);
        for (int waited = 0; waited < backoff_ms && !g_stop; waited += 100)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        backoff_ms = std::min(backoff_ms * 2, 30'000);
    }

    pipe.finish();  // kill switch: pull every quote, let in-flight requests land
    ws.close();
    if (journal && !journal->close()) std::fprintf(stderr, "error: journal write failed\n");
    if (rec && !rec->close()) std::fprintf(stderr, "error: recording write failed\n");

    const double secs = elapsed();
    const auto& ds = driver.stats();
    std::printf("\n=== summary: %s, %.1fs, %llu messages (%.0f/s), %llu reconnects ===\n",
                std::string(S::kName).c_str(), secs, (unsigned long long)ds.messages,
                ds.messages / std::max(secs, 1e-9), (unsigned long long)reconnects);
    bool reconciled = true;
    for (InstrumentId i = 0; i < cfg.instruments; ++i) {
        const bn::Symbol& s = syms[i];
        const auto& st = driver.sync(i).stats();
        const Qty pos = engine->oms().position(i), venue = paper.position(i);
        reconciled &= pos == venue;
        std::printf("%-10s depth updates %llu (applied %llu, ignored %llu)  snapshots %llu (too old %llu)  resyncs %llu  recentres %llu\n",
                    s.info.symbol.c_str(), (unsigned long long)st.updates, (unsigned long long)st.applied,
                    (unsigned long long)st.ignored, (unsigned long long)st.snapshots, (unsigned long long)st.too_old,
                    (unsigned long long)st.resyncs, (unsigned long long)st.recenters);
        std::printf("           position %s %s (paper venue %s)  pnl %+.4f %s  fees %.4f\n",
                    format_e8(s.scale.qty_e8(pos)).c_str(), s.info.base_asset.c_str(),
                    format_e8(s.scale.qty_e8(venue)).c_str(), engine->instrument_pnl(i) * bn::kPnlUnit, ccy.c_str(),
                    engine->fees(i) * bn::kPnlUnit);
    }
    const auto& es = engine->stats();
    std::printf("orders new=%llu cancels=%llu fills=%llu  book_errors=%llu  malformed=%llu  unknown_streams=%llu\n",
                (unsigned long long)es.new_orders, (unsigned long long)es.cancels, (unsigned long long)es.fills,
                (unsigned long long)es.book_errors, (unsigned long long)ds.malformed,
                (unsigned long long)ds.unknown_streams);
    const char* names[] = {"ok", "killed", "qty", "notional", "collar", "position", "self_cross", "rate"};
    std::printf("risk:");
    for (std::size_t k = 0; k < es.risk.size(); ++k) std::printf(" %s=%llu", names[k], (unsigned long long)es.risk[k]);
    std::printf("\n");
    app::print_perf(pipe.summary(bn::kPnlUnit), ccy);
    std::printf("network latency, exchange timestamp -> received here (includes clock offset%s):\n",
                ds.clock_skew ? ", some samples skipped: local clock behind exchange" : "");
    print_hist("depth update", ds.depth_us, 1000.0, "ms");
    print_hist("trade", ds.trade_us, 1000.0, "ms");
    print_hist("REST snapshot round trip", snapshot_ms, 1.0, "ms");
    std::printf("local processing:\n");
    print_hist("decode + book sync / msg", ds.decode_ns, 1000.0, "us");
    print_hist("engine per event", pipe.engine_ns(), 1.0, "ns");
    print_hist("event -> order", pipe.order_ns(), 1.0, "ns");
    std::printf("reconciliation=%s  kill_switch=%s\norder hash=%016llx\n", reconciled ? "OK" : "BREAK",
                engine->killed() ? "ON" : "off", (unsigned long long)pipe.hash().value);
    return reconciled ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) try {
    Options opt;
    for (int a = 1; a < argc; ++a) {
        const std::string arg = argv[a];
        auto value = [&]() -> std::string {
            if (a + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++a];
        };
        if (app::parse_common(arg, value, opt.common)) continue;
        if (arg == "--symbols") {
            opt.symbols.clear();
            std::string list = value();
            for (std::size_t s = 0; s <= list.size();) {
                auto e = list.find(',', s);
                if (e == std::string::npos) e = list.size();
                if (e > s) opt.symbols.push_back(lower(list.substr(s, e - s)));
                s = e + 1;
            }
        } else if (arg == "--duration") opt.duration_s = std::stod(value());
        else if (arg == "--depth-speed") opt.depth_speed = value();
        else if (arg == "--snapshot-limit") opt.snapshot_limit = std::stoi(value());
        else if (arg == "--status") opt.status_s = std::stod(value());
        else if (arg == "--rest-url") opt.rest = value();
        else if (arg == "--ws-url") opt.ws = value();
        else if (arg == "--journal") opt.journal = value();
        else if (arg == "--replay") opt.replay = value();
        else if (arg == "--record") opt.record = value();
        else {
            usage();
            return arg == "--help" ? 0 : 2;
        }
    }
    if (!opt.replay.empty()) return replay(opt);
    for (const auto& g : opt.common.params)
        if (g.values.size() != 1) throw std::invalid_argument("cpeed_live takes one value per --param");
    if (opt.symbols.empty() || opt.symbols.size() > kMaxInstruments || opt.common.strategy.half_spread < 1 ||
        (opt.depth_speed != "100ms" && opt.depth_speed != "1000ms") || opt.snapshot_limit < 1) {
        usage();
        return 2;
    }
    while (!opt.rest.empty() && opt.rest.back() == '/') opt.rest.pop_back();
    while (!opt.ws.empty() && opt.ws.back() == '/') opt.ws.pop_back();
    const StrategyParams sp = app::first_params(opt.common);

    std::vector<bn::Symbol> syms;
    std::printf("cpeed live: PAPER TRADING on Binance market data. No orders are sent anywhere.\n");
    for (const std::string& name : opt.symbols) {
        bn::Symbol s;
        s.lower = name;
        const std::string up = upper(name);
        if (!bn::parse_exchange_info(fetch(opt.rest + "/api/v3/exchangeInfo?symbol=" + up), up, s.info))
            throw std::runtime_error("unknown symbol or unexpected exchangeInfo for " + up);
        if (!bn::parse_ticker_price(fetch(opt.rest + "/api/v3/ticker/price?symbol=" + up), s.ref_price_e8))
            throw std::runtime_error("unexpected ticker response for " + up);
        s.scale = {s.info.tick_e8, s.info.step_e8};
        syms.push_back(std::move(s));
    }
    const EngineConfig cfg = bn::build_config(syms, opt.common.sizing, sp);
    for (std::size_t i = 0; i < syms.size(); ++i) {
        const auto& s = syms[i];
        const auto& ic = cfg.per_instrument[i];
        std::printf("  %-10s price %s  tick %s  step %s  order %s %s  max position %s %s\n", s.info.symbol.c_str(),
                    format_e8(s.ref_price_e8).c_str(), format_e8(s.info.tick_e8).c_str(),
                    format_e8(s.info.step_e8).c_str(), format_e8(s.scale.qty_e8(ic.quote_size)).c_str(),
                    s.info.base_asset.c_str(), format_e8(s.scale.qty_e8(ic.max_position)).c_str(),
                    s.info.base_asset.c_str());
    }
    std::printf("  strategy %s, fees %.2f/%.2f bps maker/taker, latency %.0f ms, queue model %s\n",
                std::string(with_strategy(sp.kind, []<class S>() { return S::kName; })).c_str(),
                opt.common.sizing.maker_fee_bps, opt.common.sizing.taker_fee_bps, opt.common.paper.latency / 1e6,
                opt.common.paper.queue_model ? "on" : "off");

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);
    return with_strategy(sp.kind, [&]<class S>() { return run<S>(opt, syms, cfg); });
} catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
}
