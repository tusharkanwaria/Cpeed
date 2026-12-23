#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include "cpeed/session.hpp"

using namespace cpeed;

static void usage() {
    std::puts("usage: cpeed_sim [--steps N] [--seed N] [--loss P] [--instruments N] [--kill-at N]\n"
              "                 [--threaded] [--core N] [--journal FILE]\n"
              "       cpeed_sim --replay FILE [--instruments N]");
}

static void print_latency(const char* name, const LatencyHistogram& h) {
    std::printf("%-22s n=%-9llu p50=%llu ns  p99=%llu ns  p99.9=%llu ns  max=%llu ns\n", name,
                (unsigned long long)h.count(), (unsigned long long)h.percentile(50),
                (unsigned long long)h.percentile(99), (unsigned long long)h.percentile(99.9),
                (unsigned long long)h.max());
}

int main(int argc, char** argv) try {
    SessionOptions opt;
    std::string journal_path, replay_path;
    for (int a = 1; a < argc; ++a) {
        const std::string arg = argv[a];
        auto value = [&]() -> const char* {
            if (a + 1 >= argc) { usage(); std::exit(2); }
            return argv[++a];
        };
        if (arg == "--steps") opt.steps = std::stoull(value());
        else if (arg == "--seed") opt.seed = std::stoull(value());
        else if (arg == "--loss") opt.loss = std::stod(value());
        else if (arg == "--kill-at") opt.kill_at = std::stoull(value());
        else if (arg == "--instruments") {
            const int n = std::stoi(value());
            if (n < 1 || n > kMaxInstruments) { usage(); return 2; }
            opt.engine.instruments = static_cast<InstrumentId>(n);
        }
        else if (arg == "--threaded") opt.threaded = true;
        else if (arg == "--core") opt.engine_core = std::stoi(value());
        else if (arg == "--journal") journal_path = value();
        else if (arg == "--replay") replay_path = value();
        else { usage(); return arg == "--help" ? 0 : 2; }
    }
    if (!(opt.loss >= 0.0 && opt.loss <= 1.0)) { usage(); return 2; }

    if (!replay_path.empty()) {
        auto engine = std::make_unique<Engine>(opt.engine);
        OrderHash hash;
        const auto n = replay_journal(replay_path, [&](const InputEvent& e) {
            engine->on_event(e, [&](const OrderRequest& r) { hash.add(r); });
        });
        std::printf("replayed %zu events\norders=%llu cancels=%llu pnl=%lld\norder hash=%016llx\n", n,
                    (unsigned long long)engine->stats().new_orders,
                    (unsigned long long)engine->stats().cancels, (long long)engine->pnl(),
                    (unsigned long long)hash.value);
        return 0;
    }

    std::unique_ptr<JournalWriter> journal;
    if (!journal_path.empty()) {
        journal = std::make_unique<JournalWriter>(journal_path);
        opt.journal = journal.get();
    }
    const SessionResult r = run_session(opt);
    if (journal && !journal->close()) {
        std::fputs("error: journal write failed\n", stderr);
        return 1;
    }

    const auto& s = r.engine;
    std::printf("events=%llu new_orders=%llu cancels=%llu fills=%llu book_errors=%llu\n",
                (unsigned long long)s.events, (unsigned long long)s.new_orders,
                (unsigned long long)s.cancels, (unsigned long long)s.fills,
                (unsigned long long)s.book_errors);
    std::printf("feed: delivered=%llu duplicates=%llu gaps_recovered=%llu malformed=%llu\n",
                (unsigned long long)r.feed.delivered, (unsigned long long)r.feed.duplicates,
                (unsigned long long)r.feed.gaps, (unsigned long long)r.feed.malformed);
    std::printf("order session: sent=%llu reports=%llu report_gaps=%llu out_of_sequence=%llu\n",
                (unsigned long long)r.gateway.sent, (unsigned long long)r.gateway.reports,
                (unsigned long long)r.gateway.report_gaps,
                (unsigned long long)r.exchange_session.out_of_sequence);
    const char* names[] = {"ok", "killed", "qty", "notional", "collar", "position", "self_cross", "rate"};
    std::printf("risk:");
    for (std::size_t i = 0; i < s.risk.size(); ++i)
        std::printf(" %s=%llu", names[i], (unsigned long long)s.risk[i]);
    std::printf("\npositions:");
    for (InstrumentId i = 0; i < opt.engine.instruments; ++i)
        std::printf(" [%u] %lld (drop copy %lld)", i, (long long)r.position[i], (long long)r.drop_copy[i]);
    std::printf("\nreconciliation=%s  kill_switch=%s  pnl=%lld ticks*qty\n",
                r.reconciled ? "OK" : "BREAK", r.killed ? "ON" : "off", (long long)r.pnl);
    print_latency("engine per event", r.event_ns);
    print_latency("event -> order", r.order_ns);
    std::printf("order hash=%016llx\n", (unsigned long long)r.order_hash);
    return r.reconciled ? 0 : 1;
} catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
}
