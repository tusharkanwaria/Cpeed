#pragma once
// Command-line pieces shared by cpeed_live and cpeed_backtest.
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#include "cpeed/analytics.hpp"
#include "cpeed/binance/setup.hpp"
#include "cpeed/paper_exchange.hpp"
#include "cpeed/strategy.hpp"

namespace cpeed::app {

struct GridParam {
    std::string name;
    std::vector<double> values;
};

struct CommonOptions {
    StrategyParams strategy{};
    std::vector<GridParam> params;     // --param name=v1,v2,...
    binance::Sizing sizing{};
    PaperConfig paper{150'000'000, true};
    CommonOptions() { strategy.half_spread = 1; }
};

inline const char* kCommonHelp =
    "strategy and execution:\n"
    "  --strategy NAME       mm (default), trend, meanrev, imbalance, breakout\n"
    "  --param NAME=V[,V..]  strategy parameter; several values = a grid (backtest)\n"
    "  --half-spread TICKS   market maker distance from fair value (default 1)\n"
    "  --requote-ticks N     reprice a working order only if off by more than N (default 1)\n"
    "  --aggress-ticks N     directional strategies cross the spread by N ticks (default 2)\n"
    "  --latency-ms MS       exchange event -> our order at the exchange (default 150, India;\n"
    "                        ~5 from AWS Tokyo)\n"
    "  --no-queue            ignore queue position (optimistic maker fills)\n"
    "sizing and risk (quote currency, e.g. USDT):\n"
    "  --quote-value V       per order (default 20)\n"
    "  --max-position V      per symbol (default 200)\n"
    "  --max-loss V          kill switch, net of fees (live default 5; backtest default off)\n"
    "  --maker-bps B         maker fee (default 10 = Binance regular; 7.5 with BNB)\n"
    "  --taker-bps B         taker fee (default 10)\n"
    "  --collar-bps N        reject orders further than N bps from mid (default 50)\n"
    "  --skew-ticks N        market maker: shift quotes N ticks per order's worth of inventory (default 1)\n";

inline void print_strategies() {
    std::puts("strategies and their --param names (defaults in brackets):");
    for (auto k : kAllStrategies)
        with_strategy(k, [&]<class S>() {
            std::printf("  %s\n", std::string(S::kName).c_str());
            for (const auto& p : S::kParams)
                std::printf("      %-10s [%g] %s\n", std::string(p.name).c_str(), p.def, std::string(p.help).c_str());
        });
}

// Returns true if `arg` was one of the common options. value() returns the next argv.
template <class Value>
bool parse_common(const std::string& arg, Value&& value, CommonOptions& o) {
    if (arg == "--strategy") {
        const std::string v = value();
        if (!parse_strategy(v, o.strategy.kind)) throw std::invalid_argument("unknown strategy " + v);
    } else if (arg == "--param") {
        const std::string v = value();
        const auto eq = v.find('=');
        if (eq == std::string::npos) throw std::invalid_argument("--param needs NAME=VALUE");
        GridParam g{v.substr(0, eq), {}};
        for (std::size_t s = eq + 1; s <= v.size();) {
            auto e = v.find(',', s);
            if (e == std::string::npos) e = v.size();
            g.values.push_back(std::stod(v.substr(s, e - s)));
            s = e + 1;
        }
        o.params.push_back(std::move(g));
    } else if (arg == "--half-spread") o.strategy.half_spread = std::stoll(value());
    else if (arg == "--requote-ticks") o.strategy.requote_threshold = std::stoll(value());
    else if (arg == "--aggress-ticks") o.strategy.aggress_ticks = std::stoll(value());
    else if (arg == "--latency-ms") o.paper.latency = static_cast<Nanos>(std::stod(value()) * 1e6);
    else if (arg == "--no-queue") o.paper.queue_model = false;
    else if (arg == "--quote-value") o.sizing.quote_value = std::stod(value());
    else if (arg == "--max-position") o.sizing.max_position_value = std::stod(value());
    else if (arg == "--max-loss") o.sizing.max_loss = std::stod(value());
    else if (arg == "--maker-bps") o.sizing.maker_fee_bps = std::stod(value());
    else if (arg == "--taker-bps") o.sizing.taker_fee_bps = std::stod(value());
    else if (arg == "--collar-bps") o.sizing.collar_bps = std::stod(value());
    else if (arg == "--skew-ticks") o.sizing.skew_ticks = std::stod(value());
    else return false;
    return true;
}

// Applies the first value of every --param (for single runs). Throws on unknown names.
inline StrategyParams first_params(const CommonOptions& o) {
    StrategyParams sp = o.strategy;
    for (const auto& g : o.params)
        if (!set_param(sp, g.name, g.values.at(0)))
            throw std::invalid_argument("strategy has no parameter '" + g.name + "' (see --help)");
    return sp;
}

inline void print_perf(const PerfSummary& s, const std::string& ccy, double capital = 0) {
    std::printf("performance (net of fees):\n");
    std::printf("  pnl %+.4f %s   fees %.4f %s   volume %.2f %s   duration %.0fs\n", s.pnl, ccy.c_str(), s.fees,
                ccy.c_str(), s.volume, ccy.c_str(), s.duration_s);
    std::printf("  sharpe %.2f (annualised%s)   max drawdown %.4f %s   fills %llu (maker %llu, taker %llu)\n", s.sharpe,
                s.duration_s < 86400 ? "; under a day of data: not meaningful" : "", s.max_drawdown, ccy.c_str(),
                (unsigned long long)s.fills, (unsigned long long)s.maker_fills, (unsigned long long)s.taker_fills);
    if (capital > 0)
        std::printf("  return %+.1f%% on %.0f %s capital (always long, same exposure: %+.1f%%), max drawdown %.1f%%\n",
                    100 * s.pnl / capital, capital, ccy.c_str(), 100 * s.buy_hold / capital,
                    100 * s.max_drawdown / capital);
    if (s.days >= 2)
        std::printf("  daily: sharpe %.2f   t-stat %.2f   positive days %.0f%%   (%llu days)   always long: pnl %+.4f %s, sharpe %.2f\n",
                    s.daily_sharpe, s.t_stat, 100 * s.positive_days, (unsigned long long)s.days, s.buy_hold,
                    ccy.c_str(), s.buy_hold_daily_sharpe);
    std::printf("  markouts (mid move after our fills, + = in our favour):");
    for (std::size_t h = 0; h < PerfSummary::kHorizons; ++h)
        std::printf("  %gs %+.2f bps (n=%llu)", PerfSummary::kHorizonSec[h], s.markout_bps[h],
                    (unsigned long long)s.markout_n[h]);
    std::printf("\n");
}

}  // namespace cpeed::app
