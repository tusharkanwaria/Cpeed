#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <string_view>
#include "config.hpp"
#include "order_book.hpp"

// Strategies decide what orders they want working; the engine's OMS turns that into
// new/cancel requests, and pre-trade risk checks every new order. A strategy never
// sends orders and never tracks order state itself.
//
// A strategy is any class with:
//   static constexpr std::string_view kName;
//   static constexpr std::array<ParamSpec, N> kParams;     // its tunable parameters
//   explicit S(const EngineConfig&);
//   void on_book(const BookView&);                          // book changed (whole update applied)
//   bool on_trade(InstrumentId, Price, Qty, Side aggressor, Nanos);  // true = re-evaluate quotes
//   QuotePair quote(const BookView&) const;                 // orders it wants working now
//
// The engine is a template over the strategy (static dispatch: no virtual calls on the
// hot path); apps pick one at run time with with_strategy().
namespace cpeed {

struct Quote {
    bool active{false};
    Price price{};
    Qty qty{};
};
struct QuotePair {
    Quote side[2];
};

struct ParamSpec {
    std::string_view name;
    double def;
    std::string_view help;
};

// Everything a strategy may look at for one instrument.
struct BookView {
    const OrderBook& book;
    InstrumentId instrument;
    Nanos now;
    Qty position;
    Quote own[2];  // our orders as they appear in the public book (L3 feeds only)
    const InstrumentConfig& ic;
    const StrategyParams& sp;

    // Best bid/ask excluding our own resting quantity. False if either side is empty
    // or the book is crossed.
    bool top(Price& bid, Qty& bq, Price& ask, Qty& aq) const {
        return book.best_excluding(Side::Buy, own[0].price, own[0].qty, bid, bq) &&
               book.best_excluding(Side::Sell, own[1].price, own[1].qty, ask, aq) && bid < ask;
    }
};

namespace detail {
template <class S>
double param(const StrategyParams& sp, std::size_t k) {
    static_assert(S::kParams.size() <= kMaxStrategyParams, "raise kMaxStrategyParams");
    const double v = sp.extra[k];
    return std::isnan(v) ? S::kParams[k].def : v;
}

// Exponential moving average with a time constant, robust to irregular sampling.
struct TimeEma {
    double value = 0;
    bool ready = false;
    void update(double x, double dt_s, double tau_s) {
        if (!ready) {
            value = x;
            ready = true;
            return;
        }
        const double a = 1.0 - std::exp(-std::max(dt_s, 0.0) / tau_s);
        value += a * (x - value);
    }
};

// Position size for `units` order sizes: by value at the current mid if the instrument
// has a quote_notional, else by quantity.
inline Qty size_for(const BookView& v, double units, double mid) {
    if (v.ic.quote_notional > 0 && mid > 0) return std::max<Qty>(1, std::llround(units * v.ic.quote_notional / mid));
    return static_cast<Qty>(units) * v.ic.quote_size;
}

// Orders that move the position toward `target`: one side only, size capped at
// 5 x quote_size per order. Passive joins the touch; aggressive crosses by
// aggress_ticks (marketable limit, so slippage is bounded).
inline QuotePair toward(const BookView& v, Qty target, bool passive) {
    QuotePair q{};
    Price bid, ask;
    Qty bq, aq;
    if (!v.top(bid, bq, ask, aq)) return q;
    Qty diff = target - v.position;
    // Value-based sizing re-sizes the target as the price moves; ignore drifts under a
    // tenth of an order so the strategy does not churn fees chasing them.
    if (target != 0 && diff != 0 && (target > 0) == (v.position > 0) &&
        std::abs(diff) * 10 < std::max<Qty>(1, size_for(v, 1, 0.5 * static_cast<double>(bid + ask))))
        diff = 0;
    Qty cap = size_for(v, 5, 0.5 * static_cast<double>(bid + ask));
    if (v.ic.max_order_qty > 0) cap = std::min(cap, v.ic.max_order_qty);  // larger moves take several orders
    if (diff > 0) q.side[0] = {true, passive ? bid : ask + v.sp.aggress_ticks, std::min(diff, cap)};
    if (diff < 0) q.side[1] = {true, passive ? ask : bid - v.sp.aggress_ticks, std::min(-diff, cap)};
    return q;
}

inline double seconds(Nanos a, Nanos b) { return static_cast<double>(a - b) / 1e9; }
}  // namespace detail

// ---- 1. Market maker -------------------------------------------------------------
// Quotes both sides around the microprice, skewed against inventory. Earns the spread
// if fills are not adversely selected and the spread beats the fees.
class MarketMaker {
public:
    static constexpr std::string_view kName = "mm";
    static constexpr std::array<ParamSpec, 1> kParams{{
        {"edge_bps", 0, "minimum distance of each quote from fair value, in bps (0 = half_spread only)"},
    }};

    explicit MarketMaker(const EngineConfig& cfg)
        : p_(cfg.strategy), edge_bps_(detail::param<MarketMaker>(cfg.strategy, 0)) {}

    void on_book(const BookView&) {}
    bool on_trade(InstrumentId, Price, Qty, Side, Nanos) { return false; }

    QuotePair quote(const BookView& v) const {
        QuotePair q{};
        Price bid, ask;
        Qty bq, aq;
        if (!v.top(bid, bq, ask, aq)) return q;
        const double micro = (static_cast<double>(bid) * static_cast<double>(aq) +
                              static_cast<double>(ask) * static_cast<double>(bq)) /
                             static_cast<double>(bq + aq);
        const double fair = micro - static_cast<double>(v.position) / static_cast<double>(v.ic.skew_per);
        Price half = p_.half_spread;
        if (edge_bps_ > 0) half = std::max<Price>(half, static_cast<Price>(std::ceil(fair * edge_bps_ / 1e4)) + 1);
        Price bid_px = static_cast<Price>(std::floor(fair)) - half + 1;
        Price ask_px = static_cast<Price>(std::ceil(fair)) + half - 1;
        if (bid_px >= ask_px) {  // whole-tick fair with half_spread 1: lean toward reducing inventory
            if (v.position > 0) bid_px = ask_px - 1;
            else ask_px = bid_px + 1;
        }
        q.side[0] = {true, bid_px, v.ic.quote_size};
        q.side[1] = {true, ask_px, v.ic.quote_size};
        return q;
    }

private:
    StrategyParams p_;
    double edge_bps_;
};

// ---- 2. Trend following ----------------------------------------------------------
// Fast/slow EMA crossover on the mid price. Long when the fast average is above the
// slow one by entry_bps, short when below; flat when the gap shrinks under exit_bps.
// Optional volatility targeting: size scaled by vol_target / realised volatility (EWMA
// of hourly log returns), capped at vol_cap times the fixed size.
class TrendFollower {
public:
    static constexpr std::string_view kName = "trend";
    static constexpr std::array<ParamSpec, 10> kParams{{
        {"fast_s", 60, "fast EMA time constant, seconds"},
        {"slow_s", 600, "slow EMA time constant, seconds"},
        {"entry_bps", 5, "enter when |fast - slow| exceeds this, bps of price"},
        {"exit_bps", 1, "go flat when |fast - slow| falls below this"},
        {"units", 5, "position size, in multiples of quote_size"},
        {"passive", 0, "1 = join the touch instead of crossing the spread"},
        {"long_only", 0, "1 = never short: flat instead (spot accounts cannot short)"},
        {"vol_target", 0, "annualised volatility the position is sized for (0.5 = 50%); 0 = fixed size"},
        {"vol_s", 2592000, "time constant of the volatility estimate, seconds"},
        {"vol_cap", 1, "volatility sizing never exceeds this multiple of the fixed size"},
    }};

    explicit TrendFollower(const EngineConfig& cfg) {
        for (std::size_t k = 0; k < kParams.size(); ++k) p_[k] = detail::param<TrendFollower>(cfg.strategy, k);
    }

    void on_book(const BookView& v) {
        State& s = st_[v.instrument];
        Price bid, ask;
        Qty bq, aq;
        if (!v.top(bid, bq, ask, aq)) return;
        const double mid = 0.5 * static_cast<double>(bid + ask);
        if (!s.fast.ready) s.start = v.now;
        const double dt = s.fast.ready ? detail::seconds(v.now, s.last) : 0;
        s.fast.update(mid, dt, p_[0]);
        s.slow.update(mid, dt, p_[1]);
        s.last = v.now;
        if (p_[7] > 0) update_vol(s, v.now, mid);
        if (detail::seconds(v.now, s.start) < p_[1]) return;  // warm-up: one slow time constant
        const double gap_bps = (s.fast.value - s.slow.value) / s.slow.value * 1e4;
        double units = p_[4];
        if (p_[7] > 0) {
            if (s.var.value <= 0) return;  // no volatility estimate yet
            const double vol = std::sqrt(s.var.value * kSecondsPerYear);
            units *= std::min(p_[9], p_[7] / vol);
        }
        const Qty size = detail::size_for(v, units, mid);
        if (gap_bps > p_[2]) s.target = size;
        else if (gap_bps < -p_[2]) s.target = p_[6] != 0 ? 0 : -size;
        else if (std::abs(gap_bps) < p_[3]) s.target = 0;
    }
    bool on_trade(InstrumentId, Price, Qty, Side, Nanos) { return false; }
    QuotePair quote(const BookView& v) const { return detail::toward(v, st_[v.instrument].target, p_[5] != 0); }

private:
    static constexpr double kSecondsPerYear = 365.0 * 86400.0;
    static constexpr double kVolSampleS = 3600.0;  // returns over at least an hour: less microstructure noise

    struct State {
        detail::TimeEma fast, slow;
        detail::TimeEma var;  // variance per second of log returns
        Nanos last{}, start{}, vol_last{};
        double vol_px = 0;
        Qty target{};
    };

    void update_vol(State& s, Nanos now, double mid) {
        if (s.vol_px <= 0) {
            s.vol_px = mid;
            s.vol_last = now;
            return;
        }
        const double dt = detail::seconds(now, s.vol_last);
        if (dt < kVolSampleS) return;
        const double r = std::log(mid / s.vol_px);
        s.var.update(r * r / dt, dt, p_[8]);
        s.vol_px = mid;
        s.vol_last = now;
    }

    std::array<double, kParams.size()> p_{};
    std::array<State, kMaxInstruments> st_{};
};

// ---- 3. Mean reversion -----------------------------------------------------------
// Z-score of the mid against its own exponentially weighted mean and variance. Short
// when stretched up by entry_z standard deviations, long when stretched down, flat
// once back within exit_z.
class MeanReversion {
public:
    static constexpr std::string_view kName = "meanrev";
    static constexpr std::array<ParamSpec, 5> kParams{{
        {"tau_s", 300, "time constant of the mean and variance, seconds"},
        {"entry_z", 2, "enter beyond this many standard deviations"},
        {"exit_z", 0.5, "go flat inside this many standard deviations"},
        {"units", 5, "position size, in multiples of quote_size"},
        {"passive", 0, "1 = join the touch instead of crossing the spread"},
    }};

    explicit MeanReversion(const EngineConfig& cfg) {
        for (std::size_t k = 0; k < kParams.size(); ++k) p_[k] = detail::param<MeanReversion>(cfg.strategy, k);
    }

    void on_book(const BookView& v) {
        State& s = st_[v.instrument];
        Price bid, ask;
        Qty bq, aq;
        if (!v.top(bid, bq, ask, aq)) return;
        const double mid = 0.5 * static_cast<double>(bid + ask);
        if (!s.mean.ready) s.start = v.now;
        const double dt = s.mean.ready ? detail::seconds(v.now, s.last) : 0;
        const double dev = s.mean.ready ? mid - s.mean.value : 0;
        s.var.update(dev * dev, dt, p_[0]);
        s.mean.update(mid, dt, p_[0]);
        s.last = v.now;
        if (detail::seconds(v.now, s.start) < 2 * p_[0] || s.var.value <= 0) return;  // warm-up
        const double z = (mid - s.mean.value) / std::sqrt(s.var.value);
        const Qty size = detail::size_for(v, p_[3], mid);
        if (z > p_[1]) s.target = -size;
        else if (z < -p_[1]) s.target = size;
        else if (std::abs(z) < p_[2]) s.target = 0;
    }
    bool on_trade(InstrumentId, Price, Qty, Side, Nanos) { return false; }
    QuotePair quote(const BookView& v) const { return detail::toward(v, st_[v.instrument].target, p_[4] != 0); }

private:
    struct State {
        detail::TimeEma mean, var;
        Nanos last{}, start{};
        Qty target{};
    };
    std::array<double, kParams.size()> p_{};
    std::array<State, kMaxInstruments> st_{};
};

// ---- 4. Order book imbalance -----------------------------------------------------
// Short-horizon signal: when resting size at the best bid dwarfs the best ask, the next
// move tends to be up (and the reverse). Smoothed top-of-book imbalance in [-1, 1].
// The classic HFT signal; whether it survives fees and latency is exactly what the
// backtester is for.
class ImbalanceTrader {
public:
    static constexpr std::string_view kName = "imbalance";
    static constexpr std::array<ParamSpec, 5> kParams{{
        {"tau_s", 1, "smoothing time constant, seconds"},
        {"entry", 0.6, "enter when |imbalance| exceeds this"},
        {"exit", 0.2, "go flat when |imbalance| falls below this"},
        {"units", 2, "position size, in multiples of quote_size"},
        {"passive", 0, "1 = join the touch instead of crossing the spread"},
    }};

    explicit ImbalanceTrader(const EngineConfig& cfg) {
        for (std::size_t k = 0; k < kParams.size(); ++k) p_[k] = detail::param<ImbalanceTrader>(cfg.strategy, k);
    }

    void on_book(const BookView& v) {
        State& s = st_[v.instrument];
        Price bid, ask;
        Qty bq, aq;
        if (!v.top(bid, bq, ask, aq)) return;
        const double imb = static_cast<double>(bq - aq) / static_cast<double>(bq + aq);
        const double dt = s.imb.ready ? detail::seconds(v.now, s.last) : 0;
        s.imb.update(imb, dt, p_[0]);
        s.last = v.now;
        const Qty size = detail::size_for(v, p_[3], 0.5 * static_cast<double>(bid + ask));
        if (s.imb.value > p_[1]) s.target = size;
        else if (s.imb.value < -p_[1]) s.target = -size;
        else if (std::abs(s.imb.value) < p_[2]) s.target = 0;
    }
    bool on_trade(InstrumentId, Price, Qty, Side, Nanos) { return false; }
    QuotePair quote(const BookView& v) const { return detail::toward(v, st_[v.instrument].target, p_[4] != 0); }

private:
    struct State {
        detail::TimeEma imb;
        Nanos last{};
        Qty target{};
    };
    std::array<double, kParams.size()> p_{};
    std::array<State, kMaxInstruments> st_{};
};

// ---- 5. Channel breakout -----------------------------------------------------------
// Donchian breakout, the classic trend rule: go long when the price exceeds its highest
// level of the last lookback_s, short below the lowest; exit when it falls back through
// the shorter exit_s channel on the other side.
class Breakout {
public:
    static constexpr std::string_view kName = "breakout";
    static constexpr std::array<ParamSpec, 4> kParams{{
        {"lookback_s", 86400, "entry channel length, seconds"},
        {"exit_s", 43200, "exit channel length, seconds"},
        {"units", 5, "position size, in multiples of quote_size"},
        {"passive", 0, "1 = join the touch instead of crossing the spread"},
    }};

    explicit Breakout(const EngineConfig& cfg) {
        for (std::size_t k = 0; k < kParams.size(); ++k) p_[k] = detail::param<Breakout>(cfg.strategy, k);
    }

    void on_book(const BookView& v) {
        State& s = st_[v.instrument];
        Price bid, ask;
        Qty bq, aq;
        if (!v.top(bid, bq, ask, aq)) return;
        const double mid = 0.5 * static_cast<double>(bid + ask);
        if (!s.started) {
            s.started = true;
            s.start = v.now;
        }
        const Nanos entry_w = static_cast<Nanos>(p_[0] * 1e9), exit_w = static_cast<Nanos>(p_[1] * 1e9);
        if (v.now - s.start >= entry_w && !s.hi.empty()) {
            const Qty size = detail::size_for(v, p_[2], mid);
            if (mid > s.hi.front().p) s.target = size;
            else if (mid < s.lo.front().p) s.target = -size;
            else if (s.target > 0 && !s.xlo.empty() && mid < s.xlo.front().p) s.target = 0;
            else if (s.target < 0 && !s.xhi.empty() && mid > s.xhi.front().p) s.target = 0;
        }
        if (v.now - s.last_push < 1'000'000'000 && !s.hi.empty()) return;  // sample at most once a second
        s.last_push = v.now;
        push(s.hi, mid, v.now, entry_w, true);
        push(s.lo, mid, v.now, entry_w, false);
        push(s.xhi, mid, v.now, exit_w, true);
        push(s.xlo, mid, v.now, exit_w, false);
    }
    bool on_trade(InstrumentId, Price, Qty, Side, Nanos) { return false; }
    QuotePair quote(const BookView& v) const { return detail::toward(v, st_[v.instrument].target, p_[3] != 0); }

private:
    struct Point {
        Nanos t;
        double p;
    };
    // Monotonic deque: front is the max (or min) of the last `window`.
    static void push(std::deque<Point>& d, double p, Nanos t, Nanos window, bool max) {
        while (!d.empty() && (max ? d.back().p <= p : d.back().p >= p)) d.pop_back();
        d.push_back({t, p});
        while (t - d.front().t > window) d.pop_front();
    }
    struct State {
        std::deque<Point> hi, lo, xhi, xlo;
        Nanos start{}, last_push{};
        bool started{false};
        Qty target{};
    };
    std::array<double, kParams.size()> p_{};
    std::array<State, kMaxInstruments> st_{};
};

// ---- registry --------------------------------------------------------------------

inline constexpr StrategyKind kAllStrategies[] = {StrategyKind::MarketMaker, StrategyKind::Trend,
                                                  StrategyKind::MeanReversion, StrategyKind::Imbalance,
                                                  StrategyKind::Breakout};

// Calls f.template operator()<S>() with the strategy type chosen at run time.
template <class F>
decltype(auto) with_strategy(StrategyKind k, F&& f) {
    switch (k) {
        case StrategyKind::Trend: return f.template operator()<TrendFollower>();
        case StrategyKind::MeanReversion: return f.template operator()<MeanReversion>();
        case StrategyKind::Imbalance: return f.template operator()<ImbalanceTrader>();
        case StrategyKind::Breakout: return f.template operator()<Breakout>();
        default: return f.template operator()<MarketMaker>();
    }
}

inline bool parse_strategy(std::string_view name, StrategyKind& out) {
    for (auto k : kAllStrategies) {
        const bool match = with_strategy(k, [&]<class S>() { return S::kName == name; });
        if (match) {
            out = k;
            return true;
        }
    }
    return false;
}

// Sets a named strategy parameter. Names: the strategy's kParams, plus the common
// half_spread, requote and aggress_ticks.
inline bool set_param(StrategyParams& sp, std::string_view name, double value) {
    if (name == "half_spread") return sp.half_spread = static_cast<Price>(value), true;
    if (name == "requote") return sp.requote_threshold = static_cast<Price>(value), true;
    if (name == "aggress_ticks") return sp.aggress_ticks = static_cast<Price>(value), true;
    return with_strategy(sp.kind, [&]<class S>() {
        for (std::size_t k = 0; k < S::kParams.size(); ++k)
            if (S::kParams[k].name == name) {
                sp.extra[k] = value;
                return true;
            }
        return false;
    });
}

}  // namespace cpeed
