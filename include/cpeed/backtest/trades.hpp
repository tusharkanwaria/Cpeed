#pragma once
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>
#include "../binance/setup.hpp"
#include "../pipeline.hpp"

// Backtests on Binance's free historical trade files (data.binance.vision):
//   trades:    id,price,qty,quoteQty,time,isBuyerMaker,isBestMatch
//   aggTrades: aggId,price,qty,firstId,lastId,time,isBuyerMaker,isBestMatch
// Timestamps are milliseconds, or microseconds in newer files; both are accepted.
//
// There is no historical spot order book, so the book is synthesised from the tape:
// after an aggressive buy at p the ask is p and the bid p - spread (mirror for sells),
// each with `depth` lots. Taker fills therefore cost the spread; maker fills happen only
// when trades go through our price (the synthetic queue ahead is too deep to reach).
// Run the paper exchange with fill_on_cross = false: a synthetic quote moving onto our
// price is not evidence that anyone traded with us.
// Good for strategies that trade on minutes-to-hours moves; not for queue-sensitive
// market making, which needs recorded order book data.
namespace cpeed::backtest {

struct TradeRow {
    std::uint64_t id;
    std::int64_t price_e8, qty_e8;
    Nanos t;
    bool buyer_is_maker;
};

inline bool parse_uint(std::string_view s, std::uint64_t& out) {
    if (s.empty() || s.size() > 19) return false;
    out = 0;
    for (const char c : s) {
        if (c < '0' || c > '9') return false;
        out = out * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return true;
}

inline std::vector<TradeRow> load_trades_csv(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (!f) throw std::runtime_error("cannot open " + path);
    std::vector<TradeRow> rows;
    char line[512];
    std::size_t lineno = 0;
    while (std::fgets(line, sizeof line, f)) {
        ++lineno;
        std::vector<std::string_view> cols;
        std::string_view s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
        if (s.empty()) continue;
        for (std::size_t start = 0;;) {
            const auto c = s.find(',', start);
            cols.push_back(s.substr(start, c == std::string_view::npos ? std::string_view::npos : c - start));
            if (c == std::string_view::npos) break;
            start = c + 1;
        }
        if (lineno == 1 && !cols.empty() && !cols[0].empty() && (cols[0][0] < '0' || cols[0][0] > '9'))
            continue;  // header
        std::size_t tcol, mcol;
        if (cols.size() == 7) tcol = 4, mcol = 5;       // trades
        else if (cols.size() == 8) tcol = 5, mcol = 6;  // aggTrades
        else {
            std::fclose(f);
            throw std::runtime_error(path + ":" + std::to_string(lineno) + ": expected 7 or 8 columns");
        }
        TradeRow r{};
        std::uint64_t time = 0;
        if (!parse_e8(cols[1], r.price_e8) || !parse_e8(cols[2], r.qty_e8) || !parse_uint(cols[0], r.id) ||
            !parse_uint(cols[tcol], time)) {
            std::fclose(f);
            throw std::runtime_error(path + ":" + std::to_string(lineno) + ": bad number");
        }
        r.t = time > 100'000'000'000'000ull ? time * 1000 : time * 1'000'000;  // us or ms
        r.buyer_is_maker = cols[mcol] == "true" || cols[mcol] == "True" || cols[mcol] == "1";
        rows.push_back(r);
    }
    std::fclose(f);
    return rows;
}

// Binance klines (candles): open_time,open,high,low,close,volume,close_time,...
//
// KlinePath::OpenClose (default): each bar becomes two trades, at the open (bar start)
// and the close (bar end). Nothing here is known before it happens.
// KlinePath::Ohlc: four trades, open -> low -> high -> close for bars that closed up
// (high first for down bars). This is the common textbook convention, and it LOOKS AHEAD:
// the order of the extremes is chosen using the close. A dip-buying strategy then buys
// the exact low of every up bar. Kept only to demonstrate that bias (see the test that guards against it).
//
// Upticks are buyer-initiated, downticks seller-initiated; volume is split evenly.
enum class KlinePath { OpenClose, Ohlc };

// Appends one bar's synthetic trades (see above). Times in ns; prices and volume x1e8.
inline void append_kline(std::vector<TradeRow>& rows, std::uint64_t& id, Nanos t0, Nanos t1, std::int64_t o,
                         std::int64_t h, std::int64_t l, std::int64_t cl, std::int64_t vol,
                         KlinePath mode = KlinePath::OpenClose) {
    const Nanos span = t1 > t0 ? t1 - t0 : 60'000'000'000ull;
    const bool up = cl >= o;
    const std::int64_t ohlc_px[4] = {o, up ? l : h, up ? h : l, cl};
    const Nanos ohlc_at[4] = {t0, t0 + span / 4, t0 + span / 2, t1 - 1};
    const std::int64_t oc_px[2] = {o, cl};
    const Nanos oc_at[2] = {t0, t1 - 1};
    const bool ohlc = mode == KlinePath::Ohlc;
    const int n = ohlc ? 4 : 2;
    std::int64_t prev = rows.empty() ? o : rows.back().price_e8;
    for (int k = 0; k < n; ++k) {
        const std::int64_t px = ohlc ? ohlc_px[k] : oc_px[k];
        const bool buyer_maker = px < prev || (px == prev && k % 2);
        rows.push_back({++id, px, vol / n, ohlc ? ohlc_at[k] : oc_at[k], buyer_maker});
        prev = px;
    }
}

inline std::vector<TradeRow> load_klines_csv(const std::string& path, KlinePath mode = KlinePath::OpenClose) {
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (!f) throw std::runtime_error("cannot open " + path);
    std::vector<TradeRow> rows;
    char line[512];
    std::size_t lineno = 0;
    std::uint64_t id = 0;
    while (std::fgets(line, sizeof line, f)) {
        ++lineno;
        std::string_view s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
        if (s.empty()) continue;
        std::vector<std::string_view> c;
        for (std::size_t start = 0;;) {
            const auto k = s.find(',', start);
            c.push_back(s.substr(start, k == std::string_view::npos ? std::string_view::npos : k - start));
            if (k == std::string_view::npos) break;
            start = k + 1;
        }
        if (lineno == 1 && !c.empty() && !c[0].empty() && (c[0][0] < '0' || c[0][0] > '9')) continue;
        std::uint64_t open_t = 0, close_t = 0;
        std::int64_t o, h, l, cl, vol;
        if (c.size() < 7 || !parse_uint(c[0], open_t) || !parse_e8(c[1], o) || !parse_e8(c[2], h) ||
            !parse_e8(c[3], l) || !parse_e8(c[4], cl) || !parse_e8(c[5], vol) || !parse_uint(c[6], close_t)) {
            std::fclose(f);
            throw std::runtime_error(path + ":" + std::to_string(lineno) + ": not a kline row");
        }
        const Nanos scale = open_t > 100'000'000'000'000ull ? 1000 : 1'000'000;  // us or ms
        append_kline(rows, id, open_t * scale, (close_t + 1) * scale, o, h, l, cl, vol, mode);
    }
    std::fclose(f);
    return rows;
}

template <class EngineT>
class TradeTape {
public:
    struct Stats {
        std::uint64_t trades{}, off_tick{}, recentres{};
    };

    TradeTape(const binance::Symbol& sym, Pipeline<EngineT>& pipe, Price spread_ticks = 1, Qty depth = Qty{1} << 40)
        : sym_(sym), pipe_(pipe), spread_(spread_ticks), depth_(depth) {}

    void on_trade(const TradeRow& r) {
        ++stats_.trades;
        if (r.price_e8 % sym_.scale.tick_e8 || r.qty_e8 % sym_.scale.step_e8) ++stats_.off_tick;
        const Price p = r.price_e8 / sym_.scale.tick_e8;
        const Qty q = r.qty_e8 / sym_.scale.step_e8;
        if (p <= spread_) return;
        const Side aggressor = r.buyer_is_maker ? Side::Sell : Side::Buy;
        // The trade happens against the book as it was; the book then moves to reflect it.
        // Orders the engine sends in reaction can only meet later trades.
        if (q > 0 && ready_) pipe_.trade(0, p, q, aggressor, r.id, r.t);
        pipe_.advance_to(r.t);
        const Price bid = aggressor == Side::Buy ? p - spread_ : p;
        const Price ask = aggressor == Side::Buy ? p : p + spread_;
        move_book(bid, ask, r.t);
    }

    const Stats& stats() const { return stats_; }

private:
    void move_book(Price bid, Price ask, Nanos t) {
        constexpr Price window = static_cast<Price>(OrderBook::kLevels);
        auto ev = [&](EventType type, Side side, OrderId id, Price price, std::uint32_t flags) {
            pipe_.emit(InputEvent{t, 0, id, price, depth_, 0, type, side, 0, flags});
        };
        if (!ready_ || bid < base_ + window / 8 || ask >= base_ + window - window / 8) {
            if (ready_) ++stats_.recentres;
            base_ = (bid + ask) / 2 - window / 2;
            InputEvent reset{};
            reset.type = EventType::BookReset;
            reset.price = base_;
            reset.ts = t;
            pipe_.emit(reset);
            bid_id_ = ++next_id_;
            ask_id_ = ++next_id_;
            ev(EventType::SnapshotOrder, Side::Buy, bid_id_, bid, 0);
            ev(EventType::SnapshotOrder, Side::Sell, ask_id_, ask, 0);
            InputEvent ready{};
            ready.type = EventType::BookReady;
            ready.ts = t;
            pipe_.emit(ready);
            bid_ = bid;
            ask_ = ask;
            ready_ = true;
        } else if (bid != bid_ || ask != ask_) {
            // Remove both levels, then add the new ones: never crossed, one batch.
            ev(EventType::MdReduce, Side::Buy, bid_id_, bid_, kMoreInBatch);
            ev(EventType::MdReduce, Side::Sell, ask_id_, ask_, kMoreInBatch);
            bid_id_ = ++next_id_;
            ask_id_ = ++next_id_;
            ev(EventType::MdAdd, Side::Buy, bid_id_, bid, kMoreInBatch);
            ev(EventType::MdAdd, Side::Sell, ask_id_, ask, 0);
            bid_ = bid;
            ask_ = ask;
        }
        pipe_.drain();
    }

    binance::Symbol sym_;
    Pipeline<EngineT>& pipe_;
    Price spread_;
    Qty depth_;
    bool ready_{false};
    Price base_{}, bid_{}, ask_{};
    OrderId bid_id_{}, ask_id_{}, next_id_{0};
    Stats stats_;
};

}  // namespace cpeed::backtest
