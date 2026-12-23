#pragma once
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include "../binance/rest.hpp"
#include "../net/http.hpp"
#include "executor.hpp"

// Records and alerts for cpeed_trader: an append-only trade journal (the audit trail and
// the input for tax records) and optional Telegram messages.
namespace cpeed::trading {

// One CSV row per order that executed. Written *before* the state file records the fill,
// so a crash can at worst repeat a row (same client_id, easy to drop), never lose one.
class TradeJournal {
public:
    static constexpr const char* kHeader =
        "utc_time,unix_ms,mode,symbol,side,client_id,status,filled_qty,net_base,net_quote,avg_price,fee_quote,"
        "fees_other_asset,held_after,reason";

    explicit TradeJournal(std::string path) : path_(std::move(path)) {}

    void record(std::int64_t now_ms, const State& st, Side side, const std::string& client_id, const Execution& e,
                const std::string& reason) {
        if (path_.empty() || e.base_e8 == 0) return;
        const bool fresh = !std::filesystem::exists(path_) || std::filesystem::file_size(path_) == 0;
        std::ofstream f(path_, std::ios::app);
        if (!f) throw std::runtime_error("cannot write trade journal " + path_);
        if (fresh) f << kHeader << "\n";
        const double avg = e.gross_base_e8 > 0 ? e8(e.traded_quote_e8) / e8(e.gross_base_e8) : 0;
        char buf[512];
        std::snprintf(buf, sizeof buf, "%s,%lld,%s,%s,%s,%s,%s,%s,%s,%s,%.8f,%s,%lld,%s,", utc(now_ms).c_str(),
                      static_cast<long long>(now_ms), st.mode.c_str(), st.symbol.c_str(),
                      side == Side::Buy ? "BUY" : "SELL", client_id.c_str(), e.status.c_str(),
                      format_e8(e.gross_base_e8).c_str(), format_e8(e.base_e8).c_str(), format_e8(e.quote_e8).c_str(), avg,
                      format_e8(e.fee_quote_e8).c_str(), static_cast<long long>(e.fees_other),
                      format_e8(st.managed_qty_e8 + e.base_e8).c_str());
        f << buf << csv_field(reason) << "\n";
        f.flush();
        if (!f) throw std::runtime_error("cannot write trade journal " + path_);
    }

    static std::string utc(std::int64_t ms) {
        const std::time_t s = static_cast<std::time_t>(ms / 1000);
        std::tm tm{};
        gmtime_r(&s, &tm);
        char buf[32];
        std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
        return buf;
    }

private:
    static std::string csv_field(const std::string& s) {
        if (s.find_first_of(",\"\n") == std::string::npos) return s;
        std::string out = "\"";
        for (char c : s) out += c == '"' ? std::string("\"\"") : std::string(1, c == '\n' ? ' ' : c);
        return out + "\"";
    }

    std::string path_;
};

// Telegram alerts: set TELEGRAM_BOT_TOKEN and TELEGRAM_CHAT_ID (see docs/TRADING.md).
// Failures are reported without the URL, which contains the token, and never stop trading.
class Notifier {
public:
    static Notifier from_env() {
        Notifier n;
        const char* t = std::getenv("TELEGRAM_BOT_TOKEN");
        const char* c = std::getenv("TELEGRAM_CHAT_ID");
        const char* u = std::getenv("TELEGRAM_API_URL");  // tests point this at a fake
        if (t && c && *t && *c) {
            n.token_ = t;
            n.chat_ = c;
            n.base_ = u && *u ? u : "https://api.telegram.org";
        }
        return n;
    }
    bool enabled() const { return !token_.empty(); }

    void send(const std::string& text) {
        if (!enabled()) return;
        int status = 0;
        try {
            const auto r = net::http_request("POST", base_ + "/bot" + token_ + "/sendMessage", {},
                                             "chat_id=" + binance::url_encode(chat_) + "&text=" + binance::url_encode(text),
                                             10'000);
            status = r.status;
        } catch (const std::exception&) {
            status = 0;
        }
        if (status != 200) std::fprintf(stderr, "telegram alert not delivered (HTTP %d)\n", status);
    }

private:
    std::string token_, chat_, base_;
};

}  // namespace cpeed::trading
