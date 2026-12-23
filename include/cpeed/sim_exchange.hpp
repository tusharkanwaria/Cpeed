#pragma once
#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <random>
#include <unordered_map>
#include <vector>
#include "types.hpp"

namespace cpeed {

// Simulated exchange: price-time priority matching plus random background flow.
// Not on the hot path, so it uses ordinary containers.
// Output goes to two callbacks: md(event) for the public feed and
// report(event) for the private order session.
template <class Md, class Report>
class SimExchange {
public:
    SimExchange(InstrumentId instruments, std::uint64_t seed, Md md, Report report)
        : books_(instruments), rng_(seed), md_(std::move(md)), report_(std::move(report)) {}

    // One random action by some other market participant.
    void step() {
        now_ += 10'000;  // 10 us of market time per background action
        const auto i = static_cast<InstrumentId>(pick(0, static_cast<int>(books_.size()) - 1));
        Book& b = books_[i];
        if (pick(0, 99) < 2) b.fair = std::clamp<Price>(b.fair + (pick(0, 1) ? 1 : -1), 9500, 10500);
        const int action = pick(0, 99);
        const Side side = pick(0, 1) ? Side::Buy : Side::Sell;
        if (action < 50 || b.noise.size() < 20) {
            const Price away = pick(1, 8);
            const Price price = side == Side::Buy ? b.fair - away : b.fair + away;
            submit(i, side, price, pick(1, 50), 0, true);
        } else if (action < 80) {
            const auto k = static_cast<std::size_t>(pick(0, static_cast<int>(b.noise.size()) - 1));
            const OrderId id = b.noise[k];
            b.noise[k] = b.noise.back();
            b.noise.pop_back();
            remove(id);  // no-op if it already traded
        } else {  // aggressive immediate-or-cancel order
            submit(i, side, side == Side::Buy ? b.fair + 10 : b.fair - 10, pick(1, 40), 0, false);
        }
    }

    // Our order session.
    void on_request(const OrderRequest& r) {
        now_ += 100;
        if (r.type == RequestType::New) {
            if (r.instrument >= books_.size() || r.qty <= 0) {
                send_report(EventType::Rejected, r.cl_id, r.instrument, r.side, r.price, r.qty, 0);
                return;
            }
            const OrderId xid = ++next_id_;
            InputEvent ack{now_, xid, r.cl_id, r.price, r.qty, r.qty, EventType::Ack, r.side, r.instrument, 0};
            report_(ack);
            submit(r.instrument, r.side, r.price, r.qty, r.cl_id, true, xid);
        } else {
            const auto it = ours_.find(r.cl_id);
            if (it == ours_.end()) {
                send_report(EventType::CancelRejected, r.cl_id, r.instrument, r.side, 0, 0, 0);
                return;
            }
            remove(it->second);
            send_report(EventType::Cancelled, r.cl_id, r.instrument, r.side, r.price, 0, 0);
        }
    }

    // Full book image for feed recovery. Returns the last sequence number it covers.
    template <class Sink>
    std::uint64_t snapshot(Sink&& sink) {
        InputEvent e{};
        e.ts = now_;
        e.type = EventType::SnapshotBegin;
        sink(e);
        for (std::size_t i = 0; i < books_.size(); ++i) {
            auto dump = [&](const auto& ladder, Side side) {
                for (const auto& [price, queue] : ladder)
                    for (const Resting& o : queue) {
                        InputEvent s{now_, 0, o.id, price, o.qty, 0, EventType::SnapshotOrder,
                                     side, static_cast<InstrumentId>(i), 0};
                        sink(s);
                    }
            };
            dump(books_[i].bids, Side::Buy);
            dump(books_[i].asks, Side::Sell);
        }
        e.type = EventType::SnapshotEnd;
        sink(e);
        return md_seq_;
    }

    // Independent record of our executions, for reconciliation.
    Qty drop_copy_position(InstrumentId i) const { return drop_copy_[i]; }

private:
    struct Resting {
        OrderId id;
        Qty qty;
        OrderId cl_id;  // 0 = not ours
    };
    struct Loc {
        InstrumentId instrument;
        Side side;
        Price price;
    };
    struct Book {
        std::map<Price, std::deque<Resting>, std::greater<>> bids;
        std::map<Price, std::deque<Resting>> asks;
        std::vector<OrderId> noise;
        Price fair = 10000;
    };

    int pick(int lo, int hi) {  // portable and reproducible across standard libraries
        return lo + static_cast<int>(rng_() % static_cast<std::uint64_t>(hi - lo + 1));
    }

    void publish(EventType t, InstrumentId i, Side s, OrderId id, Price p, Qty q) {
        md_(InputEvent{now_, ++md_seq_, id, p, q, 0, t, s, i, 0});
    }

    void send_report(EventType t, OrderId cl, InstrumentId i, Side s, Price p, Qty q, Qty leaves) {
        report_(InputEvent{now_, ++exec_id_, cl, p, q, leaves, t, s, i, 0});
    }

    template <class Ladder, class Crosses>
    void match(Ladder& ladder, InstrumentId i, Side taker, Qty& qty, OrderId taker_cl, Crosses crosses) {
        while (qty > 0 && !ladder.empty() && crosses(ladder.begin()->first)) {
            const Price price = ladder.begin()->first;
            auto& queue = ladder.begin()->second;
            Resting& maker = queue.front();
            const Qty traded = std::min(qty, maker.qty);
            qty -= traded;
            maker.qty -= traded;
            publish(EventType::MdReduce, i, opposite(taker), maker.id, price, traded);
            if (maker.cl_id) fill(maker.cl_id, i, opposite(taker), price, traded, maker.qty, false);
            if (taker_cl) fill(taker_cl, i, taker, price, traded, qty, true);
            if (maker.qty == 0) {
                if (maker.cl_id) ours_.erase(maker.cl_id);
                where_.erase(maker.id);
                queue.pop_front();
                if (queue.empty()) ladder.erase(ladder.begin());
            }
        }
    }

    void fill(OrderId cl, InstrumentId i, Side s, Price p, Qty q, Qty leaves, bool taker) {
        drop_copy_[i] += s == Side::Buy ? q : -q;
        InputEvent e{now_, ++exec_id_, cl, p, q, leaves, EventType::Fill, s, i, taker ? kTakerFill : 0u};
        report_(e);
    }

    void submit(InstrumentId i, Side side, Price price, Qty qty, OrderId cl, bool rest, OrderId xid = 0) {
        Book& b = books_[i];
        if (side == Side::Buy) match(b.asks, i, side, qty, cl, [&](Price p) { return p <= price; });
        else match(b.bids, i, side, qty, cl, [&](Price p) { return p >= price; });
        if (qty == 0 || !rest) return;
        const OrderId id = xid ? xid : ++next_id_;
        if (side == Side::Buy) b.bids[price].push_back({id, qty, cl});
        else b.asks[price].push_back({id, qty, cl});
        where_[id] = {i, side, price};
        if (cl) ours_[cl] = id;
        else b.noise.push_back(id);
        publish(EventType::MdAdd, i, side, id, price, qty);
    }

    void remove(OrderId id) {
        const auto it = where_.find(id);
        if (it == where_.end()) return;
        const Loc loc = it->second;
        where_.erase(it);
        Book& b = books_[loc.instrument];
        auto erase_from = [&](auto& ladder) {
            auto level = ladder.find(loc.price);
            auto& q = level->second;
            const auto o = std::find_if(q.begin(), q.end(), [&](const Resting& r) { return r.id == id; });
            const Qty qty = o->qty;
            if (o->cl_id) ours_.erase(o->cl_id);
            q.erase(o);
            if (q.empty()) ladder.erase(level);
            publish(EventType::MdReduce, loc.instrument, loc.side, id, loc.price, qty);
        };
        if (loc.side == Side::Buy) erase_from(b.bids);
        else erase_from(b.asks);
    }

    std::vector<Book> books_;
    std::unordered_map<OrderId, Loc> where_;
    std::unordered_map<OrderId, OrderId> ours_;  // client id -> exchange id
    std::array<Qty, kMaxInstruments> drop_copy_{};
    std::mt19937_64 rng_;
    Md md_;
    Report report_;
    Nanos now_{0};
    std::uint64_t md_seq_{0}, exec_id_{0};
    OrderId next_id_{0};
};

}  // namespace cpeed
