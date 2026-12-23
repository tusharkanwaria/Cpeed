#pragma once
#include <algorithm>
#include <array>
#include <deque>
#include <vector>
#include "order_book.hpp"

namespace cpeed {

struct PaperConfig {
    // Delay from the market event the engine reacted to until our order (or cancel)
    // reaches the exchange: market data latency + decision time + order latency.
    // Reports come back with no further delay on that same clock.
    Nanos latency = 0;
    // Queue position: a resting order fills only after the quantity that was ahead of
    // it at its price has traded. Off: any trade at our price may fill us (optimistic).
    bool queue_model = true;
    // When the opposite side moves onto our resting price, fill us against the size
    // displayed at or through our price. Off for synthetic books (trade-file backtests),
    // where only real trades are evidence of a fill.
    bool fill_on_cross = true;
};

// Paper trading venue. It sees only the public book and public trades, never touches
// a real exchange, and fills our orders the way a real venue plausibly would:
//
//  * Latency: requests are queued and take effect `latency` after they were sent.
//    A cancel can lose the race against a fill, exactly as in real life.
//  * Taking liquidity: an order that is marketable on arrival walks the visible
//    opposite levels up to its limit, filling at each level's price (taker). The public
//    book cannot show what we took, so the venue remembers it per level and does not
//    sell the same displayed size twice; the memory fades as the feed shows that level
//    shrinking. Any remainder is cancelled (immediate-or-cancel).
//  * Making liquidity: a resting order joins the back of the queue at its price.
//    Trades at that price consume the queue ahead first; cancellations ahead of us
//    shrink it proportionally. A trade *through* our price, or the opposite side
//    moving onto it, fills us outright (maker).
//
// Every fill is flagged maker or taker so the engine charges the right fee.
class PaperExchange {
public:
    struct Stats {
        std::uint64_t acks{}, fills{}, maker_fills{}, taker_fills{}, cancels{}, cancel_rejects{}, rejects{},
            ioc_remainders{};
    };

    explicit PaperExchange(PaperConfig cfg = {}) : cfg_(cfg) {}

    // Our gateway: the request reaches the exchange at now + latency.
    void submit(const OrderRequest& r, Nanos now) { inbound_.push_back({now + cfg_.latency, r}); }

    // Processes every request that has reached the exchange by `now`, against the
    // current public book. book_of(i) returns the OrderBook for instrument i.
    // Returns true if anything was reported.
    template <class BookOf, class Report>
    bool advance(Nanos now, BookOf&& book_of, Report&& report) {
        bool any = false;
        while (!inbound_.empty() && inbound_.front().at <= now) {
            const Pending p = inbound_.front();
            inbound_.pop_front();
            arrive(p.r, p.at, book_of, report);
            any = true;
        }
        return any;
    }

    Nanos next_arrival() const { return inbound_.empty() ? ~Nanos{0} : inbound_.front().at; }
    bool idle() const { return inbound_.empty(); }

    // After each completed book update for instrument i.
    template <class Report>
    void on_book(InstrumentId i, const OrderBook& book, Nanos now, Report&& report) {
        if (i >= kMaxInstruments) return;
        refresh_consumed(i, book);
        for (const Side s : {Side::Buy, Side::Sell}) {
            Resting& o = slot(i, s);
            if (!o.active) continue;
            // The other side moved onto or through our price: those sellers (buyers)
            // would have traded with us first, up to the size they show.
            const bool crossed = s == Side::Buy ? book.has_ask() && book.best_ask() <= o.price
                                                : book.has_bid() && book.best_bid() >= o.price;
            if (crossed) {
                if (cfg_.fill_on_cross) take(report, o, i, s, book, now, false);
                continue;
            }
            // Displayed quantity at our price shrank: trades already counted, the rest
            // are cancellations, assumed spread evenly across the queue.
            const Qty level = book.level_qty(s, o.price);
            if (level < o.last_level) {
                Qty gone = o.last_level - level;
                const Qty explained = std::min(gone, o.traded_unseen);
                o.traded_unseen -= explained;
                gone -= explained;
                if (gone > 0 && o.last_level > 0) {
                    o.queue_ahead -= static_cast<Qty>(static_cast<double>(o.queue_ahead) * static_cast<double>(gone) /
                                                      static_cast<double>(o.last_level));
                    // It may yet turn out to be a trade whose message is still on its way.
                    o.recent_drop += gone;
                    o.recent_drop_t = now;
                }
                o.queue_ahead = std::clamp<Qty>(o.queue_ahead, 0, level);
            }
            o.last_level = level;
        }
    }

    // A public trade. aggressor = side of the taker.
    template <class Report>
    void on_trade(InstrumentId i, Price price, Qty qty, Side aggressor, Nanos now, Report&& report) {
        if (i >= kMaxInstruments || qty <= 0) return;
        const Side ours = opposite(aggressor);  // an aggressive sell hits resting bids
        Resting& o = slot(i, ours);
        if (!o.active) return;
        const bool through = ours == Side::Buy ? price < o.price : price > o.price;
        if (through) {
            fill(report, o, i, ours, o.price, std::min(qty, o.open), now, false);
            return;
        }
        if (price != o.price) return;
        if (!cfg_.queue_model) {
            fill(report, o, i, ours, o.price, std::min(qty, o.open), now, false);
            return;
        }
        // A depth update showed this level shrink just before the trade arrived: that drop
        // was this trade, already taken off the queue (as if cancels). Do not count it twice.
        if (o.recent_drop > 0 && now - o.recent_drop_t <= kDropMatchWindow) {
            const Qty matched = std::min(qty, o.recent_drop);
            o.recent_drop -= matched;
            qty -= matched;
            if (qty == 0) return;
        }
        const Qty ahead_used = std::min(qty, o.queue_ahead);
        o.queue_ahead -= ahead_used;
        o.traded_unseen += ahead_used;  // the depth feed will show this as a reduction
        const Qty left = qty - ahead_used;
        if (left > 0) fill(report, o, i, ours, o.price, std::min(left, o.open), now, false);
    }

    // The venue's own record of our executions (the "drop copy").
    Qty position(InstrumentId i) const { return position_[i]; }
    Qty queue_ahead(InstrumentId i, Side s) const { return orders_[i][index(s)].queue_ahead; }
    bool working(InstrumentId i, Side s) const { return orders_[i][index(s)].active; }
    const Stats& stats() const { return stats_; }
    const PaperConfig& config() const { return cfg_; }

    // Exchange order ids live far above any id a market data feed would use.
    static constexpr OrderId kPaperIdBase = OrderId{1} << 62;
    static constexpr Price kMaxWalk = 10'000;  // levels examined by one taker order
    static constexpr Nanos kDropMatchWindow = 1'000'000'000;

private:
    struct Pending {
        Nanos at;
        OrderRequest r;
    };
    struct Resting {
        OrderId cl_id{};
        Price price{};
        Qty open{};
        Qty queue_ahead{};
        Qty last_level{};
        Qty traded_unseen{};
        Qty recent_drop{};
        Nanos recent_drop_t{};
        bool active{false};
    };
    // Liquidity we took from a displayed level that the public feed still shows.
    struct Consumed {
        Price price;
        Qty qty;
        Qty seen;  // displayed size when we last looked
    };

    Qty available(InstrumentId i, Side side, Price price, const OrderBook& book) const {
        Qty q = book.level_qty(side, price);
        for (const Consumed& c : consumed_[i][index(side)])
            if (c.price == price) q -= c.qty;
        return std::max<Qty>(q, 0);
    }

    void consume(InstrumentId i, Side side, Price price, Qty qty, const OrderBook& book) {
        for (Consumed& c : consumed_[i][index(side)])
            if (c.price == price) {
                c.qty += qty;
                return;
            }
        consumed_[i][index(side)].push_back({price, qty, book.level_qty(side, price)});
    }

    // As the feed shows a level shrinking, assume it is catching up with what we took.
    void refresh_consumed(InstrumentId i, const OrderBook& book) {
        for (const Side s : {Side::Buy, Side::Sell}) {
            auto& v = consumed_[i][index(s)];
            for (std::size_t k = 0; k < v.size();) {
                const Qty cur = book.level_qty(s, v[k].price);
                if (cur < v[k].seen) {
                    v[k].qty -= v[k].seen - cur;
                    v[k].seen = cur;
                }
                if (v[k].qty <= 0 || cur == 0) {
                    v[k] = v.back();
                    v.pop_back();
                } else {
                    ++k;
                }
            }
        }
    }

    // Fills o against opposite levels from the best price up to o.price.
    template <class Report>
    void take(Report& report, Resting& o, InstrumentId i, Side side, const OrderBook& book, Nanos now, bool taker) {
        const Side opp = opposite(side);
        const Price step = side == Side::Buy ? 1 : -1;
        if (side == Side::Buy ? !book.has_ask() : !book.has_bid()) return;
        Price p = side == Side::Buy ? book.best_ask() : book.best_bid();
        for (Price n = 0; o.active && n < kMaxWalk; ++n, p += step) {
            if (side == Side::Buy ? p > o.price : p < o.price) break;
            const Qty q = std::min(available(i, opp, p, book), o.open);
            if (q <= 0) continue;
            consume(i, opp, p, q, book);
            fill(report, o, i, side, taker ? p : o.price, q, now, taker);
        }
    }

    Resting& slot(InstrumentId i, Side s) { return orders_[i][index(s)]; }

    template <class BookOf, class Report>
    void arrive(const OrderRequest& r, Nanos now, BookOf& book_of, Report& report) {
        if (r.instrument >= kMaxInstruments) {
            ++stats_.rejects;
            send(report, EventType::Rejected, now, r.cl_id, r.instrument, r.side, r.price, r.qty, 0);
            return;
        }
        Resting& o = slot(r.instrument, r.side);
        if (r.type == RequestType::Cancel) {
            if (!o.active || o.cl_id != r.cl_id) {  // already filled (or never existed)
                ++stats_.cancel_rejects;
                send(report, EventType::CancelRejected, now, r.cl_id, r.instrument, r.side, 0, 0, 0);
                return;
            }
            o.active = false;
            ++stats_.cancels;
            send(report, EventType::Cancelled, now, r.cl_id, r.instrument, r.side, o.price, o.open, 0);
            return;
        }
        if (o.active || r.qty <= 0 || r.price <= 0) {  // one working order per side
            ++stats_.rejects;
            send(report, EventType::Rejected, now, r.cl_id, r.instrument, r.side, r.price, r.qty, 0);
            return;
        }
        const OrderBook& book = book_of(r.instrument);
        o = Resting{.cl_id = r.cl_id, .price = r.price, .open = r.qty, .active = true};
        ++stats_.acks;
        report(InputEvent{now, kPaperIdBase + ++next_id_, r.cl_id, r.price, r.qty, r.qty, EventType::Ack, r.side,
                          r.instrument, 0});

        const bool marketable = r.side == Side::Buy ? book.has_ask() && book.best_ask() <= r.price
                                                    : book.has_bid() && book.best_bid() >= r.price;
        if (marketable) {
            take(report, o, r.instrument, r.side, book, now, true);
            if (o.active) {  // limit reached with quantity left: expire it
                o.active = false;
                ++stats_.ioc_remainders;
                send(report, EventType::Cancelled, now, r.cl_id, r.instrument, r.side, o.price, o.open, 0);
            }
            return;
        }
        // Passive: join the back of the queue at our price.
        o.queue_ahead = o.last_level = book.level_qty(r.side, r.price);
    }

    template <class Report>
    void fill(Report& report, Resting& o, InstrumentId i, Side side, Price price, Qty qty, Nanos now, bool taker) {
        if (qty <= 0) return;
        o.open -= qty;
        position_[i] += side == Side::Buy ? qty : -qty;
        ++stats_.fills;
        ++(taker ? stats_.taker_fills : stats_.maker_fills);
        report(InputEvent{now, ++exec_seq_, o.cl_id, price, qty, o.open, EventType::Fill, side, i,
                          taker ? kTakerFill : 0u});
        if (o.open == 0) o.active = false;
    }

    template <class Report>
    void send(Report& report, EventType t, Nanos now, OrderId cl, InstrumentId i, Side s, Price p, Qty q, Qty leaves) {
        report(InputEvent{now, ++exec_seq_, cl, p, q, leaves, t, s, i, 0});
    }

    PaperConfig cfg_;
    std::deque<Pending> inbound_;
    std::array<std::array<Resting, 2>, kMaxInstruments> orders_{};
    std::array<std::array<std::vector<Consumed>, 2>, kMaxInstruments> consumed_{};
    std::array<Qty, kMaxInstruments> position_{};
    Stats stats_{};
    OrderId next_id_{0};
    std::uint64_t exec_seq_{0};
};

}  // namespace cpeed
