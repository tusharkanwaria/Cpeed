#pragma once
#include "protocol.hpp"

namespace cpeed {

// Client side of the order-entry session: encodes orders onto the wire and decodes
// execution reports, checking the report sequence for gaps.
class OrderGateway {
public:
    struct Stats {
        std::uint64_t sent{}, reports{}, malformed{}, report_gaps{};
    };

    wire::OrderPacket encode(const OrderRequest& r) {
        ++stats_.sent;
        return wire::encode_order(r);
    }

    // Returns false (and counts it) if the packet cannot be used.
    bool decode(const wire::ExecPacket& b, InputEvent& e) {
        std::uint64_t seq = 0;
        if (!wire::decode_exec(b.data(), b.size(), e, seq)) {
            ++stats_.malformed;
            return false;
        }
        // Production: request a resend of the missing range before applying.
        if (seq != expected_) ++stats_.report_gaps;
        expected_ = seq + 1;
        ++stats_.reports;
        return true;
    }

    const Stats& stats() const { return stats_; }

private:
    std::uint64_t expected_{1};
    Stats stats_{};
};

// Exchange side of the same session: verifies the client's session sequence.
class ExchangeSession {
public:
    struct Stats {
        std::uint64_t received{}, malformed{}, out_of_sequence{};
    };

    bool decode(const wire::OrderPacket& b, OrderRequest& r) {
        if (!wire::decode_order(b.data(), b.size(), r)) {
            ++stats_.malformed;
            return false;
        }
        if (r.session_seq != expected_) ++stats_.out_of_sequence;
        expected_ = r.session_seq + 1;
        ++stats_.received;
        return true;
    }

    wire::ExecPacket encode(const InputEvent& e) { return wire::encode_exec(e, ++report_seq_); }

    const Stats& stats() const { return stats_; }

private:
    std::uint32_t expected_{1};
    std::uint64_t report_seq_{0};
    Stats stats_{};
};

}  // namespace cpeed
