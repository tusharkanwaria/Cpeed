#pragma once
#include <cstdint>
#include <type_traits>

namespace cpeed {

using Price = std::int64_t;      // integer ticks, never floating point
using Qty = std::int64_t;
using OrderId = std::uint64_t;
using InstrumentId = std::uint16_t;
using Nanos = std::uint64_t;

inline constexpr InstrumentId kMaxInstruments = 16;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
constexpr int index(Side s) { return static_cast<int>(s); }
constexpr Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

// Everything the trading engine reacts to is one of these. The engine has no
// other input (no clock, no randomness), so a journal of them replays exactly.
enum class EventType : std::uint8_t {
    MdAdd, MdReduce,                                // market data
    FeedStale, SnapshotBegin, SnapshotOrder, SnapshotEnd,  // recovery
    Ack, Fill, Cancelled, Rejected, CancelRejected, // execution reports
    Kill,                                           // operator
    // Per-instrument book management, for feeds that sync each symbol separately:
    InstrumentStale,  // this instrument's book is unreliable: pull its quotes
    BookReset,        // clear this instrument's book and move its price window to `price`
    BookReady,        // this instrument's book is consistent again: quote
    Trade             // public trade: price, qty, side = aggressor side, id = trade id
};

// InputEvent::flags. Set on every event of a multi-event update except the last, so
// the strategy reacts once to the finished book, never to a half-applied update.
inline constexpr std::uint32_t kMoreInBatch = 1;
// Set on a Fill when our order took liquidity (taker fee applies), clear when it made it.
inline constexpr std::uint32_t kTakerFill = 2;

struct InputEvent {
    Nanos ts{};                 // exchange timestamp
    std::uint64_t seq{};        // market data sequence number; for Ack, the exchange order id
    OrderId id{};               // exchange order id (MD) or client order id (exec)
    Price price{};
    Qty qty{};                  // added / removed / filled quantity
    Qty leaves{};               // open quantity after a fill
    EventType type{};
    Side side{};
    InstrumentId instrument{};
    std::uint32_t flags{};      // kMoreInBatch, kTakerFill; also keeps the layout free of padding
};
static_assert(std::is_trivially_copyable_v<InputEvent> && sizeof(InputEvent) == 56);

enum class RequestType : std::uint8_t { New, Cancel };

struct OrderRequest {
    OrderId cl_id{};
    Price price{};
    Qty qty{};
    std::uint32_t session_seq{};
    InstrumentId instrument{};
    Side side{};
    RequestType type{};
};

}  // namespace cpeed
