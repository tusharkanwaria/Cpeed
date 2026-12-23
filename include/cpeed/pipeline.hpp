#pragma once
#include <deque>
#include "analytics.hpp"
#include "journal.hpp"
#include "metrics.hpp"
#include "paper_exchange.hpp"

namespace cpeed {

// Connects a feed adapter, the engine and the paper exchange, all on one clock: the
// exchange's event time. Nothing here reads a wall clock (except to measure how long
// the engine takes), so the same inputs always give the same orders and fills. That is
// what lets a backtest of a recorded session reproduce the live paper session exactly.
template <class EngineT>
class Pipeline {
public:
    struct Hooks {
        JournalWriter* journal = nullptr;
        PerformanceTracker* perf = nullptr;
        bool time_engine = true;  // measure engine latency (off in backtests: saves time)
    };

    Pipeline(EngineT& engine, PaperExchange& paper, Hooks hooks = {})
        : engine_(engine), paper_(paper), hooks_(hooks) {}

    // Feed adapters push engine input events here.
    void emit(const InputEvent& e) { pending_.push_back(e); }
    auto sink() {
        return [this](const InputEvent& e) { emit(e); };
    }

    // Moves the clock forward (never back), delivering every order that reached the
    // exchange by then, before the next market event is applied.
    void advance_to(Nanos t) {
        if (hooks_.perf && t > clock_) hooks_.perf->on_time(t, engine_.pnl());
        if (t > clock_) clock_ = t;
        drain();
    }

    // A public trade: our resting orders may fill, then the strategy hears about it.
    void trade(InstrumentId i, Price price, Qty qty, Side aggressor, std::uint64_t trade_id, Nanos t) {
        advance_to(t);
        paper_.on_trade(i, price, qty, aggressor, clock_, sink());
        emit(InputEvent{clock_, trade_id, trade_id, price, qty, 0, EventType::Trade, aggressor, i, 0});
        drain();
    }

    void drain() {
        for (;;) {
            while (!pending_.empty()) {
                const InputEvent e = pending_.front();
                pending_.pop_front();
                process(e);
            }
            if (!paper_.advance(clock_, [this](InstrumentId i) -> const OrderBook& { return engine_.book(i); },
                                sink()))
                break;
        }
    }

    // End of session: the kill switch cancels everything; let in-flight requests land.
    void finish() {
        InputEvent kill{};
        kill.type = EventType::Kill;
        kill.ts = clock_;
        emit(kill);
        drain();
        while (!paper_.idle()) {
            clock_ = std::max(clock_, paper_.next_arrival());
            drain();
        }
        if (hooks_.perf) hooks_.perf->on_time(clock_ + 1, engine_.pnl());
    }

    PerfSummary summary(double unit) const {
        const auto& s = engine_.stats();
        return hooks_.perf->summary(engine_.pnl() * unit, engine_.total_fees() * unit,
                                    engine_.total_volume() * unit, s.fills, s.maker_fills, s.taker_fills);
    }

    Nanos clock() const { return clock_; }
    const OrderHash& hash() const { return hash_; }
    const LatencyHistogram& engine_ns() const { return engine_ns_; }
    const LatencyHistogram& order_ns() const { return order_ns_; }

private:
    void process(const InputEvent& e) {
        if (hooks_.journal) hooks_.journal->append(e);
        bool sent = false;
        const Nanos t0 = hooks_.time_engine ? now_ns() : 0;
        engine_.on_event(e, [&](const OrderRequest& r) {
            sent = true;
            hash_.add(r);
            paper_.submit(r, clock_);
        });
        if (hooks_.time_engine) {
            const Nanos dt = now_ns() - t0;
            engine_ns_.record(dt);
            if (sent) order_ns_.record(dt);
        }
        const bool book_done = (e.type == EventType::MdAdd || e.type == EventType::MdReduce ||
                                e.type == EventType::BookReady) && !(e.flags & kMoreInBatch);
        if (book_done) {
            paper_.on_book(e.instrument, engine_.book(e.instrument), clock_, sink());
            if (hooks_.perf) hooks_.perf->on_mid(e.instrument, engine_.mid_price(e.instrument), clock_);
        }
        if (e.type == EventType::Fill && hooks_.perf)
            hooks_.perf->on_fill(static_cast<InstrumentId>((e.id >> 1) & 0x7F), e.side, e.price, e.qty, clock_);
    }

    EngineT& engine_;
    PaperExchange& paper_;
    Hooks hooks_;
    std::deque<InputEvent> pending_;
    Nanos clock_{0};
    OrderHash hash_;
    LatencyHistogram engine_ns_, order_ns_;
};

}  // namespace cpeed
