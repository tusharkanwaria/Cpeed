#pragma once
#include <array>
#include <limits>
#include "types.hpp"

namespace cpeed {

struct RiskLimits {
    Qty max_order_qty = 100;
    Qty max_position = 500;            // per instrument, including open orders
    Price price_collar = 50;           // max ticks away from mid
    std::int64_t max_notional = 2'000'000;   // price ticks * qty, per order
    std::uint32_t max_orders_per_window = 20'000;
    Nanos rate_window = 1'000'000'000;
    std::int64_t max_loss = 1'000'000;       // PnL units (net of fees); breaching trips the kill switch
};

enum class StrategyKind : std::uint8_t { MarketMaker, Trend, MeanReversion, Imbalance, Breakout, kCount };

inline constexpr std::size_t kMaxStrategyParams = 12;
inline constexpr double kParamDefault = std::numeric_limits<double>::quiet_NaN();

struct StrategyParams {
    Price half_spread = 2;        // market maker: ticks either side of fair value
    Qty quote_size = 10;          // base order size (all strategies)
    Qty skew_per = 20;            // market maker: shift quotes one tick per this much inventory
    Price requote_threshold = 1;  // leave a working order alone if within this
    Price aggress_ticks = 2;      // directional strategies: limit this far through the touch
    StrategyKind kind = StrategyKind::MarketMaker;
    // Strategy-specific parameters, by position in the strategy's kParams table.
    // NaN means "use the table's default".
    std::array<double, kMaxStrategyParams> extra = [] {
        std::array<double, kMaxStrategyParams> a{};
        a.fill(kParamDefault);
        return a;
    }();
};

// Per-instrument settings. A zero size/limit field means "use the global value".
struct InstrumentConfig {
    Qty quote_size = 0;
    Qty skew_per = 0;
    Qty max_order_qty = 0;
    Qty max_position = 0;
    Price price_collar = 0;
    std::int64_t unit_value = 1;  // PnL units per (price tick * quantity unit)
    double maker_fee_bps = 0;     // charged on notional; negative = rebate
    double taker_fee_bps = 0;
    // Value of one quote_size at the reference price, in ticks * lots. When set, the
    // directional strategies size by value at the current price, so a position keeps
    // the same value as the price moves over months.
    double quote_notional = 0;
};

struct EngineConfig {
    InstrumentId instruments = 4;
    RiskLimits risk{};
    StrategyParams strategy{};
    std::array<InstrumentConfig, kMaxInstruments> per_instrument{};
    // The strategy may only trade in [trade_from, trade_until) of event time (0 = open).
    // Outside the window the engine still builds books and warms the strategy up.
    Nanos trade_from = 0;
    Nanos trade_until = 0;
};

}  // namespace cpeed
