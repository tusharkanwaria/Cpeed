#pragma once
#include <array>
#include <cmath>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>
#include "types.hpp"

namespace cpeed {

struct PerfSummary {
    double pnl{}, fees{}, volume{};   // in currency (PnL units * unit)
    double sharpe{};                  // annualised, from PnL changes per sample interval
    double max_drawdown{};            // largest peak-to-trough fall of the equity curve
    double duration_s{};
    // From daily PnL changes (needs at least a few weeks of data to mean anything).
    double daily_sharpe{};  // annualised with sqrt(365): crypto trades every day
    double t_stat{};        // mean daily PnL / its standard error
    double positive_days{}; // share of days with positive PnL
    std::uint64_t days{};
    // Benchmark: always long `buy_hold_notional` of instrument 0, held at that constant
    // value (rebalanced at every sample), i.e. the same exposure rule as the strategies.
    double buy_hold{};
    double buy_hold_daily_sharpe{};
    std::uint64_t fills{}, maker_fills{}, taker_fills{}, samples{};
    static constexpr std::size_t kHorizons = 3;
    static constexpr std::array<double, kHorizons> kHorizonSec{1, 10, 60};
    std::array<double, kHorizons> markout_bps{};  // qty-weighted, + = price moved in our favour
    std::array<std::uint64_t, kHorizons> markout_n{};
};

// Measures a strategy from the outside: samples the equity curve on a fixed clock and
// tracks "markouts", i.e. where the mid price went 1s / 10s / 60s after each of our
// fills. Persistently negative markouts mean adverse selection: we mostly get filled
// right before the price moves against us.
class PerformanceTracker {
public:
    explicit PerformanceTracker(double unit = 1, Nanos interval = 1'000'000'000, Nanos from = 0, Nanos until = 0)
        : unit_(unit), interval_(interval), from_(from), until_(until) {}

    // Notional (in currency) used for the buy-and-hold comparison.
    void set_buy_hold_notional(double v) { buy_hold_notional_ = v; }

    // Call before applying events stamped t, with the PnL as it stands (in PnL units):
    // every sample point up to t takes that value, so no sample sees a later event.
    void on_time(Nanos t, std::int64_t pnl_units) {
        if (t < from_ || (until_ && t >= until_)) {
            if (until_ && t >= until_ && !closed_ && started_) {  // record the value at the end of the window
                sample(pnl_units);
                closed_ = true;
            }
            return;
        }
        if (!started_) {
            started_ = true;
            // Samples sit on multiples of the interval (whole hours, UTC midnights...), so
            // series from different instruments line up by calendar time.
            next_ = (t + interval_ - 1) / interval_ * interval_;
            start_ = next_;
        }
        last_t_ = t;
        while (t >= next_) {
            sample(pnl_units);
            next_ += interval_;
        }
    }

    // Time of the first equity sample (0 if none yet).
    Nanos first_sample_time() const { return started_ ? start_ : 0; }

    void on_fill(InstrumentId i, Side s, Price price, Qty qty, Nanos t) {
        if (t < from_ || (until_ && t >= until_) || i >= kMaxInstruments || price <= 0) return;
        for (std::size_t h = 0; h < PerfSummary::kHorizons; ++h)
            pending_[h][i].push_back({t + static_cast<Nanos>(PerfSummary::kHorizonSec[h] * 1e9), price, qty, s});
    }

    void on_mid(InstrumentId i, double mid, Nanos t) {
        if (i >= kMaxInstruments || mid <= 0) return;
        if (i == 0 && t >= from_ && (until_ == 0 || t < until_)) last_mid_ = mid;
        for (std::size_t h = 0; h < PerfSummary::kHorizons; ++h) {
            auto& q = pending_[h][i];
            while (!q.empty() && q.front().due <= t) {
                const auto& f = q.front();
                const double move = (mid - static_cast<double>(f.price)) /
                                    static_cast<double>(f.price) * 1e4;
                const double w = static_cast<double>(f.qty);
                mk_sum_[h] += (f.side == Side::Buy ? move : -move) * w;
                mk_w_[h] += w;
                ++mk_n_[h];
                q.pop_front();
            }
        }
    }

    // Fill counts, fees and volume come from the engine (they are exact there). If the
    // window has an end, PnL is the equity at that end, not after it.
    PerfSummary summary(double final_pnl, double fees, double volume, std::uint64_t fills, std::uint64_t maker,
                        std::uint64_t taker) const {
        PerfSummary s;
        s.pnl = closed_ && !equity_.empty() ? equity_.back() : final_pnl;
        s.fees = fees;
        s.volume = volume;
        s.fills = fills;
        s.maker_fills = maker;
        s.taker_fills = taker;
        s.samples = equity_.size();
        s.duration_s = started_ ? static_cast<double>(last_t_ - start_) / 1e9 : 0;
        if (equity_.size() > 2) {
            double mean = 0, m2 = 0;
            std::size_t n = 0;
            double peak = equity_[0];
            for (std::size_t k = 1; k < equity_.size(); ++k) {
                const double d = equity_[k] - equity_[k - 1];
                ++n;
                const double delta = d - mean;
                mean += delta / static_cast<double>(n);
                m2 += delta * (d - mean);
                peak = std::max(peak, equity_[k]);
                s.max_drawdown = std::max(s.max_drawdown, peak - equity_[k]);
            }
            const double sd = std::sqrt(m2 / static_cast<double>(n - 1));
            const double per_year = 365.0 * 86400.0 / (static_cast<double>(interval_) / 1e9);
            s.sharpe = sd > 0 ? mean / sd * std::sqrt(per_year) : 0;
        }
        // Daily statistics from the equity curve.
        const std::size_t per_day = static_cast<std::size_t>(86400e9 / static_cast<double>(interval_));
        if (per_day > 0 && equity_.size() > 2 * per_day) {
            std::vector<double> daily;
            for (std::size_t k = per_day; k < equity_.size(); k += per_day) daily.push_back(equity_[k] - equity_[k - per_day]);
            double mean = 0, m2 = 0, pos = 0;
            for (std::size_t k = 0; k < daily.size(); ++k) {
                const double delta = daily[k] - mean;
                mean += delta / static_cast<double>(k + 1);
                m2 += delta * (daily[k] - mean);
                pos += daily[k] > 0;
            }
            s.days = daily.size();
            const double sd = daily.size() > 1 ? std::sqrt(m2 / static_cast<double>(daily.size() - 1)) : 0;
            if (sd > 0) {
                s.daily_sharpe = mean / sd * std::sqrt(365.0);
                s.t_stat = mean / sd * std::sqrt(static_cast<double>(daily.size()));
            }
            s.positive_days = pos / static_cast<double>(daily.size());
        }
        if (!bh_equity_.empty()) {
            s.buy_hold = bh_equity_.back();
            if (per_day > 0 && bh_equity_.size() > 2 * per_day) {
                double mean = 0, m2 = 0;
                std::size_t n = 0;
                for (std::size_t k = per_day; k < bh_equity_.size(); k += per_day) {
                    const double d = bh_equity_[k] - bh_equity_[k - per_day];
                    ++n;
                    const double delta = d - mean;
                    mean += delta / static_cast<double>(n);
                    m2 += delta * (d - mean);
                }
                const double sd = n > 1 ? std::sqrt(m2 / static_cast<double>(n - 1)) : 0;
                if (sd > 0) s.buy_hold_daily_sharpe = mean / sd * std::sqrt(365.0);
            }
        }
        for (std::size_t h = 0; h < PerfSummary::kHorizons; ++h) {
            s.markout_n[h] = mk_n_[h];
            s.markout_bps[h] = mk_w_[h] > 0 ? mk_sum_[h] / mk_w_[h] : 0;
        }
        return s;
    }

    const std::vector<double>& equity() const { return equity_; }
    const std::vector<double>& buy_hold_equity() const { return bh_equity_; }
    Nanos interval() const { return interval_; }

    bool write_equity_csv(const std::string& path) const {
        std::FILE* f = std::fopen(path.c_str(), "w");
        if (!f) return false;
        std::fprintf(f, "seconds,pnl\n");
        const double step = static_cast<double>(interval_) / 1e9;
        for (std::size_t k = 0; k < equity_.size(); ++k) std::fprintf(f, "%.3f,%.8f\n", k * step, equity_[k]);
        return std::fclose(f) == 0;
    }

private:
    struct PendingFill {
        Nanos due;
        Price price;
        Qty qty;
        Side side;
    };
    double unit_;
    Nanos interval_, from_, until_;
    bool started_{false}, closed_{false};
    Nanos start_{}, next_{}, last_t_{};
    void sample(std::int64_t pnl_units) {
        equity_.push_back(pnl_units * unit_);
        double bh = bh_equity_.empty() ? 0 : bh_equity_.back();
        if (bh_prev_mid_ > 0 && last_mid_ > 0) bh += buy_hold_notional_ * (last_mid_ / bh_prev_mid_ - 1);
        bh_equity_.push_back(bh);
        if (last_mid_ > 0) bh_prev_mid_ = last_mid_;
    }

    std::vector<double> equity_, bh_equity_;
    double buy_hold_notional_{0}, last_mid_{0}, bh_prev_mid_{0};
    std::array<std::array<std::deque<PendingFill>, kMaxInstruments>, PerfSummary::kHorizons> pending_{};
    std::array<double, PerfSummary::kHorizons> mk_sum_{}, mk_w_{};
    std::array<std::uint64_t, PerfSummary::kHorizons> mk_n_{};
};

}  // namespace cpeed
