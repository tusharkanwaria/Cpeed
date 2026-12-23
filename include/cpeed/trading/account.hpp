#pragma once
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include "journal.hpp"
#include "venue.hpp"

// One traded symbol of cpeed_trader: exchange rules, the state file, crash recovery,
// order execution with exactly-once bookkeeping, the trade journal, alerts and halts.
// Used once by the single-strategy mode and once per coin by the target-weights mode.
namespace cpeed::trading {

template <class... A>
void tlog(const binance::RestClient& rest, const char* fmt, A... args) {
    std::printf("[%s UTC] ", TradeJournal::utc(rest.now_ms()).c_str());
    if constexpr (sizeof...(args) == 0) std::fputs(fmt, stdout);
    else std::printf(fmt, args...);
    std::printf("\n");
    std::fflush(stdout);
}

struct AccountConfig {
    std::string mode, symbol, state_path, journal_path;
    bool dry_run = false;
    Limits limits;
};

class Account {
public:
    Account(AccountConfig cfg, binance::RestClient& rest, Venue& venue, MarketData& md, Notifier& notify)
        : cfg_(std::move(cfg)), rest_(rest), venue_(venue), md_(md), notify_(notify), journal_(cfg_.journal_path) {}

    // Exchange rules and the state file. Throws on anything that needs a human.
    void open(bool resume) {
        if (!md_.rules(rules)) throw std::runtime_error("cannot read exchange rules for " + cfg_.symbol);
        if (rules.status != "TRADING")
            throw std::runtime_error(cfg_.symbol + " is not trading (status " + rules.status + ")");
        const bool existed = load_state(cfg_.state_path, st);
        if (existed && (st.symbol != cfg_.symbol || st.mode != cfg_.mode))
            throw std::runtime_error("state file " + cfg_.state_path + " belongs to " + st.symbol + "/" + st.mode);
        st.symbol = cfg_.symbol;
        st.mode = cfg_.mode;
        if (resume && st.halted) {
            tlog(rest_, "%s: resuming after halt: %s", cfg_.symbol.c_str(), st.halt_reason.c_str());
            st.halted = false;
            st.halt_reason.clear();
        }
        halted_at_start_ = st.halted;
        save();
    }

    // Books an order left in flight by a previous run. False if its outcome is unknown.
    bool recover() {
        if (st.pending_client_id.empty()) return true;
        tlog(rest_, "%s: recovering order %s from a previous run", cfg_.symbol.c_str(), st.pending_client_id.c_str());
        const Side side = st.pending_side == "SELL" ? Side::Sell : Side::Buy;
        Execution e = venue_.lookup(st.pending_client_id, side, rules);
        if (e.kind == Execution::NotFilled && e.status == "NOT_FOUND" && cfg_.mode != "paper") {
            std::this_thread::sleep_for(std::chrono::seconds(2));  // it may still have been in flight
            e = venue_.lookup(st.pending_client_id, side, rules);
        }
        if (e.kind == Execution::Unknown) {
            st.halt("order " + st.pending_client_id +
                    " has an unknown outcome: check it on Binance, fix the state file, then --resume");
            save();
            return false;
        }
        book(side, st.pending_client_id, e, "recovered after restart");
        tlog(rest_, "%s: recovered: %s, %s %s", cfg_.symbol.c_str(), e.status.c_str(), format_e8(e.base_e8).c_str(),
             rules.base.c_str());
        st.pending_client_id.clear();
        st.pending_side.clear();
        save();
        return true;
    }

    void roll_day(std::int64_t today) {
        if (today != st.day) {
            st.day = today;
            st.day_turnover_e8 = 0;
            st.day_orders = 0;
        }
    }

    // Sends one order and books its outcome exactly once. False if not filled or halted.
    bool execute(const Plan& plan) {
        const std::string id = "cpeed" + std::string(1, cfg_.mode[0]) + "_" + std::to_string(st.next_seq++) + "_" +
                               std::to_string(rest_.now_ms() % 10'000'000'000);
        st.pending_client_id = id;
        st.pending_side = plan.side == Side::Buy ? "BUY" : "SELL";
        ++st.day_orders;
        ++st.orders_total;
        save();  // before sending: a crash from here on is recovered by looking this id up
        tlog(rest_, "%s %s %s %s limit %s (%s) id %s", cfg_.symbol.c_str(), plan.side == Side::Buy ? "BUY" : "SELL",
             format_e8(plan.qty_e8).c_str(), rules.base.c_str(), format_e8(plan.limit_e8).c_str(), plan.why.c_str(),
             id.c_str());
        const Execution e = venue_.place(plan, id, rules);
        if (e.kind == Execution::Unknown) {
            st.halt("order " + id + " has an unknown outcome (" + e.detail + "): check it on Binance, then --resume");
            save();
            return false;
        }
        book(plan.side, id, e, plan.why);
        st.pending_client_id.clear();
        st.pending_side.clear();
        save();
        if (e.kind == Execution::Rejected) {
            tlog(rest_, "%s: rejected: %s", cfg_.symbol.c_str(), e.detail.c_str());
            if (e.detail.find("-2010") != std::string::npos || e.detail.find("-2015") != std::string::npos ||
                e.detail.find("-1022") != std::string::npos)
                st.halt("order rejected: " + e.detail);  // balance, key or signature problems need a human
            save();
            return false;
        }
        tlog(rest_, "%s: %s: %s %s for %s %s, fee %s %s", cfg_.symbol.c_str(), e.status.c_str(),
             format_e8(e.base_e8).c_str(), rules.base.c_str(), format_e8(e.quote_e8).c_str(), rules.quote.c_str(),
             format_e8(e.fee_quote_e8).c_str(), rules.quote.c_str());
        return true;
    }

    // Moves toward target_e8 (base units) if the planner says so. Returns the plan.
    Plan rebalance(std::int64_t target_e8, const binance::BookTop& top, const Limits& lim) {
        Plan plan = plan_rebalance(target_e8, st, top, rules, lim);
        if (plan.trade && cfg_.dry_run)
            tlog(rest_, "%s: dry run: would %s %s %s at limit %s", cfg_.symbol.c_str(),
                 plan.side == Side::Buy ? "BUY" : "SELL", format_e8(plan.qty_e8).c_str(), rules.base.c_str(),
                 format_e8(plan.limit_e8).c_str());
        else if (plan.trade)
            execute(plan);
        return plan;
    }

    // Sells what this program bought, ignoring turnover limits (reducing risk is never blocked).
    void flatten(const char* why) {
        binance::BookTop top;
        if (!md_.top(top)) return;
        Limits uncapped = cfg_.limits;
        uncapped.max_daily_orders = 0;
        uncapped.max_daily_turnover = 0;
        uncapped.tolerance_value = 0;
        Plan p = plan_rebalance(0, st, top, rules, uncapped);
        if (!p.trade) {
            tlog(rest_, "%s: flatten (%s): nothing to sell (%s)", cfg_.symbol.c_str(), why, p.why.c_str());
            return;
        }
        p.why = why;
        if (cfg_.dry_run) tlog(rest_, "%s: dry run: would SELL %s %s", cfg_.symbol.c_str(), format_e8(p.qty_e8).c_str(),
                               rules.base.c_str());
        else execute(p);
    }

    // Halts if the account holds less of the coin than this program bought.
    void reconcile() {
        if (auto bal = venue_.balance(rules.base); bal && *bal + rules.step_e8 < st.managed_qty_e8)
            st.halt("account holds " + format_e8(*bal) + " " + rules.base + ", less than the " +
                    format_e8(st.managed_qty_e8) + " this program bought: reconcile before resuming");
    }

    // Saves, logs and alerts (once per halt, not once per scheduled run). Returns exit code 3.
    int halted_exit() {
        save();
        tlog(rest_, "HALTED: %s: %s", cfg_.symbol.c_str(), st.halt_reason.c_str());
        if (!halted_at_start_ && !alerted_) {
            notify_.send("cpeed " + cfg_.mode + " " + cfg_.symbol + " HALTED: " + st.halt_reason);
            alerted_ = true;
        }
        return 3;
    }

    void save() {
        if (!save_state(cfg_.state_path, st)) throw std::runtime_error("cannot write state file " + cfg_.state_path);
    }

    const std::string& symbol() const { return cfg_.symbol; }
    MarketData& market() { return md_; }

    State st;
    binance::SymbolRules rules;

private:
    // Journal first, then the state: a crash in between repeats a journal row (same
    // client id) on recovery instead of losing it.
    void book(Side side, const std::string& id, const Execution& e, const std::string& why) {
        journal_.record(rest_.now_ms(), st, side, id, e, why);
        apply(st, e);
        if (e.base_e8 != 0) {
            char msg[256];
            std::snprintf(msg, sizeof msg, "cpeed %s %s %s %s at %.8g, now holding %s %s", cfg_.mode.c_str(),
                          side == Side::Buy ? "bought" : "sold", format_e8(e.gross_base_e8).c_str(), cfg_.symbol.c_str(),
                          e.gross_base_e8 ? e8(e.traded_quote_e8) / e8(e.gross_base_e8) : 0.0,
                          format_e8(st.managed_qty_e8).c_str(), rules.base.c_str());
            notify_.send(std::string(msg) + " (" + why + ")");
        }
    }

    AccountConfig cfg_;
    binance::RestClient& rest_;
    Venue& venue_;
    MarketData& md_;
    Notifier& notify_;
    TradeJournal journal_;
    bool halted_at_start_ = false;
    bool alerted_ = false;
};

}  // namespace cpeed::trading
