#pragma once
#include <string>
#include <string_view>
#include <vector>
#include "../decimal.hpp"
#include "../json_reader.hpp"
#include "../types.hpp"

// Binance Spot public market data: diff depth stream, trade stream, REST depth
// snapshot and exchangeInfo. Prices and quantities arrive as decimal strings and are
// converted exactly to integer ticks and lots (a message that does not convert exactly
// is rejected, never rounded).
namespace cpeed::binance {

struct SymbolInfo {
    std::string symbol;       // upper case, as Binance returns it
    std::string base_asset, quote_asset;
    std::int64_t tick_e8{};   // PRICE_FILTER tickSize * 1e8
    std::int64_t step_e8{};   // LOT_SIZE stepSize * 1e8
};

struct Scale {
    std::int64_t tick_e8{1};
    std::int64_t step_e8{1};

    bool price(std::string_view s, Price& out) const { return convert(s, tick_e8, out); }
    bool qty(std::string_view s, Qty& out) const { return convert(s, step_e8, out); }
    std::int64_t price_e8(Price ticks) const { return ticks * tick_e8; }
    std::int64_t qty_e8(Qty lots) const { return lots * step_e8; }

private:
    static bool convert(std::string_view s, std::int64_t unit, std::int64_t& out) {
        std::int64_t v;
        if (!parse_e8(s, v) || v < 0 || v % unit != 0) return false;
        out = v / unit;
        return true;
    }
};

struct Level {
    Price price;  // ticks
    Qty qty;      // lots; 0 removes the level
};

struct DepthUpdate {
    std::uint64_t first_id{};  // U
    std::uint64_t last_id{};   // u
    Nanos event_ns{};          // E, converted from milliseconds
    std::vector<Level> bids, asks;
};

struct Trade {
    std::uint64_t id{};
    Price price{};
    Qty qty{};
    bool buyer_is_maker{};  // true: the aggressor sold
    Nanos event_ns{}, trade_ns{};
};

struct Snapshot {
    std::uint64_t last_update_id{};
    std::vector<Level> bids, asks;
};

namespace detail {
inline bool levels(JsonReader& r, const Scale& sc, std::vector<Level>& out) {
    out.clear();
    if (!r.begin_array()) return false;
    while (r.next_element()) {
        std::string_view p, q;
        if (!r.begin_array() || !r.next_element() || !r.string(p) || !r.next_element() || !r.string(q))
            return false;
        while (r.next_element())  // tolerate extra fields
            if (!r.skip()) return false;
        Level l;
        if (!sc.price(p, l.price) || !sc.qty(q, l.qty)) return false;
        out.push_back(l);
    }
    return r.ok();
}

inline bool millis(JsonReader& r, Nanos& out) {
    std::uint64_t ms;
    if (!r.unsigned_integer(ms)) return false;
    out = ms * 1'000'000;
    return true;
}
}  // namespace detail

// Combined-stream wrapper: {"stream":"btcusdt@depth@100ms","data":{...}}.
inline bool parse_envelope(std::string_view msg, std::string_view& stream, std::string_view& data) {
    JsonReader r(msg);
    stream = data = {};
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        if (key == "stream") {
            if (!r.string(stream)) return false;
        } else if (key == "data") {
            const auto start = r.position();
            if (!r.skip()) return false;
            data = msg.substr(start, r.position() - start);
        } else if (!r.skip()) {
            return false;
        }
    }
    return r.ok() && !stream.empty() && !data.empty();
}

inline bool parse_depth_update(std::string_view json, const Scale& sc, DepthUpdate& u) {
    JsonReader r(json);
    bool have_first = false, have_last = false;
    u.bids.clear();
    u.asks.clear();
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        if (key == "U") good = have_first = r.unsigned_integer(u.first_id);
        else if (key == "u") good = have_last = r.unsigned_integer(u.last_id);
        else if (key == "E") good = detail::millis(r, u.event_ns);
        else if (key == "b") good = detail::levels(r, sc, u.bids);
        else if (key == "a") good = detail::levels(r, sc, u.asks);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_first && have_last && u.first_id <= u.last_id;
}

inline bool parse_trade(std::string_view json, const Scale& sc, Trade& t) {
    JsonReader r(json);
    bool have_p = false, have_q = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        std::string_view s;
        if (key == "t") good = r.unsigned_integer(t.id);
        else if (key == "p") good = have_p = r.string(s) && sc.price(s, t.price);
        else if (key == "q") good = have_q = r.string(s) && sc.qty(s, t.qty);
        else if (key == "m") good = r.boolean(t.buyer_is_maker);
        else if (key == "E") good = detail::millis(r, t.event_ns);
        else if (key == "T") good = detail::millis(r, t.trade_ns);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_p && have_q;
}

// GET /api/v3/depth response.
inline bool parse_snapshot(std::string_view json, const Scale& sc, Snapshot& s) {
    JsonReader r(json);
    bool have_id = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        bool good = true;
        if (key == "lastUpdateId") good = have_id = r.unsigned_integer(s.last_update_id);
        else if (key == "bids") good = detail::levels(r, sc, s.bids);
        else if (key == "asks") good = detail::levels(r, sc, s.asks);
        else good = r.skip();
        if (!good) return false;
    }
    return r.ok() && have_id;
}

// GET /api/v3/exchangeInfo?symbol=X response; finds `symbol` (upper case).
inline bool parse_exchange_info(std::string_view json, std::string_view symbol, SymbolInfo& out) {
    JsonReader r(json);
    bool found = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        if (key != "symbols") {
            if (!r.skip()) return false;
            continue;
        }
        if (!r.begin_array()) return false;
        while (r.next_element()) {
            SymbolInfo info;
            if (!r.begin_object()) return false;
            for (std::string_view k; r.next_key(k);) {
                std::string_view v;
                if (k == "symbol" || k == "baseAsset" || k == "quoteAsset") {
                    if (!r.string(v)) return false;
                    (k == "symbol" ? info.symbol : k == "baseAsset" ? info.base_asset : info.quote_asset) = v;
                } else if (k == "filters") {
                    if (!r.begin_array()) return false;
                    while (r.next_element()) {
                        std::string_view type, tick, step;
                        if (!r.begin_object()) return false;
                        for (std::string_view fk; r.next_key(fk);) {
                            if (fk == "filterType") { if (!r.string(type)) return false; }
                            else if (fk == "tickSize") { if (!r.string(tick)) return false; }
                            else if (fk == "stepSize") { if (!r.string(step)) return false; }
                            else if (!r.skip()) return false;
                        }
                        if (type == "PRICE_FILTER" && !parse_e8(tick, info.tick_e8)) return false;
                        if (type == "LOT_SIZE" && !parse_e8(step, info.step_e8)) return false;
                    }
                } else if (!r.skip()) {
                    return false;
                }
            }
            if (info.symbol == symbol && info.tick_e8 > 0 && info.step_e8 > 0) {
                out = info;
                found = true;
            }
        }
    }
    return r.ok() && found;
}

// GET /api/v3/ticker/price?symbol=X response: {"symbol":"BTCUSDT","price":"97000.01"}.
inline bool parse_ticker_price(std::string_view json, std::int64_t& price_e8) {
    JsonReader r(json);
    bool found = false;
    if (!r.begin_object()) return false;
    for (std::string_view key; r.next_key(key);) {
        std::string_view v;
        if (key == "price") found = r.string(v) && parse_e8(v, price_e8);
        else if (!r.skip()) return false;
    }
    return r.ok() && found && price_e8 > 0;
}

}  // namespace cpeed::binance
