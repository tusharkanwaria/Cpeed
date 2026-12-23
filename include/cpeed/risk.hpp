#pragma once
#include "config.hpp"

namespace cpeed {

enum class RiskResult : std::uint8_t {
    Ok, Killed, OrderQty, Notional, PriceCollar, Position, SelfCross, Rate, kCount
};

struct RiskContext {
    Price mid{};
    Qty position{};
    Qty open_same_side{};
    bool has_own_opposite{false};
    Price own_opposite_price{};
    Nanos now{};
    // Per-instrument limits; 0 means use the global limit.
    Qty max_order_qty{};
    Qty max_position{};
    Price price_collar{};
};

// Every new order passes through here; there is no other path to the gateway.
// Cancels are never blocked.
class PreTradeRisk {
public:
    explicit PreTradeRisk(const RiskLimits& l) : l_(l) {}

    RiskResult check(Side side, Price price, Qty qty, const RiskContext& c) {
        if (killed_) return RiskResult::Killed;
        const Qty max_qty = c.max_order_qty ? c.max_order_qty : l_.max_order_qty;
        const Qty max_pos = c.max_position ? c.max_position : l_.max_position;
        const Price collar = c.price_collar ? c.price_collar : l_.price_collar;
        if (qty <= 0 || qty > max_qty) return RiskResult::OrderQty;
        if (price <= 0 || price > l_.max_notional / qty) return RiskResult::Notional;
        const Price away = price > c.mid ? price - c.mid : c.mid - price;
        if (away > collar) return RiskResult::PriceCollar;
        const Qty signed_pos = side == Side::Buy ? c.position : -c.position;
        if (signed_pos + c.open_same_side + qty > max_pos) return RiskResult::Position;
        if (c.has_own_opposite &&
            (side == Side::Buy ? price >= c.own_opposite_price : price <= c.own_opposite_price))
            return RiskResult::SelfCross;
        if (c.now - window_start_ >= l_.rate_window) {
            window_start_ = c.now;
            sent_ = 0;
        }
        if (sent_ >= l_.max_orders_per_window) return RiskResult::Rate;
        ++sent_;
        return RiskResult::Ok;
    }

    void kill() { killed_ = true; }
    bool killed() const { return killed_; }
    std::int64_t max_loss() const { return l_.max_loss; }

private:
    RiskLimits l_;
    Nanos window_start_{0};
    std::uint32_t sent_{0};
    bool killed_{false};
};

}  // namespace cpeed
