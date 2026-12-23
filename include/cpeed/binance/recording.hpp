#pragma once
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "../types.hpp"

// Raw session recording: every WebSocket message and REST snapshot exactly as received,
// with the local receive time. Replaying a recording through the same adapter gives
// the engine byte-identical input, so a backtest can be checked against the live run.
//
// File: 8-byte magic, then records of { kind u8, instrument u8, reserved u16,
// length u32, recv_ns u64, payload[length] } in native (little-endian) byte order.
namespace cpeed::binance {

enum class RecordKind : std::uint8_t { Meta = 0, Connected = 1, Message = 2, Snapshot = 3 };

inline constexpr char kRecordingMagic[8] = {'C', 'P', 'D', 'R', 'E', 'C', '0', '1'};

struct RecordView {
    RecordKind kind;
    std::uint8_t instrument;
    Nanos recv_ns;
    std::string_view payload;
};

class RecordingWriter {
public:
    explicit RecordingWriter(const std::string& path) : f_(std::fopen(path.c_str(), "wb")) {
        if (!f_) throw std::runtime_error("cannot create recording " + path);
        std::setvbuf(f_, nullptr, _IOFBF, 1 << 20);
        std::fwrite(kRecordingMagic, 1, sizeof kRecordingMagic, f_);
    }
    ~RecordingWriter() { close(); }
    RecordingWriter(const RecordingWriter&) = delete;
    RecordingWriter& operator=(const RecordingWriter&) = delete;

    void write(RecordKind kind, std::uint8_t instrument, Nanos recv_ns, std::string_view payload) {
        if (!f_) return;
        const std::uint8_t k = static_cast<std::uint8_t>(kind);
        const std::uint16_t reserved = 0;
        const auto len = static_cast<std::uint32_t>(payload.size());
        bool ok = std::fwrite(&k, 1, 1, f_) == 1 && std::fwrite(&instrument, 1, 1, f_) == 1 &&
                  std::fwrite(&reserved, 2, 1, f_) == 1 && std::fwrite(&len, 4, 1, f_) == 1 &&
                  std::fwrite(&recv_ns, 8, 1, f_) == 1;
        if (len) ok = ok && std::fwrite(payload.data(), 1, len, f_) == len;
        if (!ok) failed_ = true;
    }

    bool close() {
        if (f_) {
            if (std::fclose(f_) != 0) failed_ = true;
            f_ = nullptr;
        }
        return !failed_;
    }

private:
    std::FILE* f_;
    bool failed_{false};
};

// Loads a whole recording into memory (read-only views, shareable across threads).
class Recording {
public:
    explicit Recording(const std::string& path) {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) throw std::runtime_error("cannot open recording " + path);
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        data_.resize(size > 0 ? static_cast<std::size_t>(size) : 0);
        const bool ok = data_.empty() || std::fread(data_.data(), 1, data_.size(), f) == data_.size();
        std::fclose(f);
        if (!ok || data_.size() < sizeof kRecordingMagic ||
            std::memcmp(data_.data(), kRecordingMagic, sizeof kRecordingMagic) != 0)
            throw std::runtime_error("not a cpeed recording: " + path);
        std::size_t pos = sizeof kRecordingMagic;
        while (pos + 16 <= data_.size()) {
            RecordView r;
            std::uint32_t len;
            r.kind = static_cast<RecordKind>(static_cast<std::uint8_t>(data_[pos]));
            r.instrument = static_cast<std::uint8_t>(data_[pos + 1]);
            std::memcpy(&len, data_.data() + pos + 4, 4);
            std::memcpy(&r.recv_ns, data_.data() + pos + 8, 8);
            pos += 16;
            if (pos + len > data_.size()) break;  // truncated tail (e.g. killed mid-write)
            r.payload = std::string_view(data_.data() + pos, len);
            pos += len;
            records_.push_back(r);
        }
    }
    Recording(const Recording&) = delete;
    Recording& operator=(const Recording&) = delete;

    const std::vector<RecordView>& records() const { return records_; }
    std::string_view meta() const {
        for (const auto& r : records_)
            if (r.kind == RecordKind::Meta) return r.payload;
        return {};
    }

private:
    std::string data_;
    std::vector<RecordView> records_;
};

}  // namespace cpeed::binance
