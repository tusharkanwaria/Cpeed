#pragma once
#include <deque>
#include <map>
#include <vector>
#include "../order_book.hpp"
#include "messages.hpp"

namespace cpeed::binance {

// Keeps one symbol's local book in step with Binance's diff depth stream, following
// Binance's documented procedure:
//   1. buffer stream events and note the first one's U
//   2. fetch a REST snapshot; if lastUpdateId < that U, fetch again
//   3. drop buffered events with u <= lastUpdateId, then apply the rest
//   4. afterwards: ignore u <= local id; if U > local id + 1 an update was missed,
//      so discard the book and start again from 1
//
// Binance sends price levels (total quantity per price), while the engine's book is
// order-by-order, so each level is presented to the engine as one synthetic order.
// The engine's book covers a window of OrderBook::kLevels ticks; this class keeps the
// full book itself and re-centres the window when the market moves near its edge.
//
// All output goes to sink(const InputEvent&). Events of one Binance update carry
// kMoreInBatch except the last, so the strategy sees each update applied whole.
class BookSync {
public:
    static constexpr Price kWindow = static_cast<Price>(OrderBook::kLevels);
    static constexpr Price kMargin = kWindow / 8;
    static constexpr std::size_t kMaxBuffered = 10'000;

    enum class SnapshotResult { Applied, TooOld, Gap };

    struct Stats {
        std::uint64_t updates{}, applied{}, ignored{}, resyncs{}, snapshots{}, too_old{}, recenters{};
    };

    explicit BookSync(InstrumentId instrument) : instrument_(instrument) {}

    // (Re)start synchronisation, e.g. after (re)connecting. Pulls this instrument's quotes.
    template <class Sink>
    void start(Nanos now, Sink&& sink) {
        synced_ = false;
        buffer_.clear();
        bids_.clear();
        asks_.clear();
        InputEvent e{};
        e.type = EventType::InstrumentStale;
        e.instrument = instrument_;
        e.ts = now;
        sink(e);
    }

    template <class Sink>
    void on_update(const DepthUpdate& u, Sink&& sink) {
        ++stats_.updates;
        if (!synced_) {
            if (buffer_.size() == kMaxBuffered) buffer_.pop_front();  // the next sync attempt will see the hole
            buffer_.push_back(u);
            return;
        }
        apply(u, sink);
    }

    // True when a REST snapshot should be fetched now.
    bool wants_snapshot() const { return !synced_ && !buffer_.empty(); }
    bool synced() const { return synced_; }

    template <class Sink>
    SnapshotResult on_snapshot(const Snapshot& s, Sink&& sink) {
        ++stats_.snapshots;
        if (buffer_.empty() || s.last_update_id < buffer_.front().first_id) {
            ++stats_.too_old;
            return SnapshotResult::TooOld;
        }
        bids_.clear();
        asks_.clear();
        for (const Level& l : s.bids)
            if (l.qty > 0) bids_[l.price] = {l.qty, ++next_id_};
        for (const Level& l : s.asks)
            if (l.qty > 0) asks_[l.price] = {l.qty, ++next_id_};
        local_id_ = s.last_update_id;
        while (!buffer_.empty() && buffer_.front().last_id <= local_id_) buffer_.pop_front();
        if (!buffer_.empty() && buffer_.front().first_id > local_id_ + 1) {
            restart(buffer_.front().event_ns, sink);  // buffer lost events: try again
            return SnapshotResult::Gap;
        }
        synced_ = true;
        const Nanos ts = buffer_.empty() ? last_ts_ : buffer_.front().event_ns;
        rebuild(centre_base(), ts, sink, false);
        std::deque<DepthUpdate> pending;
        pending.swap(buffer_);
        for (std::size_t k = 0; k < pending.size(); ++k) {
            apply(pending[k], sink);
            if (!synced_) {  // a hole inside the buffer: keep the newer events for the next attempt
                buffer_.insert(buffer_.end(), pending.begin() + static_cast<std::ptrdiff_t>(k) + 1, pending.end());
                return SnapshotResult::Gap;
            }
        }
        emit_simple(EventType::BookReady, last_ts_, sink);
        return SnapshotResult::Applied;
    }

    std::uint64_t local_update_id() const { return local_id_; }
    const Stats& stats() const { return stats_; }
    std::size_t levels() const { return bids_.size() + asks_.size(); }
    Price window_base() const { return base_; }
    bool best_bid(Price& p) const { return bids_.empty() ? false : (p = bids_.rbegin()->first, true); }
    bool best_ask(Price& p) const { return asks_.empty() ? false : (p = asks_.begin()->first, true); }

private:
    struct LevelState {
        Qty qty;
        OrderId id;  // synthetic order id the engine knows this level by
    };
    using Ladder = std::map<Price, LevelState>;

    template <class Sink>
    void restart(Nanos now, Sink&& sink) {
        ++stats_.resyncs;
        start(now, sink);
    }

    template <class Sink>
    void apply(const DepthUpdate& u, Sink&& sink) {
        if (u.last_id <= local_id_) {
            ++stats_.ignored;
            return;
        }
        if (u.first_id > local_id_ + 1) {  // missed an update
            restart(u.event_ns, sink);
            buffer_.push_back(u);
            return;
        }
        ++stats_.applied;
        last_ts_ = u.event_ns;
        out_.clear();
        for (const Level& l : u.bids) set(bids_, Side::Buy, l, u);
        for (const Level& l : u.asks) set(asks_, Side::Sell, l, u);
        local_id_ = u.last_id;
        if (needs_recentre()) {
            ++stats_.recenters;
            flush(sink);  // finish this update, then move the window in one batch
            rebuild(centre_base(), u.event_ns, sink, true);
            return;
        }
        flush(sink);
    }

    void set(Ladder& ladder, Side side, const Level& l, const DepthUpdate& u) {
        const auto it = ladder.find(l.price);
        const bool visible = in_window(l.price);
        if (l.qty == 0) {
            if (it == ladder.end()) return;
            if (visible) push(EventType::MdReduce, side, it->second.id, l.price, it->second.qty, u);
            ladder.erase(it);
        } else if (it == ladder.end()) {
            const OrderId id = ++next_id_;
            ladder.emplace(l.price, LevelState{l.qty, id});
            if (visible) push(EventType::MdAdd, side, id, l.price, l.qty, u);
        } else if (l.qty < it->second.qty) {
            if (visible) push(EventType::MdReduce, side, it->second.id, l.price, it->second.qty - l.qty, u);
            it->second.qty = l.qty;
        } else if (l.qty > it->second.qty) {
            // A level grew: replace its synthetic order (it would lose queue position anyway).
            const OrderId id = ++next_id_;
            if (visible) {
                push(EventType::MdReduce, side, it->second.id, l.price, it->second.qty, u);
                push(EventType::MdAdd, side, id, l.price, l.qty, u);
            }
            it->second = {l.qty, id};
        }
    }

    void push(EventType t, Side side, OrderId id, Price price, Qty qty, const DepthUpdate& u) {
        InputEvent e{};
        e.type = t;
        e.side = side;
        e.id = id;
        e.price = price;
        e.qty = qty;
        e.seq = u.last_id;
        e.ts = u.event_ns;
        e.instrument = instrument_;
        out_.push_back(e);
    }

    template <class Sink>
    void flush(Sink&& sink) {
        for (std::size_t k = 0; k < out_.size(); ++k) {
            InputEvent e = out_[k];
            if (k + 1 < out_.size()) e.flags |= kMoreInBatch;
            sink(e);
        }
        out_.clear();
    }

    template <class Sink>
    void emit_simple(EventType t, Nanos ts, Sink&& sink, Price price = 0) {
        InputEvent e{};
        e.type = t;
        e.instrument = instrument_;
        e.ts = ts;
        e.price = price;
        sink(e);
    }

    // Replace the engine's book with every known level inside the new window.
    template <class Sink>
    void rebuild(Price base, Nanos ts, Sink&& sink, bool ready) {
        base_ = base;
        emit_simple(EventType::BookReset, ts, sink, base_);
        auto dump = [&](const Ladder& ladder, Side side) {
            for (auto it = ladder.lower_bound(base_); it != ladder.end() && it->first < base_ + kWindow; ++it) {
                InputEvent e{};
                e.type = EventType::SnapshotOrder;
                e.side = side;
                e.id = it->second.id;
                e.price = it->first;
                e.qty = it->second.qty;
                e.ts = ts;
                e.instrument = instrument_;
                sink(e);
            }
        };
        dump(bids_, Side::Buy);
        dump(asks_, Side::Sell);
        if (ready) emit_simple(EventType::BookReady, ts, sink);
    }

    bool in_window(Price p) const { return p >= base_ && p < base_ + kWindow; }

    bool needs_recentre() const {
        auto near_edge = [&](Price p) { return p < base_ + kMargin || p >= base_ + kWindow - kMargin; };
        return (!bids_.empty() && near_edge(bids_.rbegin()->first)) ||
               (!asks_.empty() && near_edge(asks_.begin()->first));
    }

    Price centre_base() const {
        Price centre = base_ + kWindow / 2;
        if (!bids_.empty() && !asks_.empty()) centre = (bids_.rbegin()->first + asks_.begin()->first) / 2;
        else if (!bids_.empty()) centre = bids_.rbegin()->first;
        else if (!asks_.empty()) centre = asks_.begin()->first;
        return centre - kWindow / 2;
    }

    InstrumentId instrument_;
    bool synced_{false};
    std::deque<DepthUpdate> buffer_;
    Ladder bids_, asks_;
    std::vector<InputEvent> out_;
    std::uint64_t local_id_{0};
    OrderId next_id_{0};
    Price base_{0};
    Nanos last_ts_{0};
    Stats stats_{};
};

}  // namespace cpeed::binance
