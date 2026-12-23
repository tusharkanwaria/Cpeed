#pragma once
#include <atomic>
#include <deque>
#include <memory>
#include <random>
#include <thread>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif
#include "engine.hpp"
#include "feed_handler.hpp"
#include "gateway.hpp"
#include "journal.hpp"
#include "metrics.hpp"
#include "sim_exchange.hpp"

namespace cpeed {

struct SessionOptions {
    EngineConfig engine{};
    std::uint64_t steps = 200'000;
    std::uint64_t seed = 42;
    double loss = 0.001;          // independent drop probability on each feed line
    std::uint64_t kill_at = 0;    // 0 = never
    bool threaded = false;        // engine on its own thread, SPSC queues both ways
    int engine_core = -1;         // pin the engine thread (Linux)
    JournalWriter* journal = nullptr;
};

struct SessionResult {
    EngineStats engine;
    FeedHandler::Stats feed;
    OrderGateway::Stats gateway;
    ExchangeSession::Stats exchange_session;
    LatencyHistogram event_ns, order_ns;  // all events / events that sent an order
    std::uint64_t order_hash{};
    std::int64_t pnl{};
    std::array<Qty, kMaxInstruments> position{}, drop_copy{};
    bool reconciled{true};
    bool killed{false};
};

inline bool pin_current_thread(int core) {
#ifdef __linux__
    if (core < 0 || core >= CPU_SETSIZE) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0;
#else
    (void)core;
    return false;
#endif
}

// Wires exchange -> A/B feed -> feed handler -> engine -> gateway -> exchange.
inline SessionResult run_session(const SessionOptions& opt) {
    SessionResult result;
    auto engine = std::make_unique<Engine>(opt.engine);
    auto feed = std::make_unique<FeedHandler>();
    OrderHash hash;
    std::deque<InputEvent> inbound;  // exchange side: events not yet given to the engine
    std::deque<wire::OrderPacket> outbound;  // bytes on the order-entry socket
    OrderGateway gateway;
    ExchangeSession exchange_session;

    std::mt19937_64 loss_rng(opt.seed ^ 0xABCDEF);
    const auto threshold = static_cast<std::uint64_t>(opt.loss * 1'000'000);
    auto dropped = [&] { return loss_rng() % 1'000'000 < threshold; };
    auto deliver = [&](const InputEvent& e) { inbound.push_back(e); };
    // Exchange publishes each message once as bytes; it is copied onto both lines.
    auto md = [&](const InputEvent& m) {
        const wire::MdPacket packet = wire::encode_md(m);
        if (!dropped()) feed->on_wire(packet.data(), packet.size(), deliver);  // line A
        if (!dropped()) feed->on_wire(packet.data(), packet.size(), deliver);  // line B
    };
    // Execution reports travel as bytes over the order session (TCP: no loss).
    auto report = [&](const InputEvent& r) {
        InputEvent e;
        if (gateway.decode(exchange_session.encode(r), e)) deliver(e);
    };
    SimExchange exchange(opt.engine.instruments, opt.seed, md, report);
    auto to_exchange = [&](const wire::OrderPacket& b) {
        OrderRequest r;
        if (exchange_session.decode(b, r)) exchange.on_request(r);
    };

    auto recover_if_stale = [&] {
        if (feed->stale()) feed->recovered(exchange.snapshot(deliver));
    };

    auto handle = [&](const InputEvent& e, auto&& send) {
        if (opt.journal) opt.journal->append(e);
        bool sent = false;
        const Nanos t0 = now_ns();
        engine->on_event(e, [&](const OrderRequest& r) {
            sent = true;
            hash.add(r);
            send(r);
        });
        const Nanos dt = now_ns() - t0;
        result.event_ns.record(dt);
        if (sent) result.order_ns.record(dt);
    };

    InputEvent kill{};
    kill.type = EventType::Kill;

    if (!opt.threaded) {
        auto drain = [&] {
            while (!inbound.empty() || !outbound.empty()) {
                while (!inbound.empty()) {
                    const InputEvent e = inbound.front();
                    inbound.pop_front();
                    handle(e, [&](const OrderRequest& r) { outbound.push_back(gateway.encode(r)); });
                }
                while (!outbound.empty()) {
                    to_exchange(outbound.front());
                    outbound.pop_front();
                }
                recover_if_stale();
            }
        };
        for (std::uint64_t s = 1; s <= opt.steps; ++s) {
            exchange.step();
            if (s == opt.kill_at) inbound.push_back(kill);
            recover_if_stale();
            drain();
        }
    } else {
        auto in = std::make_unique<SpscQueue<InputEvent, 1 << 14>>();
        auto out = std::make_unique<SpscQueue<wire::OrderPacket, 1 << 12>>();
        std::atomic<std::uint64_t> pushed{0}, processed{0};
        std::atomic<bool> running{true};

        std::thread engine_thread([&] {
            if (opt.engine_core >= 0) pin_current_thread(opt.engine_core);
            InputEvent e;
            while (running.load(std::memory_order_acquire)) {
                if (!in->try_pop(e)) {
                    std::this_thread::yield();  // production: busy-spin on an isolated core
                    continue;
                }
                handle(e, [&](const OrderRequest& r) {
                    const wire::OrderPacket b = gateway.encode(r);  // gateway runs on the engine thread
                    while (!out->try_push(b)) std::this_thread::yield();
                });
                processed.fetch_add(1, std::memory_order_release);
            }
        });

        // Exchange side never blocks on a full queue, so the two threads cannot deadlock.
        auto pump = [&] {
            wire::OrderPacket r;
            while (out->try_pop(r)) to_exchange(r);
            recover_if_stale();
            while (!inbound.empty() && in->try_push(inbound.front())) {
                inbound.pop_front();
                pushed.fetch_add(1, std::memory_order_relaxed);
            }
        };
        for (std::uint64_t s = 1; s <= opt.steps; ++s) {
            exchange.step();
            if (s == opt.kill_at) inbound.push_back(kill);
            do {
                pump();
                if (pushed.load() - processed.load(std::memory_order_acquire) < 64 && inbound.empty()) break;
                std::this_thread::yield();
            } while (true);
        }
        // Quiesce: everything delivered, processed, and no order left in flight.
        for (;;) {
            const bool idle = processed.load(std::memory_order_acquire) == pushed.load();
            wire::OrderPacket r;
            if (out->try_pop(r)) {
                to_exchange(r);
                continue;
            }
            if (idle && inbound.empty() && !feed->stale()) {
                // re-check: the engine may have pushed just before reporting idle
                if (out->try_pop(r)) {
                    to_exchange(r);
                    continue;
                }
                break;
            }
            pump();
            std::this_thread::yield();
        }
        running.store(false, std::memory_order_release);
        engine_thread.join();
    }

    result.engine = engine->stats();
    result.feed = feed->stats();
    result.gateway = gateway.stats();
    result.exchange_session = exchange_session.stats();
    result.order_hash = hash.value;
    result.pnl = engine->pnl();
    result.killed = engine->killed();
    for (InstrumentId i = 0; i < opt.engine.instruments; ++i) {
        result.position[i] = engine->oms().position(i);
        result.drop_copy[i] = exchange.drop_copy_position(i);
        result.reconciled &= result.position[i] == result.drop_copy[i];
    }
    return result;
}

}  // namespace cpeed
