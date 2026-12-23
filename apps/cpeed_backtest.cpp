// cpeed_backtest: runs a strategy over recorded Binance sessions (cpeed_live --record),
// Binance historical trade files or klines, through the same engine and paper exchange
// used live. Parameter grids run in parallel. Two ways to keep yourself honest:
//   --split F          tune on the first F of the data, report the rest separately
//   --walk-forward K   K folds: tune on everything before each fold, trade the fold
#include <algorithm>
#include <atomic>
#include <cmath>
#include <ctime>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "app_common.hpp"
#include "cpeed/backtest/trades.hpp"
#include "cpeed/binance/driver.hpp"
#include "cpeed/engine.hpp"

using namespace cpeed;
namespace bn = cpeed::binance;

namespace {

struct Options {
    app::CommonOptions common;
    std::string recording;
    std::vector<std::string> trades, klines;
    std::string symbol = "BTCUSDT", base = "BTC", quote = "USDT";
    std::string tick = "0.01", step = "0.00001";
    Price spread_ticks = 1;
    double split = 0;  // 0 = no hold-out
    int walk_forward = 0;
    double warmup_days = 30;
    double capital = 0;  // 0 = max position value
    std::uint64_t min_fills = 30;
    backtest::KlinePath kline_path = backtest::KlinePath::OpenClose;
    double sample_s = 0;
    unsigned threads = 0;
    std::string equity_csv, results_csv;
};

void usage() {
    std::printf(
        "usage: cpeed_backtest (--recording FILE | --trades CSV... | --klines CSV...) [options]\n"
        "data:\n"
        "  --recording FILE      a session saved with cpeed_live --record (full order book)\n"
        "  --trades CSV          Binance trades or aggTrades file (repeat, in time order)\n"
        "  --klines CSV          Binance klines file, e.g. 1m candles (repeat, in time order)\n"
        "  --symbol S --tick T --step Q --base B --quote C\n"
        "                        instrument for --trades/--klines (default BTCUSDT 0.01 0.00001 BTC USDT)\n"
        "  --spread-ticks N      synthetic spread for --trades/--klines (default 1)\n"
        "  --kline-path P        oc (default: open then close) or ohlc (looks ahead; see docs)\n"
        "evaluation:\n"
        "  --split F             tune on the first F of the time range, report both parts (e.g. 0.7)\n"
        "  --walk-forward K      K folds; for each, pick the best grid point on all earlier data,\n"
        "                        then trade the fold with it. Reports only the traded folds.\n"
        "  --warmup-days D       history replayed before each window to warm up signals (default 30)\n"
        "  --capital V           capital for returns and the buy & hold benchmark (default: max position)\n"
        "  --min-fills N         a grid point needs N fills in training to be chosen (default 30)\n"
        "  --threads N           parallel runs (default: all cores)\n"
        "  --sample-s S          equity sampling interval (default 1 for recordings, 60 otherwise)\n"
        "  --equity-csv FILE     equity curve of a single run, or the stitched walk-forward folds\n"
        "  --results-csv FILE    one row per run\n"
        "%s\n",
        app::kCommonHelp);
    app::print_strategies();
}

std::string date(Nanos t) {
    const std::time_t s = static_cast<std::time_t>(t / 1'000'000'000);
    std::tm tm{};
    gmtime_r(&s, &tm);
    char buf[16];
    std::strftime(buf, sizeof buf, "%Y-%m-%d", &tm);
    return buf;
}

struct Data {
    std::unique_ptr<bn::Recording> rec;
    std::vector<bn::Symbol> syms;
    std::vector<backtest::TradeRow> rows;
    Nanos t0{}, t1{};
};

struct Job {
    std::size_t combo;
    StrategyParams sp;
    std::string label;
    int window;  // 0 = full, 1 = in-sample / training, 2 = out-of-sample / traded fold
    Nanos from, until;
    int fold = 0;
};

struct Result {
    PerfSummary perf;
    EngineStats stats;
    std::uint64_t hash{};
    bool reconciled{};
    Nanos killed_at{};  // the kill switch froze the position from here on
    Nanos equity_start{};
    std::vector<double> equity, bh_equity;
};

double sample_seconds(const Options& o, const Data& d) { return o.sample_s > 0 ? o.sample_s : (d.rec ? 1 : 60); }

template <class S>
Result run_one(const Data& d, const Options& o, const Job& job) {
    EngineConfig cfg = bn::build_config(d.syms, o.common.sizing, job.sp);
    cfg.trade_from = job.from;
    cfg.trade_until = job.until;
    auto engine = std::make_unique<BasicEngine<S>>(cfg);
    PaperConfig pc = o.common.paper;
    if (!d.rec) pc.fill_on_cross = false;  // synthetic book: only trades are evidence
    PaperExchange paper(pc);
    PerformanceTracker perf(bn::kPnlUnit, static_cast<Nanos>(sample_seconds(o, d) * 1e9), job.from, job.until);
    perf.set_buy_hold_notional(o.capital > 0 ? o.capital : o.common.sizing.max_position_value);
    Pipeline<BasicEngine<S>> pipe(*engine, paper, {nullptr, &perf, false});
    if (d.rec) {
        bn::Driver<BasicEngine<S>> driver(d.syms, pipe);
        driver.replay(*d.rec, job.until);
    } else {
        // Only replay a warm-up period before the window: signals need recent history,
        // not years of it.
        const auto warm = static_cast<Nanos>(o.warmup_days * 86400e9);
        const Nanos start = job.from > warm ? job.from - warm : 0;
        auto it = std::lower_bound(d.rows.begin(), d.rows.end(), start,
                                   [](const backtest::TradeRow& r, Nanos t) { return r.t < t; });
        backtest::TradeTape<BasicEngine<S>> tape(d.syms[0], pipe, o.spread_ticks);
        for (; it != d.rows.end(); ++it) {
            if (job.until && it->t >= job.until) break;
            tape.on_trade(*it);
        }
    }
    pipe.finish();
    Result r;
    r.perf = pipe.summary(bn::kPnlUnit);
    r.stats = engine->stats();
    r.hash = pipe.hash().value;
    r.reconciled = true;
    for (InstrumentId i = 0; i < cfg.instruments; ++i) r.reconciled &= engine->oms().position(i) == paper.position(i);
    r.equity = perf.equity();
    r.bh_equity = perf.buy_hold_equity();
    r.equity_start = perf.first_sample_time();
    r.killed_at = engine->killed_at();
    // A kill at the very end (finish() pulls quotes with a Kill event) is not a breach.
    if (r.killed_at && pipe.clock() - r.killed_at < 1'000'000) r.killed_at = 0;
    if (job.until && r.killed_at >= job.until) r.killed_at = 0;
    return r;
}

std::vector<Result> run_all(const Data& d, const Options& o, const std::vector<Job>& jobs) {
    std::vector<Result> results(jobs.size());
    std::atomic<std::size_t> next{0};
    std::mutex mu;
    std::string first_error;
    const unsigned n = std::max(1u, std::min<unsigned>(o.threads ? o.threads : std::thread::hardware_concurrency(),
                                                        static_cast<unsigned>(jobs.size())));
    auto worker = [&] {
        for (std::size_t k; (k = next.fetch_add(1)) < jobs.size();) {
            try {
                results[k] = with_strategy(jobs[k].sp.kind, [&]<class S>() { return run_one<S>(d, o, jobs[k]); });
            } catch (const std::exception& e) {
                std::lock_guard lock(mu);
                if (first_error.empty()) first_error = e.what();
            }
        }
    };
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < n; ++t) pool.emplace_back(worker);
    for (auto& t : pool) t.join();
    if (!first_error.empty()) throw std::runtime_error(first_error);
    for (std::size_t k = 0; k < jobs.size(); ++k)
        if (!results[k].reconciled) std::printf("WARNING: run %zu did not reconcile with the paper venue\n", k);
    return results;
}

// Ranking score: daily Sharpe when there are enough days, else per-sample Sharpe.
double score(const PerfSummary& p) { return p.days >= 20 ? p.daily_sharpe : p.sharpe; }

// Selection score: a handful of lucky trades is not a track record, and a run whose kill
// switch froze its position is not a valid result.
double selection_score(const Result& r, std::uint64_t min_fills) {
    if (r.killed_at) return -2e9;
    return r.perf.fills >= min_fills ? score(r.perf) : -1e9 + static_cast<double>(r.perf.fills);
}

std::vector<std::pair<StrategyParams, std::string>> make_combos(const Options& o) {
    std::vector<std::pair<StrategyParams, std::string>> combos{{o.common.strategy, ""}};
    for (const auto& g : o.common.params) {
        std::vector<std::pair<StrategyParams, std::string>> next;
        for (const auto& [sp, label] : combos)
            for (double v : g.values) {
                StrategyParams s = sp;
                if (!set_param(s, g.name, v))
                    throw std::invalid_argument("strategy has no parameter '" + g.name + "' (see --help)");
                char buf[64];
                std::snprintf(buf, sizeof buf, "%s%s=%g", label.empty() ? "" : " ", g.name.c_str(), v);
                next.push_back({s, label + buf});
            }
        combos.swap(next);
    }
    for (auto& c : combos)
        if (c.second.empty()) c.second = "(defaults)";
    return combos;
}

void write_results_csv(const std::string& path, const std::vector<Job>& jobs, const std::vector<Result>& results) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f) throw std::runtime_error("cannot write " + path);
    std::fprintf(f, "params,window,fold,from,until,pnl,sharpe,daily_sharpe,t_stat,days,max_drawdown,fills,maker_fills,"
                    "taker_fills,fees,volume,buy_hold,markout_1s_bps,markout_10s_bps,markout_60s_bps\n");
    const char* windows[] = {"full", "train", "test"};
    for (std::size_t k = 0; k < jobs.size(); ++k) {
        const auto& p = results[k].perf;
        std::fprintf(f, "\"%s\",%s,%d,%s,%s,%.8f,%.4f,%.4f,%.4f,%llu,%.8f,%llu,%llu,%llu,%.8f,%.4f,%.6f,%.4f,%.4f,%.4f\n",
                     jobs[k].label.c_str(), windows[jobs[k].window], jobs[k].fold, date(jobs[k].from).c_str(),
                     jobs[k].until ? date(jobs[k].until).c_str() : "end", p.pnl, p.sharpe, p.daily_sharpe, p.t_stat,
                     (unsigned long long)p.days, p.max_drawdown, (unsigned long long)p.fills,
                     (unsigned long long)p.maker_fills, (unsigned long long)p.taker_fills, p.fees, p.volume,
                     p.buy_hold, p.markout_bps[0], p.markout_bps[1], p.markout_bps[2]);
    }
    std::fclose(f);
    std::printf("results written to %s\n", path.c_str());
}

// Columns: unix time of the sample, seconds since the first, strategy PnL, and the
// always-long benchmark at the same constant exposure.
void write_equity(const std::string& path, const std::vector<double>& eq, const std::vector<double>& bh, double step,
                  Nanos start) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f) throw std::runtime_error("cannot write " + path);
    std::fprintf(f, "unix,seconds,pnl,always_long\n");
    for (std::size_t k = 0; k < eq.size(); ++k)
        std::fprintf(f, "%.0f,%.3f,%.8f,%.8f\n", static_cast<double>(start) / 1e9 + k * step, k * step, eq[k],
                     k < bh.size() ? bh[k] : 0.0);
    std::fclose(f);
    std::printf("equity curve written to %s\n", path.c_str());
}

void warn_killed(const Result& r, const std::string& what) {
    if (r.killed_at)
        std::printf("WARNING: %s: kill switch tripped on %s; the position was frozen from then on, so this\n"
                    "         result is not the strategy's. Raise --max-loss.\n",
                    what.c_str(), date(r.killed_at).c_str());
}

int walk_forward(const Data& d, const Options& o, const std::string& ccy) {
    const auto combos = make_combos(o);
    const int K = o.walk_forward;
    std::vector<Nanos> b(K + 2);
    for (int j = 0; j <= K + 1; ++j)
        b[j] = d.t0 + static_cast<Nanos>(static_cast<double>(d.t1 - d.t0) * j / (K + 1));
    b[K + 1] = d.t1 + 1;

    // Phase 1: every grid point on every training window (all data before the fold).
    std::vector<Job> train;
    for (int k = 1; k <= K; ++k)
        for (std::size_t c = 0; c < combos.size(); ++c)
            train.push_back({c, combos[c].first, combos[c].second, 1, b[0], b[k], k});
    std::printf("phase 1: %zu training runs (%zu grid points x %d folds)\n", train.size(), combos.size(), K);
    const auto tr = run_all(d, o, train);

    // Phase 2: trade each fold with the settings that scored best before it.
    std::vector<Job> test;
    std::vector<std::size_t> chosen(K + 1);
    for (int k = 1; k <= K; ++k) {
        std::size_t best = 0;
        for (std::size_t c = 1; c < combos.size(); ++c)
            if (selection_score(tr[(k - 1) * combos.size() + c], o.min_fills) >
                selection_score(tr[(k - 1) * combos.size() + best], o.min_fills))
                best = c;
        chosen[k] = (k - 1) * combos.size() + best;
        test.push_back({best, combos[best].first, combos[best].second, 2, b[k], b[k + 1], k});
    }
    const auto te = run_all(d, o, test);

    std::printf("\n%-4s %-23s %-34s %8s | %10s %8s %6s %11s\n", "fold", "traded period", "chosen on earlier data",
                "train sh", "pnl", "daily sh", "fills", "always long");
    const double step = sample_seconds(o, d);
    const std::size_t per_day = static_cast<std::size_t>(86400 / step);
    std::vector<double> daily, bh_daily, stitched{0}, stitched_bh{0};
    double total = 0, fees = 0, bh = 0;
    std::uint64_t fills = 0;
    for (int k = 1; k <= K; ++k) {
        const auto& p = te[k - 1].perf;
        std::printf("%-4d %s..%s %-34.34s %8.2f | %+10.4f %8.2f %6llu %+10.4f\n", k, date(b[k]).c_str(),
                    date(std::min(b[k + 1], d.t1)).c_str(), test[k - 1].label.c_str(), score(tr[chosen[k]].perf), p.pnl,
                    p.daily_sharpe, (unsigned long long)p.fills, p.buy_hold);
        total += p.pnl;
        fees += p.fees;
        fills += p.fills;
        bh += p.buy_hold;
        warn_killed(te[k - 1], "fold " + std::to_string(k));
        const auto& eq = te[k - 1].equity;
        const auto& be = te[k - 1].bh_equity;
        for (std::size_t j = per_day; j < eq.size(); j += per_day) daily.push_back(eq[j] - eq[j - per_day]);
        for (std::size_t j = per_day; j < be.size(); j += per_day) bh_daily.push_back(be[j] - be[j - per_day]);
        const double base = stitched.back(), bh_base = stitched_bh.back();
        for (std::size_t j = 1; j < eq.size(); ++j) stitched.push_back(base + eq[j]);
        for (std::size_t j = 1; j < be.size(); ++j) stitched_bh.push_back(bh_base + be[j]);
    }
    auto sharpe_of = [](const std::vector<double>& x) {
        double mean = 0, m2 = 0;
        for (std::size_t j = 0; j < x.size(); ++j) {
            const double delta = x[j] - mean;
            mean += delta / static_cast<double>(j + 1);
            m2 += delta * (x[j] - mean);
        }
        const double sd = x.size() > 1 ? std::sqrt(m2 / static_cast<double>(x.size() - 1)) : 0;
        return sd > 0 ? mean / sd * std::sqrt(365.0) : 0.0;
    };
    double mean = 0, m2 = 0, pos = 0;
    for (std::size_t j = 0; j < daily.size(); ++j) {
        const double delta = daily[j] - mean;
        mean += delta / static_cast<double>(j + 1);
        m2 += delta * (daily[j] - mean);
        pos += daily[j] > 0;
    }
    const double sd = daily.size() > 1 ? std::sqrt(m2 / static_cast<double>(daily.size() - 1)) : 0;
    std::printf("\nout-of-sample total over %d folds (%zu days): pnl %+.4f %s after %.4f fees, %llu fills\n", K,
                daily.size(), total, ccy.c_str(), fees, (unsigned long long)fills);
    if (sd > 0)
        std::printf("  daily sharpe %.2f, t-stat %.2f, positive days %.0f%%; always long, same exposure: %+.4f %s, sharpe %.2f\n",
                    mean / sd * std::sqrt(365.0), mean / sd * std::sqrt(static_cast<double>(daily.size())),
                    100 * pos / static_cast<double>(daily.size()), bh, ccy.c_str(), sharpe_of(bh_daily));
    std::printf("Every traded fold used settings chosen only on data before it. %zu grid points were searched;\n"
                "a t-stat below ~2 is not evidence of an edge.\n", combos.size());
    if (!o.equity_csv.empty()) write_equity(o.equity_csv, stitched, stitched_bh, step, te[0].equity_start);
    if (!o.results_csv.empty()) {
        std::vector<Job> all = train;
        all.insert(all.end(), test.begin(), test.end());
        std::vector<Result> res = tr;
        res.insert(res.end(), te.begin(), te.end());
        write_results_csv(o.results_csv, all, res);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) try {
    Options o;
    o.common.sizing.max_loss = 1e9;  // backtests: off unless asked for (a tripped switch freezes the position)
    for (int a = 1; a < argc; ++a) {
        const std::string arg = argv[a];
        auto value = [&]() -> std::string {
            if (a + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++a];
        };
        if (app::parse_common(arg, value, o.common)) continue;
        if (arg == "--recording") o.recording = value();
        else if (arg == "--trades") o.trades.push_back(value());
        else if (arg == "--klines") o.klines.push_back(value());
        else if (arg == "--symbol") o.symbol = value();
        else if (arg == "--tick") o.tick = value();
        else if (arg == "--step") o.step = value();
        else if (arg == "--base") o.base = value();
        else if (arg == "--quote") o.quote = value();
        else if (arg == "--spread-ticks") o.spread_ticks = std::stoll(value());
        else if (arg == "--split") o.split = std::stod(value());
        else if (arg == "--walk-forward") o.walk_forward = std::stoi(value());
        else if (arg == "--warmup-days") o.warmup_days = std::stod(value());
        else if (arg == "--capital") o.capital = std::stod(value());
        else if (arg == "--min-fills") o.min_fills = std::stoull(value());
        else if (arg == "--kline-path") {
            const std::string v = value();
            if (v == "oc") o.kline_path = backtest::KlinePath::OpenClose;
            else if (v == "ohlc") o.kline_path = backtest::KlinePath::Ohlc;
            else throw std::invalid_argument("--kline-path must be oc or ohlc");
        }
        else if (arg == "--threads") o.threads = static_cast<unsigned>(std::stoul(value()));
        else if (arg == "--sample-s") o.sample_s = std::stod(value());
        else if (arg == "--equity-csv") o.equity_csv = value();
        else if (arg == "--results-csv") o.results_csv = value();
        else {
            usage();
            return arg == "--help" ? 0 : 2;
        }
    }
    const int sources = !o.recording.empty() + !o.trades.empty() + !o.klines.empty();
    if (sources != 1 || o.split < 0 || o.split >= 1 || o.spread_ticks < 1 || o.walk_forward < 0 ||
        (o.split > 0 && o.walk_forward > 0) || o.warmup_days < 0) {
        usage();
        return 2;
    }

    // ---- load data ----
    Data d;
    if (!o.recording.empty()) {
        d.rec = std::make_unique<bn::Recording>(o.recording);
        d.syms = bn::decode_meta(d.rec->meta());
        if (d.syms.empty()) throw std::runtime_error("recording has no symbol metadata");
        if (!bn::recording_time_range(*d.rec, d.t0, d.t1)) throw std::runtime_error("recording has no market data");
    } else {
        const bool kl = !o.klines.empty();
        for (const auto& f : kl ? o.klines : o.trades) {
            auto rows = kl ? backtest::load_klines_csv(f, o.kline_path) : backtest::load_trades_csv(f);
            if (!d.rows.empty() && !rows.empty() && rows.front().t < d.rows.back().t)
                throw std::runtime_error(f + " starts before the previous file ends: pass files in time order");
            d.rows.insert(d.rows.end(), rows.begin(), rows.end());
        }
        if (d.rows.empty()) throw std::runtime_error("no data loaded");
        bn::Symbol s;
        s.info.symbol = o.symbol;
        s.info.base_asset = o.base;
        s.info.quote_asset = o.quote;
        if (!parse_e8(o.tick, s.info.tick_e8) || !parse_e8(o.step, s.info.step_e8) || s.info.tick_e8 <= 0 ||
            s.info.step_e8 <= 0)
            throw std::invalid_argument("bad --tick or --step");
        s.scale = {s.info.tick_e8, s.info.step_e8};
        s.ref_price_e8 = d.rows.front().price_e8;
        s.lower = o.symbol;
        d.syms.push_back(s);
        d.t0 = d.rows.front().t;
        d.t1 = d.rows.back().t;
    }
    const std::string ccy = d.syms[0].info.quote_asset;
    const std::string strategy = std::string(with_strategy(o.common.strategy.kind, []<class S>() { return S::kName; }));
    const char* source = d.rec ? "recorded order book" : !o.klines.empty() ? "klines (synthetic book)" : "trades (synthetic book)";
    std::printf("cpeed backtest: %s on %s %s, %s to %s (%.1f days)\n", strategy.c_str(), d.syms[0].info.symbol.c_str(),
                source, date(d.t0).c_str(), date(d.t1).c_str(), static_cast<double>(d.t1 - d.t0) / 86400e9);
    std::printf("  fees %.2f/%.2f bps maker/taker, latency %.0f ms, queue model %s\n", o.common.sizing.maker_fee_bps,
                o.common.sizing.taker_fee_bps, o.common.paper.latency / 1e6, o.common.paper.queue_model ? "on" : "off");
    if (o.walk_forward > 0) return walk_forward(d, o, ccy);

    const auto combos = make_combos(o);
    std::vector<Job> jobs;
    const Nanos cut = d.t0 + static_cast<Nanos>(o.split * static_cast<double>(d.t1 - d.t0));
    for (std::size_t c = 0; c < combos.size(); ++c) {
        if (o.split > 0) {
            jobs.push_back({c, combos[c].first, combos[c].second, 1, 0, cut});
            jobs.push_back({c, combos[c].first, combos[c].second, 2, cut, 0});
        } else {
            jobs.push_back({c, combos[c].first, combos[c].second, 0, 0, 0});
        }
    }
    std::printf("  %zu run(s)\n", jobs.size());
    const auto results = run_all(d, o, jobs);

    // ---- report ----
    if (jobs.size() == 1) {
        const Result& r = results[0];
        app::print_perf(r.perf, ccy, o.capital > 0 ? o.capital : o.common.sizing.max_position_value);
        const auto& s = r.stats;
        std::printf("orders new=%llu cancels=%llu  book_errors=%llu\nrisk:", (unsigned long long)s.new_orders,
                    (unsigned long long)s.cancels, (unsigned long long)s.book_errors);
        const char* names[] = {"ok", "killed", "qty", "notional", "collar", "position", "self_cross", "rate"};
        for (std::size_t k = 0; k < s.risk.size(); ++k) std::printf(" %s=%llu", names[k], (unsigned long long)s.risk[k]);
        std::printf("\n");
        std::printf("order hash=%016llx\n", (unsigned long long)r.hash);
        warn_killed(r, "this run");
        if (!o.equity_csv.empty()) write_equity(o.equity_csv, r.equity, r.bh_equity, sample_seconds(o, d), r.equity_start);
    } else {
        const std::size_t stride = o.split > 0 ? 2 : 1;
        std::vector<std::size_t> order(combos.size());
        for (std::size_t c = 0; c < combos.size(); ++c) order[c] = c;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return selection_score(results[a * stride], o.min_fills) >
                   selection_score(results[b * stride], o.min_fills);
        });
        if (o.split > 0) {
            std::printf("\n%-40s | %10s %7s %6s | %10s %7s %6s %6s\n", "parameters (sorted by in-sample Sharpe)", "IS pnl",
                        "sharpe", "fills", "OOS pnl", "sharpe", "t", "fills");
            for (std::size_t c : order) {
                const auto& is = results[c * 2].perf;
                const auto& oos = results[c * 2 + 1].perf;
                const std::string label = jobs[c * 2].label + (results[c * 2].killed_at || results[c * 2 + 1].killed_at ? " [KILLED]" : "");
                std::printf("%-40.40s | %+10.4f %7.2f %6llu | %+10.4f %7.2f %6.2f %6llu\n", label.c_str(),
                            is.pnl, score(is), (unsigned long long)is.fills, oos.pnl, score(oos), oos.t_stat,
                            (unsigned long long)oos.fills);
            }
            const auto& best = results[order[0] * 2 + 1].perf;
            std::printf("\nbest in-sample (%s) on held-out data: pnl %+.4f %s, sharpe %.2f, %llu fills"
                        " (buy & hold same notional %+.4f).\n",
                        jobs[order[0] * 2].label.c_str(), best.pnl, ccy.c_str(), score(best),
                        (unsigned long long)best.fills, best.buy_hold);
            std::printf("Only the held-out number is evidence. In-sample results are inflated by the search itself.\n");
        } else {
            std::printf("\n%-40s | %10s %7s %6s %8s %6s %6s %9s %8s\n", "parameters (sorted by Sharpe)", "pnl", "sharpe",
                        "t", "max dd", "fills", "maker%", "fees", "mk 60s");
            for (std::size_t c : order) {
                const auto& p = results[c].perf;
                const std::string label = jobs[c].label + (results[c].killed_at ? " [KILLED]" : "");
                std::printf("%-40.40s | %+10.4f %7.2f %6.2f %8.4f %6llu %5.0f%% %9.4f %+8.2f\n", label.c_str(),
                            p.pnl, score(p), p.t_stat, p.max_drawdown, (unsigned long long)p.fills,
                            p.fills ? 100.0 * p.maker_fills / p.fills : 0.0, p.fees, p.markout_bps[2]);
            }
        }
    }
    if (!o.results_csv.empty()) write_results_csv(o.results_csv, jobs, results);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
}
