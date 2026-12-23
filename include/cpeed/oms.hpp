#pragma once
#include <array>
#include "types.hpp"

namespace cpeed {

enum class OrderState : std::uint8_t { Idle, PendingNew, Live, PendingCancel };

struct Order {
    OrderId cl_id{};
    OrderId exch_id{};   // from the ack; identifies our order in the public feed
    Price price{};
    Qty open{};
    OrderState state{OrderState::Idle};
};

// Owns order state and positions. One working order per instrument and side.
// An order is only gone when the exchange says so.
class OrderManager {
public:
    const Order& order(InstrumentId i, Side s) const { return orders_[i][index(s)]; }
    Qty position(InstrumentId i) const { return position_[i]; }
    std::int64_t cash(InstrumentId i) const { return cash_[i]; }

    // client order id encodes the slot: (counter << 8) | (instrument << 1) | side
    OrderId open(InstrumentId i, Side s, Price price, Qty qty) {
        const OrderId id = (++counter_ << 8) | (static_cast<OrderId>(i) << 1) | index(s);
        orders_[i][index(s)] = {id, 0, price, qty, OrderState::PendingNew};
        return id;
    }

    void cancel_sent(InstrumentId i, Side s) { orders_[i][index(s)].state = OrderState::PendingCancel; }

    // Returns false for reports that do not match a working order.
    bool apply(const InputEvent& e) {
        const auto i = static_cast<InstrumentId>((e.id >> 1) & 0x7F);
        if (i >= kMaxInstruments) return false;
        Order& o = orders_[i][e.id & 1];
        if (o.cl_id != e.id || o.state == OrderState::Idle) return false;
        const Side side = static_cast<Side>(e.id & 1);
        switch (e.type) {
            case EventType::Ack:
                o.exch_id = e.seq;
                if (o.state == OrderState::PendingNew) o.state = OrderState::Live;
                break;
            case EventType::Fill: {
                const Qty signed_qty = side == Side::Buy ? e.qty : -e.qty;
                position_[i] += signed_qty;
                cash_[i] -= signed_qty * e.price;
                o.open = e.leaves;
                if (e.leaves == 0) o = {};
                break;
            }
            case EventType::Cancelled:
            case EventType::Rejected:
                o = {};
                break;
            case EventType::CancelRejected:
                if (o.state == OrderState::PendingCancel) o.state = OrderState::Live;
                break;
            default:
                return false;
        }
        return true;
    }

private:
    std::array<std::array<Order, 2>, kMaxInstruments> orders_{};
    std::array<Qty, kMaxInstruments> position_{};
    std::array<std::int64_t, kMaxInstruments> cash_{};
    OrderId counter_{0};
};

}  // namespace cpeed
