#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include "types.hpp"

namespace cpeed {

// Order-by-order (L3) input, aggregated price ladder. No allocation after construction.
// Prices must lie in [base, base + kLevels). Order id 0 is reserved.
// clear() is O(touched levels): the order table is invalidated by bumping a generation
// counter instead of wiping 2 MB, which matters when a feed re-centres the window often.
class OrderBook {
public:
    static constexpr std::size_t kLevels = 4096;
    static constexpr std::size_t kSlots = 1u << 16;  // order hash table
    static constexpr std::size_t kMaxOrders = kSlots / 2;

    explicit OrderBook(Price base = 8000) : base_(base) {}

    // Clear and move the price window to [base, base + kLevels).
    void reset(Price base) {
        clear();
        base_ = base;
    }

    Price window_base() const { return base_; }

    void clear() {
        if (++gen_ == 0) {  // generation wrapped (after 4 billion clears): wipe for real
            slots_.fill({});
            gen_ = 1;
        }
        for (int s = 0; s < 2; ++s) {
            if (lo_[s] <= hi_[s]) std::fill(qty_[s].begin() + lo_[s], qty_[s].begin() + hi_[s] + 1, Qty{0});
            lo_[s] = static_cast<std::int64_t>(kLevels);
            hi_[s] = -1;
        }
        best_[0] = -1;
        best_[1] = static_cast<std::int64_t>(kLevels);
        orders_ = 0;
    }

    bool add(OrderId id, Side side, Price price, Qty qty) {
        const auto level = price - base_;
        if (id == 0 || qty <= 0 || level < 0 || level >= static_cast<Price>(kLevels) ||
            orders_ >= kMaxOrders)
            return false;
        std::size_t i = home(id);
        while (used(i)) {
            if (slots_[i].id == id) return false;
            i = next(i);
        }
        slots_[i] = {id, price, qty, side, gen_};
        ++orders_;
        qty_[index(side)][level] += qty;
        lo_[index(side)] = std::min(lo_[index(side)], level);
        hi_[index(side)] = std::max(hi_[index(side)], level);
        auto& best = best_[index(side)];
        best = side == Side::Buy ? std::max(best, level) : std::min(best, level);
        return true;
    }

    // Execution or (partial) cancel of a resting order.
    bool reduce(OrderId id, Qty by) {
        std::size_t i = home(id);
        while (!(used(i) && slots_[i].id == id)) {
            if (!used(i)) return false;
            i = next(i);
        }
        Slot& s = slots_[i];
        by = std::min(by, s.qty);
        const auto level = s.price - base_;
        const Side side = s.side;
        s.qty -= by;
        qty_[index(side)][level] -= by;
        if (s.qty == 0) erase(i);
        if (qty_[index(side)][level] == 0 && best_[index(side)] == level) rescan(side);
        return true;
    }

    bool has_bid() const { return best_[0] >= 0; }
    bool has_ask() const { return best_[1] < static_cast<std::int64_t>(kLevels); }
    Price best_bid() const { return base_ + best_[0]; }
    Price best_ask() const { return base_ + best_[1]; }
    Qty bid_qty() const { return has_bid() ? qty_[0][best_[0]] : 0; }
    Qty ask_qty() const { return has_ask() ? qty_[1][best_[1]] : 0; }
    std::size_t order_count() const { return orders_; }

    // Open quantity of a resting order, 0 if it is not (or no longer) in the book.
    Qty resting_qty(OrderId id) const {
        if (id == 0) return 0;
        for (std::size_t i = home(id); used(i); i = next(i))
            if (slots_[i].id == id) return slots_[i].qty;
        return 0;
    }

    Qty level_qty(Side side, Price price) const {
        const auto level = price - base_;
        if (level < 0 || level >= static_cast<Price>(kLevels)) return 0;
        return qty_[index(side)][level];
    }

    // Best price on `side` and its quantity after removing `own` quantity resting at
    // `own_price` (our own order). Returns false if nothing else is on that side.
    bool best_excluding(Side side, Price own_price, Qty own, Price& price, Qty& qty) const {
        const auto step = side == Side::Buy ? -1 : 1;
        for (auto l = best_[index(side)]; l >= 0 && l < static_cast<std::int64_t>(kLevels); l += step) {
            Qty q = qty_[index(side)][l];
            if (base_ + l == own_price) q -= own;
            if (q > 0) {
                price = base_ + l;
                qty = q;
                return true;
            }
        }
        return false;
    }

private:
    struct Slot {
        OrderId id{};
        Price price{};
        Qty qty{};
        Side side{};
        std::uint32_t gen{};  // valid only if equal to the book's current generation
    };

    bool used(std::size_t i) const { return slots_[i].gen == gen_ && slots_[i].id != 0; }

    static std::size_t home(OrderId id) { return (id * 0x9E3779B97F4A7C15ull) >> 48; }
    static std::size_t next(std::size_t i) { return (i + 1) & (kSlots - 1); }

    // Linear-probing deletion by backward shift: no tombstones to degrade lookups.
    void erase(std::size_t hole) {
        for (std::size_t j = next(hole); used(j); j = next(j)) {
            const std::size_t h = home(slots_[j].id);
            if (((j - h) & (kSlots - 1)) >= ((j - hole) & (kSlots - 1))) {
                slots_[hole] = slots_[j];
                hole = j;
            }
        }
        slots_[hole] = {};
        --orders_;
    }

    void rescan(Side side) {
        auto& best = best_[index(side)];
        const auto step = side == Side::Buy ? -1 : 1;
        while (best >= 0 && best < static_cast<std::int64_t>(kLevels) && qty_[index(side)][best] == 0)
            best += step;
    }

    Price base_;
    std::array<Slot, kSlots> slots_{};
    std::array<std::array<Qty, kLevels>, 2> qty_{};
    std::int64_t best_[2]{-1, static_cast<std::int64_t>(kLevels)};
    std::size_t orders_{0};
    std::uint32_t gen_{1};
    std::int64_t lo_[2]{static_cast<std::int64_t>(kLevels), static_cast<std::int64_t>(kLevels)};
    std::int64_t hi_[2]{-1, -1};
};

}  // namespace cpeed
