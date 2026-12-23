#pragma once
#include <vector>
#include "../metrics.hpp"
#include "../pipeline.hpp"
#include "book_sync.hpp"
#include "recording.hpp"
#include "setup.hpp"

namespace cpeed::binance {

// Turns Binance's raw combined-stream messages and REST snapshots into engine input.
// Used by both cpeed_live (network) and cpeed_backtest (a recording): same code, same
// order of inputs, so results match exactly.
template <class EngineT>
class Driver {
public:
    enum class SnapshotOutcome { Applied, TooOld, Gap, Malformed };

    struct Stats {
        std::uint64_t messages{}, malformed{}, unknown_streams{}, clock_skew{};
        LatencyHistogram depth_us, trade_us, decode_ns;  // network: exchange time -> received
    };

    Driver(std::vector<Symbol> syms, Pipeline<EngineT>& pipe, RecordingWriter* rec = nullptr)
        : syms_(std::move(syms)), pipe_(pipe), rec_(rec) {
        for (std::size_t i = 0; i < syms_.size(); ++i) syncs_.emplace_back(static_cast<InstrumentId>(i));
    }

    // A (re)connection: every book must be rebuilt from a fresh snapshot.
    void connected(Nanos recv_ns) {
        if (rec_) rec_->write(RecordKind::Connected, 0, recv_ns, {});
        for (auto& s : syncs_) s.start(pipe_.clock(), pipe_.sink());
        pipe_.drain();
    }

    void message(std::string_view msg, Nanos recv_ns) {
        if (rec_) rec_->write(RecordKind::Message, 0, recv_ns, msg);
        const Nanos t0 = now_ns();
        ++stats_.messages;
        std::string_view stream, data;
        if (!parse_envelope(msg, stream, data)) {
            ++stats_.malformed;
            return;
        }
        const auto at = stream.find('@');
        std::size_t i = 0;
        while (i < syms_.size() && stream.substr(0, at) != syms_[i].lower) ++i;
        if (at == std::string_view::npos || i == syms_.size()) {
            ++stats_.unknown_streams;
            return;
        }
        const std::string_view kind = stream.substr(at + 1);
        if (kind.rfind("depth", 0) == 0) {
            if (!parse_depth_update(data, syms_[i].scale, update_)) {
                ++stats_.malformed;  // the next update shows the gap and triggers a resync
                return;
            }
            latency(recv_ns, update_.event_ns, stats_.depth_us);
            pipe_.advance_to(update_.event_ns);
            syncs_[i].on_update(update_, pipe_.sink());
            pipe_.drain();
        } else if (kind == "trade") {
            if (!parse_trade(data, syms_[i].scale, trade_)) {
                ++stats_.malformed;
                return;
            }
            latency(recv_ns, trade_.trade_ns, stats_.trade_us);
            if (trade_.qty > 0)
                pipe_.trade(static_cast<InstrumentId>(i), trade_.price, trade_.qty,
                            trade_.buyer_is_maker ? Side::Sell : Side::Buy, trade_.id, trade_.event_ns);
        } else {
            ++stats_.unknown_streams;
        }
        stats_.decode_ns.record(now_ns() - t0);
    }

    bool wants_snapshot(std::size_t i) const { return syncs_[i].wants_snapshot(); }

    SnapshotOutcome snapshot(std::size_t i, std::string_view body, Nanos recv_ns) {
        if (rec_) rec_->write(RecordKind::Snapshot, static_cast<std::uint8_t>(i), recv_ns, body);
        Snapshot snap;
        if (!parse_snapshot(body, syms_[i].scale, snap)) {
            ++stats_.malformed;
            return SnapshotOutcome::Malformed;
        }
        const auto r = syncs_[i].on_snapshot(snap, pipe_.sink());
        pipe_.drain();
        return r == BookSync::SnapshotResult::Applied ? SnapshotOutcome::Applied
             : r == BookSync::SnapshotResult::TooOld  ? SnapshotOutcome::TooOld
                                                      : SnapshotOutcome::Gap;
    }

    // Feeds a recording (its Meta record is skipped), stopping once the pipeline clock
    // reaches stop_at (0 = feed everything).
    void replay(const Recording& rec, Nanos stop_at = 0) {
        for (const RecordView& r : rec.records()) {
            if (stop_at && pipe_.clock() >= stop_at) break;
            switch (r.kind) {
                case RecordKind::Connected: connected(r.recv_ns); break;
                case RecordKind::Message: message(r.payload, r.recv_ns); break;
                case RecordKind::Snapshot:
                    if (r.instrument < syncs_.size()) snapshot(r.instrument, r.payload, r.recv_ns);
                    break;
                default: break;
            }
        }
    }

    const Stats& stats() const { return stats_; }
    const BookSync& sync(std::size_t i) const { return syncs_[i]; }
    const std::vector<Symbol>& symbols() const { return syms_; }

private:
    void latency(Nanos received, Nanos exch, LatencyHistogram& h) {
        if (received < exch) {
            ++stats_.clock_skew;  // local clock behind the exchange's
            return;
        }
        h.record((received - exch) / 1000);
    }

    std::vector<Symbol> syms_;
    Pipeline<EngineT>& pipe_;
    RecordingWriter* rec_;
    std::vector<BookSync> syncs_;
    DepthUpdate update_;
    Trade trade_;
    Stats stats_;
};

// Exchange-time range covered by a recording's stream messages (for train/test splits).
inline bool recording_time_range(const Recording& rec, Nanos& first, Nanos& last) {
    first = ~Nanos{0};
    last = 0;
    for (const RecordView& r : rec.records()) {
        if (r.kind != RecordKind::Message) continue;
        std::string_view stream, data;
        if (!parse_envelope(r.payload, stream, data)) continue;
        JsonReader j(data);
        if (!j.begin_object()) continue;
        for (std::string_view key; j.next_key(key);) {
            if (key == "E") {
                std::uint64_t ms;
                if (j.unsigned_integer(ms)) {
                    first = std::min<Nanos>(first, ms * 1'000'000);
                    last = std::max<Nanos>(last, ms * 1'000'000);
                }
                break;
            }
            if (!j.skip()) break;
        }
    }
    return last >= first && last > 0;
}

}  // namespace cpeed::binance
