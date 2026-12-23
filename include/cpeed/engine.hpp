#pragma once
#include <array>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <vector>
#include "oms.hpp"
#include "risk.hpp"
#include "strategy.hpp"

namespace cpeed {

struct EngineStats {
    std::uint64_t events{}, new_orders{}, cancels{}, fills{}, maker_fills{}, taker_fills{};
    std::uint64_t book_errors{}, unknown_reports{};
    std::array<std::uint64_t, static_cast<std::size_t>(RiskResult::kCount)> risk{};
};

// The hot path: event -> book/OMS -> strategy -> risk -> order, in one call chain.
// Deterministic and allocation-free after construction. Templated on the strategy so
// strategy calls are direct (and inlinable), not virtual.
template <class Strategy>
class BasicEngine {
public:
    using StrategyType = Strategy;

    explicit BasicEngine(const EngineConfig& cfg) : cfg_(normalise(cfg)), strategy_(cfg_), risk_(cfg_.risk) {
        if (cfg_.instruments == 0 || cfg_.instruments > kMaxInstruments) std::abort();
        books_.reserve(cfg_.instruments);
        for (InstrumentId i = 0; i < cfg_.instruments; ++i) books_.push_back(std::make_unique<OrderBook>());
        inst_synced_.fill(true);
    }

    // send is called as send(const OrderRequest&).
    template <class Send>
    void on_event(const InputEvent& e, Send&& send) {
        ++stats_.events;
        now_ = e.ts > now_ ? e.ts : now_;
        const InstrumentId i = e.instrument;
        switch (e.type) {
            case EventType::MdAdd:
                if (i >= cfg_.instruments || !books_[i]->add(e.id, e.side, e.price, e.qty)) {
                    ++stats_.book_errors;
                    return;
                }
                if (!(e.flags & kMoreInBatch)) on_market(i, send);
                break;
            case EventType::MdReduce:
                if (i >= cfg_.instruments || !books_[i]->reduce(e.id, e.qty)) {
                    ++stats_.book_errors;
                    return;
                }
                if (!(e.flags & kMoreInBatch)) on_market(i, send);
                break;
            case EventType::Trade:
                if (i >= cfg_.instruments) return;
                if (strategy_.on_trade(i, e.price, e.qty, e.side, e.ts)) update(i, send);
                break;
            case EventType::InstrumentStale:
                if (i >= cfg_.instruments) return;
                inst_synced_[i] = false;
                update(i, send);
                break;
            case EventType::BookReset:
                if (i >= cfg_.instruments) return;
                books_[i]->reset(e.price);
                break;
            case EventType::BookReady:
                if (i >= cfg_.instruments) return;
                inst_synced_[i] = true;
                on_market(i, send);
                break;
            case EventType::FeedStale:
                synced_ = false;
                update_all(send);
                break;
            case EventType::SnapshotBegin:
                for (auto& b : books_) b->clear();
                break;
            case EventType::SnapshotOrder:
                if (i >= cfg_.instruments || !books_[i]->add(e.id, e.side, e.price, e.qty))
                    ++stats_.book_errors;
                break;
            case EventType::SnapshotEnd:
                synced_ = true;
                update_all(send);
                break;
            case EventType::Kill:
                if (!risk_.killed()) killed_at_ = now_;
                risk_.kill();
                update_all(send);
                break;
            default: {  // execution report
                const auto slot = static_cast<InstrumentId>((e.id >> 1) & 0x7F);
                const bool we_cancelled = slot < kMaxInstruments &&
                                          oms_.order(slot, static_cast<Side>(e.id & 1)).state == OrderState::PendingCancel;
                if (!oms_.apply(e)) {
                    ++stats_.unknown_reports;
                    return;
                }
                const auto filled = static_cast<InstrumentId>((e.id >> 1) & 0x7F);
                if (e.type == EventType::Fill) on_fill(filled, e);
                check_loss();
                // After a reject, or a cancel we did not ask for (an expired IOC remainder),
                // wait for the next market update instead of resending into the same book.
                const bool unsolicited = e.type == EventType::Rejected || (e.type == EventType::Cancelled && !we_cancelled);
                if (risk_.killed()) update_all(send);
                else if (!unsolicited) update(filled, send);
            }
        }
    }

    // Mark-to-mid PnL of one instrument net of fees, in PnL units.
    std::int64_t instrument_pnl(InstrumentId i) const { return gross_pnl(i) - fees_[i]; }
    // Marked at the exact mid (kept in half ticks, so a one-tick spread is not rounded).
    std::int64_t gross_pnl(InstrumentId i) const {
        return (2 * oms_.cash(i) + oms_.position(i) * mid2_[i]) * cfg_.per_instrument[i].unit_value / 2;
    }
    std::int64_t fees(InstrumentId i) const { return fees_[i]; }
    // Traded notional, in PnL units (double: it only grows, and is for reporting).
    double volume(InstrumentId i) const { return volume_[i]; }

    std::int64_t pnl() const {
        std::int64_t total = 0;
        for (InstrumentId i = 0; i < cfg_.instruments; ++i) total += instrument_pnl(i);
        return total;
    }
    std::int64_t total_fees() const {
        std::int64_t total = 0;
        for (InstrumentId i = 0; i < cfg_.instruments; ++i) total += fees_[i];
        return total;
    }
    double total_volume() const {
        double total = 0;
        for (InstrumentId i = 0; i < cfg_.instruments; ++i) total += volume_[i];
        return total;
    }

    Price mark_price(InstrumentId i) const { return mid(i); }
    double mid_price(InstrumentId i) const { return 0.5 * static_cast<double>(mid2_[i]); }
    bool instrument_synced(InstrumentId i) const { return inst_synced_[i]; }
    const EngineConfig& config() const { return cfg_; }
    const Strategy& strategy() const { return strategy_; }
    Nanos now() const { return now_; }

    const OrderManager& oms() const { return oms_; }
    const OrderBook& book(InstrumentId i) const { return *books_[i]; }
    const EngineStats& stats() const { return stats_; }
    bool killed() const { return risk_.killed(); }
    // Event time at which the kill switch tripped (0 if it has not). After that the engine
    // only cancels: any position it held is frozen, not closed.
    Nanos killed_at() const { return killed_at_; }
    bool synced() const { return synced_; }

private:
    static EngineConfig normalise(EngineConfig cfg) {
        for (auto& c : cfg.per_instrument) {
            if (!c.quote_size) c.quote_size = cfg.strategy.quote_size;
            if (!c.skew_per) c.skew_per = cfg.strategy.skew_per;
            if (c.unit_value <= 0) std::abort();
        }
        return cfg;
    }

    // Last two-sided mid, so a momentarily empty side does not zero the mark.
    Price mid(InstrumentId i) const { return last_mid_[i]; }

    bool trading_allowed() const {
        return now_ >= cfg_.trade_from && (cfg_.trade_until == 0 || now_ < cfg_.trade_until);
    }

    void on_fill(InstrumentId i, const InputEvent& e) {
        ++stats_.fills;
        const bool taker = e.flags & kTakerFill;
        ++(taker ? stats_.taker_fills : stats_.maker_fills);
        const InstrumentConfig& ic = cfg_.per_instrument[i];
        const double notional = static_cast<double>(e.price) * static_cast<double>(e.qty) *
                                static_cast<double>(ic.unit_value);
        volume_[i] += notional;
        fees_[i] += std::llround(notional * (taker ? ic.taker_fee_bps : ic.maker_fee_bps) / 1e4);
    }

    // Prices moving against inventory must trip the loss limit too, not only fills.
    template <class Send>
    void on_market(InstrumentId i, Send&& send) {
        mark(i);
        if (inst_synced_[i] && synced_) strategy_.on_book(view(i));
        const bool was_killed = risk_.killed();
        if (synced_) check_loss();
        if (risk_.killed() && !was_killed) update_all(send);
        else update(i, send);
    }

    void mark(InstrumentId i) {
        const OrderBook& b = *books_[i];
        if (b.has_bid() && b.has_ask()) {
            mid2_[i] = b.best_bid() + b.best_ask();
            last_mid_[i] = mid2_[i] / 2;
        }
    }

    void check_loss() {
        if (!risk_.killed() && pnl() < -risk_.max_loss()) {
            risk_.kill();
            killed_at_ = now_;
        }
    }

    BookView view(InstrumentId i) const {
        const OrderBook& book = *books_[i];
        BookView v{book, i, now_, oms_.position(i), {}, cfg_.per_instrument[i], cfg_.strategy};
        for (const Side s : {Side::Buy, Side::Sell}) {
            const Order& o = oms_.order(i, s);
            // Exactly what the public book shows of our order (L3 feeds; it may lag the ack).
            const Qty visible = book.resting_qty(o.exch_id);
            if (visible > 0) v.own[index(s)] = {true, o.price, visible};
        }
        return v;
    }

    template <class Send>
    void update_all(Send&& send) {
        for (InstrumentId i = 0; i < cfg_.instruments; ++i) update(i, send);
    }

    template <class Send>
    void update(InstrumentId i, Send&& send) {
        mark(i);
        const InstrumentConfig& ic = cfg_.per_instrument[i];
        const QuotePair want = (synced_ && inst_synced_[i] && !risk_.killed() && trading_allowed())
                                   ? strategy_.quote(view(i))
                                   : QuotePair{};
        for (const Side side : {Side::Buy, Side::Sell}) {
            const Quote& q = want.side[index(side)];
            const Order& o = oms_.order(i, side);
            if (o.state == OrderState::Live) {
                const Price diff = o.price > q.price ? o.price - q.price : q.price - o.price;
                // Cancel if no longer wanted, repriced, or now larger than wanted.
                if (!q.active || diff > cfg_.strategy.requote_threshold || q.qty < o.open) {
                    send(request(RequestType::Cancel, i, side, o.cl_id, o.price, o.open));
                    oms_.cancel_sent(i, side);
                    ++stats_.cancels;
                }
            } else if (o.state == OrderState::Idle && q.active) {
                const Order& other = oms_.order(i, opposite(side));
                const RiskContext ctx{mid(i), oms_.position(i), 0,
                                      other.state != OrderState::Idle, other.price, now_,
                                      ic.max_order_qty, ic.max_position, ic.price_collar};
                const RiskResult r = risk_.check(side, q.price, q.qty, ctx);
                ++stats_.risk[static_cast<std::size_t>(r)];
                if (r != RiskResult::Ok) continue;
                const OrderId id = oms_.open(i, side, q.price, q.qty);
                send(request(RequestType::New, i, side, id, q.price, q.qty));
                ++stats_.new_orders;
            }
        }
    }

    OrderRequest request(RequestType t, InstrumentId i, Side s, OrderId id, Price p, Qty q) {
        return {id, p, q, ++session_seq_, i, s, t};
    }

    EngineConfig cfg_;
    Strategy strategy_;
    PreTradeRisk risk_;
    OrderManager oms_;
    std::vector<std::unique_ptr<OrderBook>> books_;
    std::array<Price, kMaxInstruments> last_mid_{};
    std::array<bool, kMaxInstruments> inst_synced_{};
    std::array<Price, kMaxInstruments> mid2_{};  // bid + ask
    std::array<std::int64_t, kMaxInstruments> fees_{};
    std::array<double, kMaxInstruments> volume_{};
    EngineStats stats_{};
    Nanos now_{0};
    Nanos killed_at_{0};
    std::uint32_t session_seq_{0};
    bool synced_{true};
};

// The market-making engine used by the simulator and most tests.
using Engine = BasicEngine<MarketMaker>;

}  // namespace cpeed
