#pragma once
#include <openssl/hmac.h>
#include <chrono>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>
#include "../decimal.hpp"
#include "../json_reader.hpp"
#include "../net/http.hpp"
#include "../types.hpp"

// Binance Spot REST API: signed requests (HMAC-SHA256), clock sync, and parsers for the
// account, order, ticker, kline and exchange-filter responses used by cpeed_trader.
namespace cpeed::binance {

inline std::string hmac_sha256_hex(const std::string& key, const std::string& data) {
    unsigned char out[32];
    unsigned int len = 0;
    HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), reinterpret_cast<const unsigned char*>(data.data()),
         data.size(), out, &len);
    static const char* hex = "0123456789abcdef";
    std::string s(2 * len, '0');
    for (unsigned i = 0; i < len; ++i) {
        s[2 * i] = hex[out[i] >> 4];
        s[2 * i + 1] = hex[out[i] & 15];
    }
    return s;
}

inline std::string url_encode(std::string_view v) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : v) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

// API credentials, read from the environment so they never appear on a command line,
// in a log or in a file written by cpeed.
struct Credentials {
    std::string key, secret;
    bool empty() const { return key.empty() || secret.empty(); }
    static Credentials from_env(const char* key_var, const char* secret_var) {
        Credentials c;
        if (const char* k = std::getenv(key_var)) c.key = k;
        if (const char* s = std::getenv(secret_var)) c.secret = s;
        return c;
    }
};

struct ApiResult {
    int http{};           // 0 if no response
    int code{};           // Binance error code (negative), 0 if none
    std::string msg;      // Binance error message
    std::string body;
    bool unknown{false};  // the request may have executed: find out before retrying
    int retry_after{};
    bool ok() const { return http == 200; }
    std::string describe() const {
        if (unknown) return "no definite answer (" + msg + ")";
        return "HTTP " + std::to_string(http) + (code ? " code " + std::to_string(code) : "") + (msg.empty() ? "" : ": " + msg);
    }
};

using Params = std::vector<std::pair<std::string, std::string>>;

inline std::string query_string(const Params& p) {
    std::string q;
    for (const auto& [k, v] : p) {
        if (!q.empty()) q += '&';
        q += k + "=" + url_encode(v);
    }
    return q;
}

class RestClient {
public:
    RestClient(std::string base_url, Credentials creds = {}) : base_(std::move(base_url)), creds_(std::move(creds)) {
        while (!base_.empty() && base_.back() == '/') base_.pop_back();
    }

    // Public endpoint (no key, no signature). Retries 429/418/5xx and network errors a few times.
    ApiResult get(const std::string& path, const Params& params = {}) {
        const std::string url = base_ + path + (params.empty() ? "" : "?" + query_string(params));
        return with_retries([&] { return send("GET", url, {}); }, true);
    }

    // Signed endpoint. Reads (GET) are retried; writes (POST/DELETE) are retried only when the
    // server definitely did not execute them (HTTP 429 rate limit before the matching engine).
    ApiResult signed_request(const std::string& method, const std::string& path, Params params) {
        if (creds_.empty()) return {0, 0, "no API credentials", {}, false, 0};
        return with_retries(
            [&] {
                Params p = params;
                p.emplace_back("recvWindow", "5000");
                p.emplace_back("timestamp", std::to_string(now_ms()));
                std::string q = query_string(p);
                q += "&signature=" + hmac_sha256_hex(creds_.secret, q);
                return send(method, base_ + path + "?" + q, {"X-MBX-APIKEY: " + creds_.key});
            },
            method == "GET");
    }

    // Measures the offset between the server clock and ours (signed requests carry the
    // server's notion of now, so a drifting local clock does not get them rejected).
    bool sync_time() {
        const auto t0 = local_ms();
        const ApiResult r = get("/api/v3/time");
        const auto t1 = local_ms();
        if (!r.ok()) return false;
        JsonReader j(r.body);
        std::int64_t server = 0;
        if (!j.begin_object()) return false;
        for (std::string_view k; j.next_key(k);)
            if (k == "serverTime") j.integer(server);
            else j.skip();
        if (!j.ok() || server == 0) return false;
        offset_ms_ = server - (t0 + t1) / 2;
        return true;
    }

    std::int64_t now_ms() const { return local_ms() + offset_ms_; }
    std::int64_t offset_ms() const { return offset_ms_; }
    const std::string& base() const { return base_; }
    int retry_sleep_ms = 1000;  // multiplied by attempt; tests shorten it

private:
    static std::int64_t local_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    template <class F>
    ApiResult with_retries(F&& attempt, bool idempotent) {
        ApiResult r;
        for (int n = 1; n <= 4; ++n) {
            r = attempt();
            const bool rate_limited = r.http == 429 || r.http == 418;
            const bool transient = r.http >= 500 || r.http == 0;
            if (r.ok() || !(rate_limited || (idempotent && transient))) return r;
            if (r.http == 418) return r;  // IP banned for ignoring 429s: stop, do not dig deeper
            const int wait_ms = r.retry_after > 0 ? r.retry_after * 1000 : retry_sleep_ms * n;
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(wait_ms, 60'000)));
        }
        return r;
    }

    ApiResult send(const std::string& method, const std::string& url, const std::vector<std::string>& headers) {
        ApiResult r;
        try {
            const net::HttpResponse h = net::http_request(method, url, headers);
            r.http = h.status;
            r.body = h.body;
            r.retry_after = h.retry_after;
            if (h.status != 200) parse_error(h.body, r);
            // -1007: "Timeout waiting for response from backend server. Send status unknown;
            // execution status unknown." 5xx in general: the request may have been processed.
            if (method != "GET" && (r.code == -1007 || h.status >= 500)) r.unknown = true;
        } catch (const net::HttpError& e) {
            r.msg = e.what();
            r.unknown = method != "GET" && e.maybe_sent;
        } catch (const net::NetError& e) {
            r.msg = e.what();  // could not connect: nothing was sent
        }
        return r;
    }

    static void parse_error(const std::string& body, ApiResult& r) {
        JsonReader j(body);
        if (!j.begin_object()) return;
        for (std::string_view k; j.next_key(k);) {
            std::string_view s;
            std::int64_t c;
            if (k == "code" && j.integer(c)) r.code = static_cast<int>(c);
            else if (k == "msg" && j.string(s)) r.msg = std::string(s);
            else j.skip();
        }
    }

    std::string base_;
    Credentials creds_;
    std::int64_t offset_ms_{0};
};

// ---- response parsers ---------------------------------------------------------------

struct SymbolRules {
    std::string symbol, base, quote, status;
    std::int64_t tick_e8{}, step_e8{}, min_qty_e8{}, max_qty_e8{}, min_notional_e8{};
};

inline bool parse_symbol_rules(std::string_view json, std::string_view symbol, SymbolRules& out) {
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
            SymbolRules s;
            if (!r.begin_object()) return false;
            for (std::string_view k; r.next_key(k);) {
                std::string_view v;
                if (k == "symbol" || k == "baseAsset" || k == "quoteAsset" || k == "status") {
                    if (!r.string(v)) return false;
                    (k == "symbol" ? s.symbol : k == "baseAsset" ? s.base : k == "quoteAsset" ? s.quote : s.status) = v;
                } else if (k == "filters") {
                    if (!r.begin_array()) return false;
                    while (r.next_element()) {
                        std::string_view type;
                        std::map<std::string, std::string, std::less<>> f;
                        if (!r.begin_object()) return false;
                        for (std::string_view fk; r.next_key(fk);) {
                            if (fk == "filterType") {
                                if (!r.string(type)) return false;
                                continue;
                            }
                            // Values may be strings, numbers or booleans: keep the strings.
                            const auto start = r.position();
                            if (!r.skip()) return false;
                            const std::string_view raw = json.substr(start, r.position() - start);
                            if (raw.size() >= 2 && raw.front() == '"') f[std::string(fk)] = std::string(raw.substr(1, raw.size() - 2));
                        }
                        auto num = [&](const char* name, std::int64_t& dst) {
                            auto it = f.find(name);
                            if (it != f.end()) parse_e8(it->second, dst);
                        };
                        if (type == "PRICE_FILTER") num("tickSize", s.tick_e8);
                        if (type == "LOT_SIZE") {
                            num("stepSize", s.step_e8);
                            num("minQty", s.min_qty_e8);
                            num("maxQty", s.max_qty_e8);
                        }
                        if (type == "NOTIONAL" || type == "MIN_NOTIONAL") num("minNotional", s.min_notional_e8);
                    }
                } else if (!r.skip()) {
                    return false;
                }
            }
            if (s.symbol == symbol && s.tick_e8 > 0 && s.step_e8 > 0) {
                out = s;
                found = true;
            }
        }
    }
    return r.ok() && found;
}

struct BookTop {
    std::int64_t bid_e8{}, bid_qty_e8{}, ask_e8{}, ask_qty_e8{};
};

inline bool parse_book_ticker(std::string_view json, BookTop& t) {
    JsonReader r(json);
    if (!r.begin_object()) return false;
    for (std::string_view k; r.next_key(k);) {
        std::string_view v;
        if (k == "bidPrice" || k == "bidQty" || k == "askPrice" || k == "askQty") {
            if (!r.string(v)) return false;
            std::int64_t x;
            if (!parse_e8(v, x)) return false;
            (k == "bidPrice" ? t.bid_e8 : k == "bidQty" ? t.bid_qty_e8 : k == "askPrice" ? t.ask_e8 : t.ask_qty_e8) = x;
        } else if (!r.skip()) {
            return false;
        }
    }
    return r.ok() && t.bid_e8 > 0 && t.ask_e8 >= t.bid_e8;
}

struct Kline {
    std::int64_t open_ms{}, close_ms{};
    std::int64_t open_e8{}, high_e8{}, low_e8{}, close_e8{}, volume_e8{};
};

// GET /api/v3/klines: [[openTime,"open","high","low","close","volume",closeTime,...],...]
inline bool parse_klines(std::string_view json, std::vector<Kline>& out) {
    JsonReader r(json);
    if (!r.begin_array()) return false;
    while (r.next_element()) {
        Kline k;
        std::string_view o, h, l, c, v;
        if (!r.begin_array() || !r.next_element() || !r.integer(k.open_ms) || !r.next_element() || !r.string(o) ||
            !r.next_element() || !r.string(h) || !r.next_element() || !r.string(l) || !r.next_element() ||
            !r.string(c) || !r.next_element() || !r.string(v) || !r.next_element() || !r.integer(k.close_ms))
            return false;
        while (r.next_element())
            if (!r.skip()) return false;
        if (!parse_e8(o, k.open_e8) || !parse_e8(h, k.high_e8) || !parse_e8(l, k.low_e8) || !parse_e8(c, k.close_e8) ||
            !parse_e8(v, k.volume_e8))
            return false;
        out.push_back(k);
    }
    return r.ok();
}

struct FillInfo {
    std::int64_t price_e8{}, qty_e8{}, commission_e8{};
    std::string commission_asset;
};

struct OrderReport {
    std::string status, client_id;
    std::uint64_t order_id{};
    std::int64_t orig_qty_e8{}, executed_qty_e8{}, cum_quote_e8{};
    std::vector<FillInfo> fills;  // only in FULL responses to new orders
};

// New-order (FULL/RESULT) and query-order responses.
inline bool parse_order(std::string_view json, OrderReport& o) {
    JsonReader r(json);
    if (!r.begin_object()) return false;
    for (std::string_view k; r.next_key(k);) {
        std::string_view v;
        std::int64_t n;
        if (k == "status" || k == "clientOrderId") {
            if (!r.string(v)) return false;
            (k == "status" ? o.status : o.client_id) = v;
        } else if (k == "orderId") {
            if (!r.integer(n)) return false;
            o.order_id = static_cast<std::uint64_t>(n);
        } else if (k == "origQty" || k == "executedQty" || k == "cummulativeQuoteQty") {
            if (!r.string(v) || !parse_e8(v, n)) return false;
            (k == "origQty" ? o.orig_qty_e8 : k == "executedQty" ? o.executed_qty_e8 : o.cum_quote_e8) = n;
        } else if (k == "fills") {
            if (!r.begin_array()) return false;
            while (r.next_element()) {
                FillInfo f;
                if (!r.begin_object()) return false;
                for (std::string_view fk; r.next_key(fk);) {
                    std::string_view fv;
                    if (fk == "price" || fk == "qty" || fk == "commission") {
                        if (!r.string(fv) || !parse_e8(fv, n)) return false;
                        (fk == "price" ? f.price_e8 : fk == "qty" ? f.qty_e8 : f.commission_e8) = n;
                    } else if (fk == "commissionAsset") {
                        if (!r.string(fv)) return false;
                        f.commission_asset = fv;
                    } else if (!r.skip()) {
                        return false;
                    }
                }
                o.fills.push_back(f);
            }
        } else if (!r.skip()) {
            return false;
        }
    }
    return r.ok() && !o.status.empty();
}

struct Balance {
    std::int64_t free_e8{}, locked_e8{};
};

inline bool parse_account(std::string_view json, std::map<std::string, Balance>& out) {
    JsonReader r(json);
    if (!r.begin_object()) return false;
    for (std::string_view k; r.next_key(k);) {
        if (k != "balances") {
            if (!r.skip()) return false;
            continue;
        }
        if (!r.begin_array()) return false;
        while (r.next_element()) {
            std::string asset;
            Balance b;
            if (!r.begin_object()) return false;
            for (std::string_view bk; r.next_key(bk);) {
                std::string_view v;
                if (bk == "asset") {
                    if (!r.string(v)) return false;
                    asset = v;
                } else if (bk == "free" || bk == "locked") {
                    if (!r.string(v)) return false;
                    if (!parse_e8(v, bk == "free" ? b.free_e8 : b.locked_e8)) return false;
                } else if (!r.skip()) {
                    return false;
                }
            }
            out[asset] = b;
        }
    }
    return r.ok();
}

}  // namespace cpeed::binance
