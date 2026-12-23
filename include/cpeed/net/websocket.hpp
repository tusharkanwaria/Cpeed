#pragma once
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include "http.hpp"

namespace cpeed::net {

namespace detail {
inline std::string base64(const unsigned char* p, std::size_t n) {
    std::string out(4 * ((n + 2) / 3), '\0');
    const int len = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), p, static_cast<int>(n));
    out.resize(static_cast<std::size_t>(len));
    return out;
}
}  // namespace detail

// RFC 6455 client: text/binary messages, fragmentation, automatic pong replies,
// close handshake. No extensions (no compression).
class WebSocket {
public:
    struct Stats {
        std::uint64_t messages{}, bytes{}, pings{}, pongs_sent{};
    };

    static constexpr std::size_t kMaxMessage = 64u << 20;

    void connect(const std::string& url_str, int timeout_ms = 10'000) {
        const Url url = parse_url(url_str);
        s_.connect(url, timeout_ms);
        buf_.clear();
        pos_ = 0;
        partial_.clear();
        in_message_ = false;
        unsigned char nonce[16];
        if (RAND_bytes(nonce, sizeof nonce) != 1) throw NetError("RAND_bytes failed");
        const std::string key = detail::base64(nonce, sizeof nonce);
        const std::string req = "GET " + url.target + " HTTP/1.1\r\nHost: " + url.authority() +
                                "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                                "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: cpeed\r\n\r\n";
        s_.write_all(req.data(), req.size());

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::size_t he;
        while ((he = buf_.find("\r\n\r\n")) == std::string::npos) {
            if (buf_.size() > 65536 || std::chrono::steady_clock::now() > deadline)
                throw NetError("websocket handshake timed out");
            fill(100);
        }
        const std::string head = buf_.substr(0, he + 2);
        buf_.erase(0, he + 4);  // anything after the headers is already frame data
        const auto sp = head.find(' ');
        const int status = sp == std::string::npos ? 0 : std::atoi(head.c_str() + sp + 1);
        if (status != 101)
            throw HandshakeError(status, "websocket upgrade refused: " + head.substr(0, head.find("\r\n")));
        const std::string magic = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        unsigned char digest[SHA_DIGEST_LENGTH];
        SHA1(reinterpret_cast<const unsigned char*>(magic.data()), magic.size(), digest);
        if (detail::header(head, "Sec-WebSocket-Accept") != detail::base64(digest, sizeof digest))
            throw NetError("websocket handshake: bad Sec-WebSocket-Accept");
    }

    // Waits up to timeout_ms for one complete data message. Answers pings on the way.
    // Returns false on timeout; throws NetError when the connection ends.
    bool read_message(std::string& msg, int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (parse_frame(msg)) return true;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return false;
            fill(static_cast<int>(left));
        }
    }

    void send_text(std::string_view text) { send_frame(0x1, text); }

    void close(std::uint16_t code = 1000) {
        if (!s_.connected()) return;
        const char payload[2] = {static_cast<char>(code >> 8), static_cast<char>(code & 0xFF)};
        try {
            send_frame(0x8, std::string_view(payload, 2));
        } catch (const NetError&) {
        }
        s_.close();
    }

    const Stats& stats() const { return stats_; }

    struct HandshakeError : NetError {
        HandshakeError(int s, const std::string& m) : NetError(m), status(s) {}
        int status;
    };

private:
    void fill(int timeout_ms) {
        if (pos_ > 0 && pos_ * 2 >= buf_.size()) {  // compact
            buf_.erase(0, pos_);
            pos_ = 0;
        }
        char tmp[65536];
        buf_.append(tmp, s_.read_some(tmp, sizeof tmp, timeout_ms));
    }

    // Consumes at most one frame. Returns true when it completed a data message.
    bool parse_frame(std::string& msg) {
        const std::size_t avail = buf_.size() - pos_;
        if (avail < 2) return false;
        const auto* p = reinterpret_cast<const unsigned char*>(buf_.data() + pos_);
        const bool fin = p[0] & 0x80;
        const int opcode = p[0] & 0x0F;
        if (p[0] & 0x70) throw NetError("websocket: unexpected reserved bits");
        if (p[1] & 0x80) throw NetError("websocket: server frames must not be masked");
        std::uint64_t len = p[1] & 0x7F;
        std::size_t hdr = 2;
        if (len == 126) {
            if (avail < 4) return false;
            len = (std::uint64_t{p[2]} << 8) | p[3];
            hdr = 4;
        } else if (len == 127) {
            if (avail < 10) return false;
            len = 0;
            for (int k = 0; k < 8; ++k) len = (len << 8) | p[2 + k];
            hdr = 10;
        }
        if (len > kMaxMessage) throw NetError("websocket: frame too large");
        if (avail < hdr + len) return false;
        const std::string_view payload(buf_.data() + pos_ + hdr, static_cast<std::size_t>(len));
        pos_ += hdr + static_cast<std::size_t>(len);
        stats_.bytes += hdr + len;

        switch (opcode) {
            case 0x1:
            case 0x2:
                if (in_message_) throw NetError("websocket: new message inside a fragmented one");
                if (fin) {
                    msg.assign(payload);
                    ++stats_.messages;
                    return true;
                }
                partial_.assign(payload);
                in_message_ = true;
                return false;
            case 0x0:
                if (!in_message_) throw NetError("websocket: unexpected continuation frame");
                if (partial_.size() + payload.size() > kMaxMessage) throw NetError("websocket: message too large");
                partial_.append(payload);
                if (!fin) return false;
                msg.swap(partial_);
                partial_.clear();
                in_message_ = false;
                ++stats_.messages;
                return true;
            case 0x9:  // ping: reply at once with the same payload
                ++stats_.pings;
                send_frame(0xA, payload);
                ++stats_.pongs_sent;
                return false;
            case 0xA:
                return false;
            case 0x8: {
                int code = 1005;
                if (payload.size() >= 2)
                    code = (static_cast<unsigned char>(payload[0]) << 8) | static_cast<unsigned char>(payload[1]);
                close(static_cast<std::uint16_t>(code == 1005 ? 1000 : code));
                throw NetError("websocket closed by server (code " + std::to_string(code) + ")");
            }
            default:
                throw NetError("websocket: unknown opcode " + std::to_string(opcode));
        }
    }

    void send_frame(int opcode, std::string_view payload) {
        std::string f;
        f.reserve(payload.size() + 14);
        f.push_back(static_cast<char>(0x80 | opcode));
        const std::size_t n = payload.size();
        if (n < 126) {
            f.push_back(static_cast<char>(0x80 | n));
        } else if (n <= 0xFFFF) {
            f.push_back(static_cast<char>(0x80 | 126));
            f.push_back(static_cast<char>(n >> 8));
            f.push_back(static_cast<char>(n & 0xFF));
        } else {
            f.push_back(static_cast<char>(0x80 | 127));
            for (int k = 7; k >= 0; --k) f.push_back(static_cast<char>((static_cast<std::uint64_t>(n) >> (8 * k)) & 0xFF));
        }
        unsigned char mask[4];
        if (RAND_bytes(mask, sizeof mask) != 1) throw NetError("RAND_bytes failed");
        f.append(reinterpret_cast<const char*>(mask), 4);
        for (std::size_t k = 0; k < n; ++k) f.push_back(static_cast<char>(payload[k] ^ static_cast<char>(mask[k & 3])));
        s_.write_all(f.data(), f.size());
    }

    Stream s_;
    std::string buf_, partial_;
    std::size_t pos_{0};
    bool in_message_{false};
    Stats stats_{};
};

}  // namespace cpeed::net
