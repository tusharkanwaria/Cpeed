#pragma once
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include "types.hpp"

// Fixed-layout little-endian binary protocols, in the spirit of ITCH (market data)
// and OUCH (order entry). Fields are copied with memcpy, so there is no undefined
// behaviour from unaligned access and no per-field parsing.
namespace cpeed::wire {

static_assert(std::endian::native == std::endian::little, "wire format is little-endian");

// ---- market data: 44 bytes -------------------------------------------------
// [0] type 'A' add / 'R' reduce   [1] side   [2..3] instrument
// [4..11] seq  [12..19] ts  [20..27] order id  [28..35] price  [36..43] qty
inline constexpr std::size_t kMdSize = 44;
using MdPacket = std::array<std::byte, kMdSize>;

// ---- order entry: 32 bytes -------------------------------------------------
// [0] type 'N' new / 'C' cancel  [1] side  [2..3] instrument  [4..7] session seq
// [8..15] client order id  [16..23] price  [24..31] qty
inline constexpr std::size_t kOrderSize = 32;
using OrderPacket = std::array<std::byte, kOrderSize>;

// ---- execution report: 64 bytes --------------------------------------------
// [0] type 'K' ack / 'F' fill / 'X' cancelled / 'J' rejected / 'D' cancel rejected
// [1] side  [2..3] instrument  [4..7] reserved  [8..15] report seq  [16..23] ts
// [24..31] client order id  [32..39] exchange order id  [40..47] price
// [48..55] qty  [56..63] leaves
inline constexpr std::size_t kExecSize = 64;
using ExecPacket = std::array<std::byte, kExecSize>;

namespace detail {
template <class T>
void put(std::byte* p, std::size_t off, T v) { std::memcpy(p + off, &v, sizeof v); }
template <class T>
T get(const std::byte* p, std::size_t off) {
    T v;
    std::memcpy(&v, p + off, sizeof v);
    return v;
}
inline char exec_code(EventType t) {
    switch (t) {
        case EventType::Ack: return 'K';
        case EventType::Fill: return 'F';
        case EventType::Cancelled: return 'X';
        case EventType::Rejected: return 'J';
        default: return 'D';
    }
}
}  // namespace detail

inline MdPacket encode_md(const InputEvent& e) {
    MdPacket b;
    auto* p = b.data();
    detail::put<char>(p, 0, e.type == EventType::MdAdd ? 'A' : 'R');
    detail::put<std::uint8_t>(p, 1, static_cast<std::uint8_t>(e.side));
    detail::put(p, 2, e.instrument);
    detail::put(p, 4, e.seq);
    detail::put(p, 12, e.ts);
    detail::put(p, 20, e.id);
    detail::put(p, 28, e.price);
    detail::put(p, 36, e.qty);
    return b;
}

// Returns false for a malformed packet.
inline bool decode_md(const std::byte* p, std::size_t n, InputEvent& e) {
    if (n != kMdSize) return false;
    const char t = detail::get<char>(p, 0);
    const auto side = detail::get<std::uint8_t>(p, 1);
    if ((t != 'A' && t != 'R') || side > 1) return false;
    e = {};
    e.type = t == 'A' ? EventType::MdAdd : EventType::MdReduce;
    e.side = static_cast<Side>(side);
    e.instrument = detail::get<InstrumentId>(p, 2);
    e.seq = detail::get<std::uint64_t>(p, 4);
    e.ts = detail::get<Nanos>(p, 12);
    e.id = detail::get<OrderId>(p, 20);
    e.price = detail::get<Price>(p, 28);
    e.qty = detail::get<Qty>(p, 36);
    return true;
}

inline OrderPacket encode_order(const OrderRequest& r) {
    OrderPacket b;
    auto* p = b.data();
    detail::put<char>(p, 0, r.type == RequestType::New ? 'N' : 'C');
    detail::put<std::uint8_t>(p, 1, static_cast<std::uint8_t>(r.side));
    detail::put(p, 2, r.instrument);
    detail::put(p, 4, r.session_seq);
    detail::put(p, 8, r.cl_id);
    detail::put(p, 16, r.price);
    detail::put(p, 24, r.qty);
    return b;
}

inline bool decode_order(const std::byte* p, std::size_t n, OrderRequest& r) {
    if (n != kOrderSize) return false;
    const char t = detail::get<char>(p, 0);
    const auto side = detail::get<std::uint8_t>(p, 1);
    if ((t != 'N' && t != 'C') || side > 1) return false;
    r.type = t == 'N' ? RequestType::New : RequestType::Cancel;
    r.side = static_cast<Side>(side);
    r.instrument = detail::get<InstrumentId>(p, 2);
    r.session_seq = detail::get<std::uint32_t>(p, 4);
    r.cl_id = detail::get<OrderId>(p, 8);
    r.price = detail::get<Price>(p, 16);
    r.qty = detail::get<Qty>(p, 24);
    return true;
}

// For an Ack, e.seq carries the exchange order id (see types.hpp); report_seq is the
// session-level sequence number of the report itself.
inline ExecPacket encode_exec(const InputEvent& e, std::uint64_t report_seq) {
    ExecPacket b{};
    auto* p = b.data();
    detail::put<char>(p, 0, detail::exec_code(e.type));
    detail::put<std::uint8_t>(p, 1, static_cast<std::uint8_t>(e.side));
    detail::put(p, 2, e.instrument);
    detail::put(p, 8, report_seq);
    detail::put(p, 16, e.ts);
    detail::put(p, 24, e.id);
    detail::put<OrderId>(p, 32, e.type == EventType::Ack ? e.seq : 0);
    detail::put(p, 40, e.price);
    detail::put(p, 48, e.qty);
    detail::put(p, 56, e.leaves);
    return b;
}

inline bool decode_exec(const std::byte* p, std::size_t n, InputEvent& e, std::uint64_t& report_seq) {
    if (n != kExecSize) return false;
    const auto side = detail::get<std::uint8_t>(p, 1);
    if (side > 1) return false;
    e = {};
    switch (detail::get<char>(p, 0)) {
        case 'K': e.type = EventType::Ack; break;
        case 'F': e.type = EventType::Fill; break;
        case 'X': e.type = EventType::Cancelled; break;
        case 'J': e.type = EventType::Rejected; break;
        case 'D': e.type = EventType::CancelRejected; break;
        default: return false;
    }
    e.side = static_cast<Side>(side);
    e.instrument = detail::get<InstrumentId>(p, 2);
    report_seq = detail::get<std::uint64_t>(p, 8);
    e.ts = detail::get<Nanos>(p, 16);
    e.id = detail::get<OrderId>(p, 24);
    if (e.type == EventType::Ack) e.seq = detail::get<OrderId>(p, 32);
    e.price = detail::get<Price>(p, 40);
    e.qty = detail::get<Qty>(p, 48);
    e.leaves = detail::get<Qty>(p, 56);
    return true;
}

}  // namespace cpeed::wire
