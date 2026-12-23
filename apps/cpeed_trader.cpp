// cpeed_trader: keeps a Binance spot account (real, testnet or paper) in line with a
// strategy, with the same safety rails in every mode.
//
// Two ways to say what to hold:
//   strategy mode (default)  one symbol; the strategy runs inside the same engine as the
//                            backtester ("shadow engine"), fed with the same candle replay,
//                            and its position is the target.
//   --targets FILE           several symbols; target weights written by a signal job
//                            (any external signal job writes this file)
//                            are turned into positions worth weight x --capital.
//
// Modes:
//   paper    (default) public market data, simulated fills, nothing is sent anywhere
//   testnet  signed orders on Binance's Spot Test Network (fake money)
//   live     real orders with real money: needs --confirm-real-money and --max-position
//
// Safety: hard position cap, daily turnover and order limits, loss limit, STOP file,
// state saved atomically around every order, crash recovery by client order id,
// reconciliation against the account balance, sticky halts.
#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include "app_common.hpp"
#include "cpeed/backtest/trades.hpp"
#include "cpeed/engine.hpp"
#include "cpeed/trading/account.hpp"

using namespace cpeed;
namespace bn = cpeed::binance;
namespace tr = cpeed::trading;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

struct Options {
    app::CommonOptions common;
    bool strategy_given = false;
    std::string mode = "paper";
    bool confirm_real = false;
    std::string symbol = "BTCUSDT";
    double exposure = 100;
    double max_position = 0;
    double max_daily_turnover = 0;
    std::int64_t max_daily_orders = 20;
    double slippage_bps = 20;
    double max_loss = 0;
    double paper_fee_bps = 10;
    std::string interval = "15m";
    double warmup_days = 60;
    double poll_s = 60;
    bool once = false, dry_run = false, resume = false, flatten = false, flatten_on_stop = false;
    std::string state_path, stop_file = "STOP", rest_url, journal_path;
    // target-weights mode
    std::string targets_path, state_dir = "trading";
    double capital = 0;
    double band = 0.01;
    double max_target_age_h = 36;
};

void usage() {
    std::printf(
        "usage: cpeed_trader [options]\n"
        "mode:\n"
        "  --mode M              paper (default), testnet or live\n"
        "  --confirm-real-money  required for --mode live\n"
        "  --dry-run             decide and log, but never send an order\n"
        "  --once                run one cycle and exit (for a scheduler)\n"
        "what to trade, strategy mode (one symbol):\n"
        "  --symbol S            Binance spot symbol (default BTCUSDT)\n"
        "  --exposure V          value held when the strategy is fully in, quote currency (default 100)\n"
        "  --strategy NAME --param NAME=V\n"
        "                        default: long-only trend filter, fast_s=86400 slow_s=1209600 entry_bps=50\n"
        "  --interval I          kline interval the strategy sees (default 15m)\n"
        "  --warmup-days D       history replayed at start to warm up the strategy (default 60)\n"
        "what to trade, target-weights mode (several symbols):\n"
        "  --targets FILE        target weight per symbol, written by an external signal job\n"
        "  --capital V           quote currency the weights apply to (required)\n"
        "  --band F              ignore weight differences below F (default 0.01)\n"
        "  --max-target-age-h H  do not trade on targets older than this (default 36)\n"
        "  --state-dir DIR       one state file and journal per symbol (default ./trading)\n"
        "limits:\n"
        "  --max-position V      hard cap on one position's value (live: required; else 1.5 x exposure,\n"
        "                        or the capital in target-weights mode)\n"
        "  --max-daily-turnover V  per symbol and UTC day (default 4 x exposure, or 2 x capital)\n"
        "  --max-daily-orders N  per symbol and UTC day (default 20)\n"
        "  --max-loss V          halt when PnL falls below -V (default 0.5 x exposure, or 0.3 x capital\n"
        "                        for the whole portfolio)\n"
        "  --slippage-bps B      limit price this far through the touch (default 20)\n"
        "control:\n"
        "  --poll-s S            seconds between cycles (default 60)\n"
        "  --stop-file F         halt when this file exists (default ./STOP)\n"
        "  --flatten-on-stop     sell the managed positions when halting on the STOP file\n"
        "  --flatten             sell the managed positions now, then exit\n"
        "  --resume              clear a previous halt (after you have checked why)\n"
        "  --state FILE          strategy mode: state file (default cpeed_trader_<SYMBOL>_<mode>.state)\n"
        "  --journal FILE        strategy mode: trade journal (default: state file name with .trades.csv)\n"
        "  --rest-url URL        override the API base URL\n"
        "credentials (environment only, never on the command line):\n"
        "  testnet: BINANCE_TESTNET_API_KEY, BINANCE_TESTNET_API_SECRET\n"
        "  live:    BINANCE_API_KEY, BINANCE_API_SECRET\n"
        "alerts (optional): TELEGRAM_BOT_TOKEN and TELEGRAM_CHAT_ID send a message on every fill\n"
        "  and every new halt\n");
}

std::string utc(std::int64_t ms) { return tr::TradeJournal::utc(ms); }

double units_of(const StrategyParams& sp) {
    return with_strategy(sp.kind, [&]<class S>() {
        for (std::size_t k = 0; k < S::kParams.size(); ++k)
            if (S::kParams[k].name == "units") return std::isnan(sp.extra[k]) ? S::kParams[k].def : sp.extra[k];
        return 1.0;
    });
}

tr::Limits limits_of(const Options& o) {
    tr::Limits lim;
    lim.max_position_value = o.max_position;
    lim.max_daily_turnover = o.max_daily_turnover;
    lim.max_daily_orders = o.max_daily_orders;
    lim.slippage_bps = o.slippage_bps;
    return lim;
}

std::unique_ptr<tr::Venue> make_venue(const Options& o, bn::RestClient& rest, tr::MarketData& md,
                                      const std::string& symbol) {
    if (o.mode == "paper") return std::make_unique<tr::PaperVenue>(md, o.paper_fee_bps);
    return std::make_unique<tr::BinanceVenue>(rest, symbol, o.mode);
}

void sleep_poll(double s) {
    for (int w = 0; w < static_cast<int>(s * 10) && !g_stop; ++w)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

// ---- strategy mode: one symbol, shadow engine --------------------------------------------
template <class S>
int run(const Options& o, const StrategyParams& sp, bn::RestClient& rest, tr::Venue& venue, tr::MarketData& md) {
    tr::Notifier notify = tr::Notifier::from_env();
    tr::Limits lim = limits_of(o);
    lim.tolerance_value = 0.05 * o.exposure;
    tr::Account acct({o.mode, o.symbol, o.state_path, o.journal_path, o.dry_run, lim}, rest, venue, md, notify);
    acct.open(o.resume);
    const bn::SymbolRules& rules = acct.rules;
    tr::tlog(rest, "%s %s on %s: %s %s held by this program, %lld orders so far (state %s)", venue.name().c_str(),
             o.symbol.c_str(), rest.base().c_str(), format_e8(acct.st.managed_qty_e8).c_str(), rules.base.c_str(),
             (long long)acct.st.orders_total, o.state_path.c_str());
    if (!acct.recover()) return acct.halted_exit();

    // Shadow engine: the strategy, exactly as backtested.
    std::vector<bn::Kline> bars;
    const std::int64_t warm_start = rest.now_ms() - static_cast<std::int64_t>(o.warmup_days * 86400e3);
    if (!md.closed_klines(o.interval, warm_start, bars) || bars.empty())
        throw std::runtime_error("cannot read klines for warm-up");
    bn::Symbol sym;
    sym.info = {o.symbol, rules.base, rules.quote, rules.tick_e8, rules.step_e8};
    sym.scale = {rules.tick_e8, rules.step_e8};
    sym.lower = o.symbol;
    sym.ref_price_e8 = bars.front().close_e8;
    bn::Sizing z;
    z.quote_value = o.exposure / units_of(sp);
    z.max_position_value = o.exposure * 100;  // the shadow is not the risk control; the executor is
    z.max_loss = 1e12;
    const EngineConfig cfg = bn::build_config({sym}, z, sp);
    auto engine = std::make_unique<BasicEngine<S>>(cfg);
    PaperConfig pc;
    pc.fill_on_cross = false;
    PaperExchange shadow_venue(pc);
    Pipeline<BasicEngine<S>> pipe(*engine, shadow_venue, {nullptr, nullptr, false});
    backtest::TradeTape<BasicEngine<S>> tape(sym, pipe);
    std::int64_t last_open_ms = -1;
    std::uint64_t row_id = 0;
    auto feed = [&](const std::vector<bn::Kline>& ks) {
        for (const auto& k : ks) {
            if (k.open_ms <= last_open_ms) continue;
            std::vector<backtest::TradeRow> rows;
            backtest::append_kline(rows, row_id, static_cast<Nanos>(k.open_ms) * 1'000'000,
                                   static_cast<Nanos>(k.close_ms + 1) * 1'000'000, k.open_e8, k.high_e8, k.low_e8,
                                   k.close_e8, k.volume_e8);
            for (const auto& r : rows) tape.on_trade(r);
            last_open_ms = k.open_ms;
        }
    };
    feed(bars);
    tr::tlog(rest, "strategy %s warmed up on %zu bars (%s to %s)", std::string(S::kName).c_str(), bars.size(),
             utc(bars.front().open_ms).c_str(), utc(bars.back().close_ms).c_str());

    if (o.flatten) {
        acct.flatten("--flatten");
        return acct.st.halted ? acct.halted_exit() : 0;
    }

    for (;;) {
        rest.sync_time();  // signed requests carry the server's time; keep the offset fresh
        bars.clear();
        if (md.closed_klines(o.interval, last_open_ms + 1, bars)) feed(bars);
        const std::int64_t target_e8 = engine->oms().position(0) * rules.step_e8;
        bn::BookTop top;
        const bool have_top = md.top(top);
        const double mid = have_top ? 0.5 * (tr::e8(top.bid_e8) + tr::e8(top.ask_e8)) : 0;
        acct.roll_day(rest.now_ms() / 86'400'000);

        if (std::filesystem::exists(o.stop_file)) {
            acct.st.halt("STOP file " + o.stop_file + " present");
            if (o.flatten_on_stop) acct.flatten("STOP file");
        }
        if (have_top && tr::pnl(acct.st, mid) < -o.max_loss) {
            acct.st.halt("loss limit: pnl " + std::to_string(tr::pnl(acct.st, mid)));
            acct.flatten("loss limit");
        }
        acct.reconcile();
        if (acct.st.halted) return acct.halted_exit();

        if (have_top) {
            const tr::Plan plan = acct.rebalance(target_e8, top, lim);
            tr::tlog(rest, "%s %s/%s  target %s  held %s %s (%.2f %s)  pnl %+.4f  fees %.4f  orders today %lld  [%s]",
                     o.symbol.c_str(), format_e8(top.bid_e8).c_str(), format_e8(top.ask_e8).c_str(),
                     format_e8(target_e8).c_str(), format_e8(acct.st.managed_qty_e8).c_str(), rules.base.c_str(),
                     tr::e8(acct.st.managed_qty_e8) * mid, rules.quote.c_str(), tr::pnl(acct.st, mid),
                     tr::e8(acct.st.fees_quote_e8), (long long)acct.st.day_orders, plan.why.c_str());
        } else {
            tr::tlog(rest, "could not read the book; skipping this cycle");
        }
        acct.save();
        if (acct.st.halted) return acct.halted_exit();
        if (o.once || g_stop) return 0;
        sleep_poll(o.poll_s);
        if (g_stop) return 0;
    }
}

// ---- target-weights mode: several symbols, weights from a file ----------------------------
struct Targets {
    std::string strategy;
    std::int64_t asof_ms = 0;
    std::map<std::string, double> weights;
};

// Format (written by the signal job):
//   # comment
//   strategy <name>
//   asof_ms <unix ms of the close the weights were decided at>
//   <SYMBOL> <weight>        one per line, weights >= 0 summing to at most 1
Targets read_targets(const std::string& path) {
    std::ifstream f(path);
    if (!f) throw std::runtime_error("cannot read targets file " + path);
    Targets t;
    double sum = 0;
    for (std::string line; std::getline(f, line);) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream in(line);
        std::string key, value;
        in >> key >> value;
        if (key == "strategy") t.strategy = value;
        else if (key == "asof_ms") t.asof_ms = std::stoll(value);
        else {
            const bool ok_name = !key.empty() && key.size() <= 20 &&
                                 std::all_of(key.begin(), key.end(), [](char c) { return std::isupper(c) || std::isdigit(c); });
            const double w = std::stod(value);
            if (!ok_name || !(w >= 0 && w <= 1)) throw std::runtime_error("bad target line in " + path + ": " + line);
            t.weights[key] = w;
            sum += w;
        }
    }
    if (t.asof_ms <= 0 || t.strategy.empty()) throw std::runtime_error(path + ": missing strategy or asof_ms");
    if (sum > 1.0 + 1e-6) throw std::runtime_error(path + ": weights add up to more than 1");
    if (t.weights.size() > 30) throw std::runtime_error(path + ": more than 30 symbols");
    return t;
}

int run_targets(const Options& o, bn::RestClient& rest) {
    tr::Notifier notify = tr::Notifier::from_env();
    std::filesystem::create_directories(o.state_dir);
    Targets targets = read_targets(o.targets_path);

    // Every symbol with a target, plus every symbol this program still holds (to sell it).
    std::set<std::string> symbols;
    for (const auto& [s, w] : targets.weights) symbols.insert(s);
    const std::string suffix = "-" + o.mode + ".state";
    for (const auto& e : std::filesystem::directory_iterator(o.state_dir)) {
        const std::string name = e.path().filename().string();
        if (name.size() > suffix.size() && name.ends_with(suffix)) symbols.insert(name.substr(0, name.size() - suffix.size()));
    }

    tr::Limits lim = limits_of(o);
    lim.tolerance_value = o.band * o.capital;
    std::vector<std::unique_ptr<tr::MarketData>> mds;
    std::vector<std::unique_ptr<tr::Venue>> venues;
    std::vector<std::unique_ptr<tr::Account>> accts;
    for (const auto& s : symbols) {
        mds.push_back(std::make_unique<tr::MarketData>(rest, s));
        venues.push_back(make_venue(o, rest, *mds.back(), s));
        const std::string base = o.state_dir + "/" + s + "-" + o.mode;
        accts.push_back(std::make_unique<tr::Account>(
            tr::AccountConfig{o.mode, s, base + ".state", base + ".trades.csv", o.dry_run, lim}, rest, *venues.back(),
            *mds.back(), notify));
        accts.back()->open(o.resume);
    }
    tr::tlog(rest, "%s portfolio on %s: %zu symbols, capital %.2f, targets '%s' as of %s", o.mode.c_str(),
             rest.base().c_str(), accts.size(), o.capital, targets.strategy.c_str(), utc(targets.asof_ms).c_str());

    // A halt anywhere halts everything: the portfolio is one decision.
    auto halt_all = [&](const std::string& why) {
        for (auto& a : accts) a->st.halt(why);
    };
    auto halted_exit_all = [&] {
        std::string why;
        for (auto& a : accts)
            if (a->st.halted && why.empty()) why = a->symbol() + ": " + a->st.halt_reason;
        for (auto& a : accts) {
            a->st.halt("portfolio halted (" + why + ")");
            a->save();
        }
        for (auto& a : accts)
            if (a->st.halted) a->halted_exit();
        return 3;
    };
    bool recovered = true;
    for (auto& a : accts) recovered &= a->recover();
    if (!recovered) return halted_exit_all();
    auto flatten_all = [&](const char* why) {
        for (auto& a : accts) a->flatten(why);
    };
    if (o.flatten) {
        flatten_all("--flatten");
        for (auto& a : accts)
            if (a->st.halted) return halted_exit_all();
        return 0;
    }

    bool stale_alerted = false;
    for (;;) {
        rest.sync_time();
        if (!o.once) targets = read_targets(o.targets_path);  // the signal job rewrites it daily
        const std::int64_t now = rest.now_ms();
        std::map<std::string, bn::BookTop> tops;
        double pnl = 0;
        bool all_prices = true;
        for (auto& a : accts) {
            a->roll_day(now / 86'400'000);
            bn::BookTop t;
            if (a->market().top(t)) {
                tops[a->symbol()] = t;
                pnl += tr::pnl(a->st, 0.5 * (tr::e8(t.bid_e8) + tr::e8(t.ask_e8)));
            } else {
                all_prices = false;
            }
        }
        if (std::filesystem::exists(o.stop_file)) {
            halt_all("STOP file " + o.stop_file + " present");
            if (o.flatten_on_stop) flatten_all("STOP file");
        }
        if (all_prices && pnl < -o.max_loss) {
            halt_all("portfolio loss limit: pnl " + std::to_string(pnl));
            flatten_all("loss limit");
        }
        for (auto& a : accts) a->reconcile();
        for (auto& a : accts)
            if (a->st.halted) return halted_exit_all();

        const double age_h = static_cast<double>(now - targets.asof_ms) / 3.6e6;
        if (age_h > o.max_target_age_h) {
            tr::tlog(rest, "targets are %.1f hours old (limit %.0f): holding positions, not trading", age_h,
                     o.max_target_age_h);
            if (!stale_alerted)  // once per run, not once per poll
                notify.send("cpeed " + o.mode + ": targets file is " + std::to_string(static_cast<int>(age_h)) +
                            " hours old; is the signal job running?");
            stale_alerted = true;
        } else {
            // Sells first, so their proceeds pay for the buys.
            std::vector<std::pair<int, tr::Account*>> order;
            for (auto& a : accts) {
                auto it = tops.find(a->symbol());
                if (it == tops.end()) continue;
                const double mid = 0.5 * (tr::e8(it->second.bid_e8) + tr::e8(it->second.ask_e8));
                const auto w = targets.weights.count(a->symbol()) ? targets.weights.at(a->symbol()) : 0.0;
                const auto target = static_cast<std::int64_t>(w * o.capital / mid * 1e8);
                order.push_back({target < a->st.managed_qty_e8 ? 0 : 1, a.get()});
            }
            std::stable_sort(order.begin(), order.end(), [](auto& x, auto& y) { return x.first < y.first; });
            for (auto& [_, a] : order) {
                const bn::BookTop& t = tops[a->symbol()];
                const double mid = 0.5 * (tr::e8(t.bid_e8) + tr::e8(t.ask_e8));
                const double w = targets.weights.count(a->symbol()) ? targets.weights.at(a->symbol()) : 0.0;
                const auto target = static_cast<std::int64_t>(w * o.capital / mid * 1e8);
                const tr::Plan plan = a->rebalance(target, t, lim);
                tr::tlog(rest, "%-10s weight %.3f  target %s  held %s (%.2f %s)  pnl %+.4f  [%s]", a->symbol().c_str(), w,
                         format_e8(target).c_str(), format_e8(a->st.managed_qty_e8).c_str(),
                         tr::e8(a->st.managed_qty_e8) * mid, a->rules.quote.c_str(), tr::pnl(a->st, mid),
                         plan.why.c_str());
            }
        }
        double value = 0;
        pnl = 0;
        for (auto& a : accts) {
            a->save();
            auto it = tops.find(a->symbol());
            if (it == tops.end()) continue;
            const double mid = 0.5 * (tr::e8(it->second.bid_e8) + tr::e8(it->second.ask_e8));
            value += tr::e8(a->st.managed_qty_e8) * mid;
            pnl += tr::pnl(a->st, mid);
        }
        tr::tlog(rest, "portfolio: holdings worth %.2f of capital %.2f, pnl %+.4f", value, o.capital, pnl);
        for (auto& a : accts)
            if (a->st.halted) return halted_exit_all();
        if (o.once || g_stop) return 0;
        sleep_poll(o.poll_s);
        if (g_stop) return 0;
    }
}

}  // namespace

int main(int argc, char** argv) try {
    Options o;
    for (int a = 1; a < argc; ++a) {
        const std::string arg = argv[a];
        auto value = [&]() -> std::string {
            if (a + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++a];
        };
        // Only the strategy options are shared with the other tools: sizing and risk limits
        // mean something different here and are parsed below.
        if (arg == "--strategy" || arg == "--param") {
            o.strategy_given |= arg == "--strategy";
            app::parse_common(arg, value, o.common);
        } else if (arg == "--mode") o.mode = value();
        else if (arg == "--confirm-real-money") o.confirm_real = true;
        else if (arg == "--symbol") o.symbol = value();
        else if (arg == "--exposure") o.exposure = std::stod(value());
        else if (arg == "--max-position") o.max_position = std::stod(value());
        else if (arg == "--max-daily-turnover") o.max_daily_turnover = std::stod(value());
        else if (arg == "--max-daily-orders") o.max_daily_orders = std::stoll(value());
        else if (arg == "--max-loss") o.max_loss = std::stod(value());
        else if (arg == "--slippage-bps") o.slippage_bps = std::stod(value());
        else if (arg == "--paper-fee-bps") o.paper_fee_bps = std::stod(value());
        else if (arg == "--interval") o.interval = value();
        else if (arg == "--warmup-days") o.warmup_days = std::stod(value());
        else if (arg == "--poll-s") o.poll_s = std::stod(value());
        else if (arg == "--once") o.once = true;
        else if (arg == "--dry-run") o.dry_run = true;
        else if (arg == "--resume") o.resume = true;
        else if (arg == "--flatten") o.flatten = true;
        else if (arg == "--flatten-on-stop") o.flatten_on_stop = true;
        else if (arg == "--state") o.state_path = value();
        else if (arg == "--stop-file") o.stop_file = value();
        else if (arg == "--journal") o.journal_path = value();
        else if (arg == "--rest-url") o.rest_url = value();
        else if (arg == "--targets") o.targets_path = value();
        else if (arg == "--capital") o.capital = std::stod(value());
        else if (arg == "--band") o.band = std::stod(value());
        else if (arg == "--max-target-age-h") o.max_target_age_h = std::stod(value());
        else if (arg == "--state-dir") o.state_dir = value();
        else {
            usage();
            return arg == "--help" ? 0 : 2;
        }
    }
    if (o.mode != "paper" && o.mode != "testnet" && o.mode != "live") {
        usage();
        return 2;
    }
    const bool targets_mode = !o.targets_path.empty();

    StrategyParams sp;
    if (!targets_mode) {
        // Default strategy: a long-only trend filter (1-day close above its 14-day average).
        if (!o.strategy_given) {
            o.common.strategy.kind = StrategyKind::Trend;
            set_param(o.common.strategy, "fast_s", 86400);
            set_param(o.common.strategy, "slow_s", 1209600);
            set_param(o.common.strategy, "entry_bps", 50);
            set_param(o.common.strategy, "long_only", 1);
        }
        sp = app::first_params(o.common);
        if (sp.kind == StrategyKind::MarketMaker || sp.kind == StrategyKind::Imbalance)
            throw std::invalid_argument("cpeed_trader runs slow directional strategies (trend, breakout, meanrev); "
                                        "quoting strategies need the order book and low latency");
    } else if (o.strategy_given) {
        throw std::invalid_argument("--targets and --strategy are alternatives: the targets file says what to hold");
    }

    // Limits: explicit for real money, conservative defaults otherwise.
    if (o.mode == "live" && !o.confirm_real)
        throw std::invalid_argument("--mode live trades real money: add --confirm-real-money if you mean it");
    if (o.mode == "live" && o.max_position <= 0)
        throw std::invalid_argument("--mode live requires an explicit --max-position");
    if (targets_mode) {
        if (o.capital <= 0) throw std::invalid_argument("--targets needs --capital (quote currency the weights apply to)");
        if (o.max_position <= 0) o.max_position = o.capital;
        if (o.max_daily_turnover <= 0) o.max_daily_turnover = 2 * o.capital;
        if (o.max_loss <= 0) o.max_loss = 0.3 * o.capital;
        if (o.band < 0 || o.band > 0.5) throw std::invalid_argument("--band must be between 0 and 0.5");
    } else {
        if (o.max_position <= 0) o.max_position = 1.5 * o.exposure;
        if (o.max_daily_turnover <= 0) o.max_daily_turnover = 4 * o.exposure;
        if (o.max_loss <= 0) o.max_loss = 0.5 * o.exposure;
        if (o.exposure <= 0 || o.exposure > o.max_position)
            throw std::invalid_argument("--exposure must be positive and no larger than --max-position");
        if (o.state_path.empty()) o.state_path = "cpeed_trader_" + o.symbol + "_" + o.mode + ".state";
        if (o.journal_path.empty()) {
            o.journal_path = o.state_path;
            if (o.journal_path.size() > 6 && o.journal_path.ends_with(".state"))
                o.journal_path.resize(o.journal_path.size() - 6);
            o.journal_path += ".trades.csv";
        }
    }

    const std::string base = !o.rest_url.empty()     ? o.rest_url
                             : o.mode == "testnet"   ? "https://testnet.binance.vision"
                             : o.mode == "live"      ? "https://api.binance.com"
                                                     : "https://data-api.binance.vision";
    bn::Credentials creds;
    if (o.mode == "testnet") creds = bn::Credentials::from_env("BINANCE_TESTNET_API_KEY", "BINANCE_TESTNET_API_SECRET");
    if (o.mode == "live") creds = bn::Credentials::from_env("BINANCE_API_KEY", "BINANCE_API_SECRET");
    if (o.mode != "paper" && creds.empty())
        throw std::invalid_argument(o.mode == "live" ? "set BINANCE_API_KEY and BINANCE_API_SECRET"
                                                     : "set BINANCE_TESTNET_API_KEY and BINANCE_TESTNET_API_SECRET "
                                                       "(create them at testnet.binance.vision)");
    bn::RestClient rest(base, creds);
    if (!rest.sync_time()) throw std::runtime_error("cannot reach " + base + " (HTTP 451 means a blocked region)");

    if (o.mode == "live")
        std::printf("*** LIVE TRADING WITH REAL MONEY: %s, %s %.2f, hard cap %.2f per position, loss limit %.2f ***\n",
                    targets_mode ? o.targets_path.c_str() : o.symbol.c_str(), targets_mode ? "capital" : "exposure",
                    targets_mode ? o.capital : o.exposure, o.max_position, o.max_loss);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);
    if (targets_mode) return run_targets(o, rest);
    tr::MarketData md(rest, o.symbol);
    auto venue = make_venue(o, rest, md, o.symbol);
    return with_strategy(sp.kind, [&]<class S>() { return run<S>(o, sp, rest, *venue, md); });
} catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
}
