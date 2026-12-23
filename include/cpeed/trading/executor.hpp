#pragma once
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include "../binance/rest.hpp"
#include "../types.hpp"

// The pieces of cpeed_trader that decide and record what to trade, kept free of I/O
// (except the state file) so they can be tested on their own.
namespace cpeed::trading {

// Everything cpeed_trader must remember across restarts. Written atomically (temp file +
// rename) before and after every order, so a crash at any point leaves a consistent file.
struct State {
    std::string symbol, mode;
    std::int64_t managed_qty_e8 = 0;  // base asset this program bought and still holds
    std::int64_t cash_e8 = 0;         // quote asset flow: negative after buying
    std::int64_t fees_quote_e8 = 0;   // fees valued in the quote asset
    std::int64_t fees_other = 0;      // fills charged in a third asset (e.g. BNB), not valued
    std::uint64_t next_seq = 1;
    std::uint64_t orders_total = 0;
    std::string pending_client_id;    // order sent, outcome not yet recorded
    std::string pending_side;
    std::int64_t day = 0;             // UTC day number of the counters below
    std::int64_t day_turnover_e8 = 0;
    std::int64_t day_orders = 0;
    bool halted = false;
    std::string halt_reason;

    void halt(const std::string& why) {
        if (!halted) {
            halted = true;
            halt_reason = why;
        }
    }
};

inline bool save_state(const std::string& path, const State& s) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) return false;
        f << "version=1\nsymbol=" << s.symbol << "\nmode=" << s.mode << "\nmanaged_qty_e8=" << s.managed_qty_e8
          << "\ncash_e8=" << s.cash_e8 << "\nfees_quote_e8=" << s.fees_quote_e8 << "\nfees_other=" << s.fees_other
          << "\nnext_seq=" << s.next_seq << "\norders_total=" << s.orders_total
          << "\npending_client_id=" << s.pending_client_id << "\npending_side=" << s.pending_side
          << "\nday=" << s.day << "\nday_turnover_e8=" << s.day_turnover_e8 << "\nday_orders=" << s.day_orders
          << "\nhalted=" << (s.halted ? 1 : 0) << "\nhalt_reason=" << s.halt_reason << "\n";
        f.flush();
        if (!f) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

// Returns false if the file does not exist; throws if it exists but is damaged.
inline bool load_state(const std::string& path, State& s) {
    std::ifstream f(path);
    if (!f) return false;
    std::map<std::string, std::string> kv;
    for (std::string line; std::getline(f, line);) {
        const auto eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    if (kv["version"] != "1") throw std::runtime_error("unrecognised state file " + path);
    auto i64 = [&](const char* k) { return std::stoll(kv.at(k)); };
    try {
        s.symbol = kv.at("symbol");
        s.mode = kv.at("mode");
        s.managed_qty_e8 = i64("managed_qty_e8");
        s.cash_e8 = i64("cash_e8");
        s.fees_quote_e8 = i64("fees_quote_e8");
        s.fees_other = i64("fees_other");
        s.next_seq = static_cast<std::uint64_t>(i64("next_seq"));
        s.orders_total = static_cast<std::uint64_t>(i64("orders_total"));
        s.pending_client_id = kv.at("pending_client_id");
        s.pending_side = kv.at("pending_side");
        s.day = i64("day");
        s.day_turnover_e8 = i64("day_turnover_e8");
        s.day_orders = i64("day_orders");
        s.halted = kv.at("halted") == "1";
        s.halt_reason = kv.at("halt_reason");
    } catch (const std::exception&) {
        throw std::runtime_error("damaged state file " + path + " (refusing to guess: fix or move it)");
    }
    return true;
}

struct Limits {
    double max_position_value = 0;   // quote currency, hard cap on the position's value
    double max_daily_turnover = 0;   // quote currency traded per UTC day
    std::int64_t max_daily_orders = 0;
    double slippage_bps = 20;        // limit price this far through the touch
    double tolerance_value = 0;      // ignore differences worth less than this (fee drift)
};

struct Plan {
    bool trade = false;
    Side side = Side::Buy;
    std::int64_t qty_e8 = 0;
    std::int64_t limit_e8 = 0;
    std::string why;  // reason for trading or not
};

__extension__ using i128 = __int128;

inline std::int64_t floor_to(std::int64_t v, std::int64_t step) { return step > 0 ? v / step * step : v; }
inline std::int64_t ceil_to(std::int64_t v, std::int64_t step) { return step > 0 ? (v + step - 1) / step * step : v; }
inline double e8(std::int64_t v) { return static_cast<double>(v) / 1e8; }

// What to send to move the managed position toward `target_e8`. Spot only: the target is
// floored at zero, and a sell never exceeds what this program bought.
inline Plan plan_rebalance(std::int64_t target_e8, const State& st, const binance::BookTop& top,
                           const binance::SymbolRules& rules, const Limits& lim) {
    Plan p;
    const double mid = 0.5 * (e8(top.bid_e8) + e8(top.ask_e8));
    if (mid <= 0) return p.why = "no price", p;
    if (target_e8 < 0) target_e8 = 0;  // a spot account cannot be short
    const auto cap_e8 = static_cast<std::int64_t>(std::floor(lim.max_position_value / mid * 1e8));
    if (target_e8 > cap_e8) target_e8 = cap_e8;
    const std::int64_t diff = target_e8 - st.managed_qty_e8;
    p.side = diff > 0 ? Side::Buy : Side::Sell;
    std::int64_t qty = floor_to(diff > 0 ? diff : -diff, rules.step_e8);
    if (p.side == Side::Sell) qty = std::min(qty, floor_to(st.managed_qty_e8, rules.step_e8));
    if (qty <= 0 || qty < rules.min_qty_e8) return p.why = "at target", p;
    // Fees paid in the base asset leave the position a little under target; topping that up
    // every cycle would cost more than it is worth. Exits (target 0) are never skipped.
    if (target_e8 > 0 && e8(qty) * mid < lim.tolerance_value) return p.why = "within tolerance", p;
    if (rules.max_qty_e8 > 0) qty = std::min(qty, floor_to(rules.max_qty_e8, rules.step_e8));
    // Integer arithmetic (slippage in 1/100 bps) so the price is exact, not a float artefact.
    const auto slip = static_cast<i128>(std::llround(lim.slippage_bps * 100));
    constexpr i128 kOne = 1'000'000;
    p.limit_e8 = p.side == Side::Buy
                     ? floor_to(static_cast<std::int64_t>(top.ask_e8 * (kOne + slip) / kOne), rules.tick_e8)
                     : ceil_to(static_cast<std::int64_t>((top.bid_e8 * (kOne - slip) + kOne - 1) / kOne), rules.tick_e8);
    const double notional = e8(qty) * e8(p.limit_e8);
    if (notional < e8(rules.min_notional_e8))
        return p.why = "difference below the exchange's minimum order value", p;
    if (lim.max_daily_orders > 0 && st.day_orders >= lim.max_daily_orders)
        return p.why = "daily order limit reached", p;
    if (lim.max_daily_turnover > 0 && e8(st.day_turnover_e8) + notional > lim.max_daily_turnover)
        return p.why = "daily turnover limit reached", p;
    p.trade = true;
    p.qty_e8 = qty;
    p.why = p.side == Side::Buy ? "below target" : "above target";
    return p;
}

// Outcome of one order, already converted into changes to the managed position.
struct Execution {
    enum Kind { Filled, NotFilled, Rejected, Unknown } kind = NotFilled;
    std::int64_t base_e8 = 0;      // + bought (net of fees taken in base), - sold
    std::int64_t quote_e8 = 0;     // - spent, + received (net of fees taken in quote)
    std::int64_t fee_quote_e8 = 0;
    std::int64_t fees_other = 0;
    std::int64_t traded_quote_e8 = 0;  // gross traded value, for turnover limits
    std::string status, detail;
    std::int64_t gross_base_e8 = 0;    // filled quantity before fees (unsigned)
};

// Turns exchange fills into an Execution. Commission in the base asset reduces what we
// received; in the quote asset it reduces cash; in anything else it is counted, not valued.
inline Execution from_fills(Side side, const std::vector<binance::FillInfo>& fills, const binance::SymbolRules& r) {
    Execution e;
    for (const auto& f : fills) {
        const auto value = static_cast<std::int64_t>(std::llround(static_cast<double>(f.price_e8) * static_cast<double>(f.qty_e8) / 1e8));
        e.base_e8 += side == Side::Buy ? f.qty_e8 : -f.qty_e8;
        e.quote_e8 += side == Side::Buy ? -value : value;
        e.traded_quote_e8 += value;
        e.gross_base_e8 += f.qty_e8;
        if (f.commission_e8 == 0) continue;
        if (f.commission_asset == r.base) {
            e.base_e8 -= f.commission_e8;
            e.fee_quote_e8 += std::llround(static_cast<double>(f.commission_e8) * static_cast<double>(f.price_e8) / 1e8);
        } else if (f.commission_asset == r.quote) {
            e.quote_e8 -= f.commission_e8;
            e.fee_quote_e8 += f.commission_e8;
        } else {
            ++e.fees_other;
        }
    }
    e.kind = fills.empty() ? Execution::NotFilled : Execution::Filled;
    return e;
}

inline void apply(State& st, const Execution& e) {
    st.managed_qty_e8 += e.base_e8;
    st.cash_e8 += e.quote_e8;
    st.fees_quote_e8 += e.fee_quote_e8;
    st.fees_other += e.fees_other;
    st.day_turnover_e8 += e.traded_quote_e8;
    if (st.managed_qty_e8 < 0) st.managed_qty_e8 = 0;  // fee rounding on a full sell
}

// Mark-to-market PnL of what this program traded, in the quote currency.
inline double pnl(const State& st, double mid) { return e8(st.cash_e8) + e8(st.managed_qty_e8) * mid; }

}  // namespace cpeed::trading
