#pragma once
#include <optional>
#include <thread>
#include "executor.hpp"

// Where cpeed_trader's orders go. PaperVenue fills against the live book without sending
// anything; BinanceVenue sends signed orders to the Binance testnet or to the real exchange.
namespace cpeed::trading {

class Venue {
public:
    virtual ~Venue() = default;
    virtual std::string name() const = 0;
    // Marketable limit IOC order. Must never be retried blindly: if the outcome is not
    // known, return Unknown and let the caller resolve it with lookup().
    virtual Execution place(const Plan& p, const std::string& client_id, const binance::SymbolRules& r) = 0;
    // Outcome of an order sent earlier (crash recovery, unknown status). NotFilled if the
    // exchange never saw it.
    virtual Execution lookup(const std::string& client_id, Side side, const binance::SymbolRules& r) = 0;
    // Free + locked balance of an asset, if the venue has an account.
    virtual std::optional<std::int64_t> balance(const std::string& asset) = 0;
};

// Public market data, shared by every mode.
class MarketData {
public:
    MarketData(binance::RestClient& rest, std::string symbol) : rest_(rest), symbol_(std::move(symbol)) {}

    bool rules(binance::SymbolRules& r) {
        const auto res = rest_.get("/api/v3/exchangeInfo", {{"symbol", symbol_}});
        return res.ok() && binance::parse_symbol_rules(res.body, symbol_, r);
    }
    bool top(binance::BookTop& t) {
        const auto res = rest_.get("/api/v3/ticker/bookTicker", {{"symbol", symbol_}});
        return res.ok() && binance::parse_book_ticker(res.body, t);
    }
    // Closed bars only (close time before the server's now), oldest first.
    bool closed_klines(const std::string& interval, std::int64_t start_ms, std::vector<binance::Kline>& out) {
        for (int page = 0; page < 100; ++page) {
            const auto res = rest_.get("/api/v3/klines", {{"symbol", symbol_}, {"interval", interval},
                                                          {"startTime", std::to_string(start_ms)}, {"limit", "1000"}});
            std::vector<binance::Kline> batch;
            if (!res.ok() || !binance::parse_klines(res.body, batch)) return false;
            const std::int64_t now = rest_.now_ms();
            for (const auto& k : batch)
                if (k.close_ms < now) out.push_back(k);
            if (batch.size() < 1000) return true;
            start_ms = batch.back().open_ms + 1;
        }
        return true;
    }
    binance::RestClient& rest() { return rest_; }

private:
    binance::RestClient& rest_;
    std::string symbol_;
};

// Simulated fills at the current best price (full size, taker fee), nothing sent.
class PaperVenue : public Venue {
public:
    PaperVenue(MarketData& md, double fee_bps) : md_(md), fee_bps_(fee_bps) {}
    std::string name() const override { return "paper"; }

    Execution place(const Plan& p, const std::string&, const binance::SymbolRules& r) override {
        binance::BookTop t;
        if (!md_.top(t)) return {Execution::Rejected, 0, 0, 0, 0, 0, "NO_PRICE", "could not read the book"};
        const std::int64_t px = p.side == Side::Buy ? t.ask_e8 : t.bid_e8;
        if (p.side == Side::Buy ? px > p.limit_e8 : px < p.limit_e8)
            return {Execution::NotFilled, 0, 0, 0, 0, 0, "EXPIRED", "price moved past the limit"};
        // Like Binance: buyers pay the fee in the base asset, sellers in the quote asset.
        binance::FillInfo f{px, p.qty_e8, 0, p.side == Side::Buy ? r.base : r.quote};
        f.commission_e8 = static_cast<std::int64_t>(std::llround(
            (p.side == Side::Buy ? static_cast<double>(p.qty_e8) : e8(px) * static_cast<double>(p.qty_e8)) * fee_bps_ / 1e4));
        Execution e = from_fills(p.side, {f}, r);
        e.status = "FILLED";
        return e;
    }
    Execution lookup(const std::string&, Side, const binance::SymbolRules&) override {
        return {Execution::NotFilled, 0, 0, 0, 0, 0, "NOT_FOUND", "paper orders do not survive a restart"};
    }
    std::optional<std::int64_t> balance(const std::string&) override { return std::nullopt; }

private:
    MarketData& md_;
    double fee_bps_;
};

// Signed orders on Binance (testnet or real, depending on the base URL and keys).
class BinanceVenue : public Venue {
public:
    BinanceVenue(binance::RestClient& rest, std::string symbol, std::string label)
        : rest_(rest), symbol_(std::move(symbol)), label_(std::move(label)) {}
    std::string name() const override { return label_; }

    Execution place(const Plan& p, const std::string& client_id, const binance::SymbolRules& r) override {
        const auto res = rest_.signed_request(
            "POST", "/api/v3/order",
            {{"symbol", symbol_}, {"side", p.side == Side::Buy ? "BUY" : "SELL"}, {"type", "LIMIT"},
             {"timeInForce", "IOC"}, {"quantity", format_e8(p.qty_e8)}, {"price", format_e8(p.limit_e8)},
             {"newClientOrderId", client_id}, {"newOrderRespType", "FULL"}});
        if (res.ok()) {
            binance::OrderReport o;
            if (!binance::parse_order(res.body, o)) return lookup_until_known(client_id, p.side, r, "unreadable order response");
            Execution e = from_fills(p.side, o.fills, r);
            e.status = o.status;
            if (o.fills.empty() && o.executed_qty_e8 > 0) return lookup_until_known(client_id, p.side, r, "no fill details");
            return e;
        }
        if (res.unknown) return lookup_until_known(client_id, p.side, r, res.describe());
        return {Execution::Rejected, 0, 0, 0, 0, 0, "REJECTED", res.describe()};
    }

    Execution lookup(const std::string& client_id, Side side, const binance::SymbolRules& r) override {
        const auto res = rest_.signed_request("GET", "/api/v3/order", {{"symbol", symbol_}, {"origClientOrderId", client_id}});
        if (!res.ok()) {
            if (res.code == -2013)  // "Order does not exist": it never reached the exchange
                return {Execution::NotFilled, 0, 0, 0, 0, 0, "NOT_FOUND", "order does not exist"};
            return {Execution::Unknown, 0, 0, 0, 0, 0, "UNKNOWN", res.describe()};
        }
        binance::OrderReport o;
        if (!binance::parse_order(res.body, o)) return {Execution::Unknown, 0, 0, 0, 0, 0, "UNKNOWN", "unreadable order"};
        if (o.status == "NEW" || o.status == "PARTIALLY_FILLED" || o.status == "PENDING_NEW")
            return {Execution::Unknown, 0, 0, 0, 0, 0, o.status, "order still working"};
        if (o.executed_qty_e8 == 0) return {Execution::NotFilled, 0, 0, 0, 0, 0, o.status, "nothing executed"};
        // Commissions are only in the trade list.
        const auto tr = rest_.signed_request("GET", "/api/v3/myTrades",
                                             {{"symbol", symbol_}, {"orderId", std::to_string(o.order_id)}});
        std::vector<binance::FillInfo> fills;
        if (!tr.ok() || !parse_trades(tr.body, fills))
            return {Execution::Unknown, 0, 0, 0, 0, 0, o.status, "could not read the order's trades: " + tr.describe()};
        Execution e = from_fills(side, fills, r);
        e.status = o.status;
        return e;
    }

    std::optional<std::int64_t> balance(const std::string& asset) override {
        const auto res = rest_.signed_request("GET", "/api/v3/account", {{"omitZeroBalances", "true"}});
        std::map<std::string, binance::Balance> b;
        if (!res.ok() || !binance::parse_account(res.body, b)) return std::nullopt;
        const auto it = b.find(asset);
        return it == b.end() ? 0 : it->second.free_e8 + it->second.locked_e8;
    }

    int lookup_attempts = 5;
    int lookup_wait_ms = 1000;

private:
    // GET /api/v3/myTrades: [{"price":"..","qty":"..","commission":"..","commissionAsset":"..",...},...]
    static bool parse_trades(std::string_view json, std::vector<binance::FillInfo>& out) {
        JsonReader j(json);
        if (!j.begin_array()) return false;
        while (j.next_element()) {
            binance::FillInfo f;
            if (!j.begin_object()) return false;
            for (std::string_view k; j.next_key(k);) {
                std::string_view v;
                std::int64_t n;
                if (k == "price" || k == "qty" || k == "commission") {
                    if (!j.string(v) || !parse_e8(v, n)) return false;
                    (k == "price" ? f.price_e8 : k == "qty" ? f.qty_e8 : f.commission_e8) = n;
                } else if (k == "commissionAsset") {
                    if (!j.string(v)) return false;
                    f.commission_asset = v;
                } else if (!j.skip()) {
                    return false;
                }
            }
            out.push_back(f);
        }
        return j.ok();
    }

    Execution lookup_until_known(const std::string& client_id, Side side, const binance::SymbolRules& r,
                                 const std::string& why) {
        // An order the exchange "does not know" right after a timeout may still be in flight,
        // so "not found" only counts once it has been seen twice in a row.
        Execution e{Execution::Unknown, 0, 0, 0, 0, 0, "UNKNOWN", why};
        int not_found = 0;
        for (int n = 0; n < lookup_attempts + 1; ++n) {
            std::this_thread::sleep_for(std::chrono::milliseconds(lookup_wait_ms));
            e = lookup(client_id, side, r);
            if (e.kind == Execution::NotFilled && e.status == "NOT_FOUND") {
                if (++not_found >= 2) break;
                e.kind = Execution::Unknown;
                continue;
            }
            not_found = 0;
            if (e.kind != Execution::Unknown) break;
        }
        if (e.kind == Execution::Unknown) e.detail = why + "; still unknown: " + e.detail;
        return e;
    }

    binance::RestClient& rest_;
    std::string symbol_, label_;
};

}  // namespace cpeed::trading
