#pragma once
#include <chrono>
#include <string>
#include <vector>
#include "stream.hpp"

namespace cpeed::net {

struct HttpResponse {
    int status{};
    int retry_after{};  // seconds, from the Retry-After header (0 if absent)
    std::string body;
};

namespace detail {
inline std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

// Value of a header (case-insensitive name) in a raw header block, or "".
inline std::string header(const std::string& head, const std::string& name) {
    const std::string h = lower(head), key = "\r\n" + lower(name) + ":";
    const auto pos = h.find(key);
    if (pos == std::string::npos) return {};
    auto start = pos + key.size();
    const auto end = head.find("\r\n", start);
    while (start < end && head[start] == ' ') ++start;
    return head.substr(start, end - start);
}

inline std::string dechunk(const std::string& in) {
    std::string out;
    std::size_t i = 0;
    for (;;) {
        const auto eol = in.find("\r\n", i);
        if (eol == std::string::npos) throw NetError("bad chunked body");
        const std::size_t n = std::stoul(in.substr(i, eol - i), nullptr, 16);
        if (n == 0) return out;
        if (eol + 2 + n > in.size()) throw NetError("truncated chunked body");
        out.append(in, eol + 2, n);
        i = eol + 2 + n + 2;
    }
}
}  // namespace detail

// Blocking HTTP/1.1 request with "Connection: close". Cold path only (snapshots,
// metadata, order entry for slow strategies). `headers` are extra "Name: value" lines.
// A request that may have reached the server but got no complete answer throws
// NetError with `maybe_sent` set: the caller must find out what happened before retrying.
struct HttpError : NetError {
    HttpError(const std::string& m, bool sent) : NetError(m), maybe_sent(sent) {}
    bool maybe_sent;
};

inline HttpResponse http_request(const std::string& method, const std::string& url_str,
                                 const std::vector<std::string>& headers = {}, const std::string& body = {},
                                 int timeout_ms = 15'000) {
    const Url url = parse_url(url_str);
    Stream s;
    s.connect(url, timeout_ms);  // failures here: nothing was sent
    std::string req = method + " " + url.target + " HTTP/1.1\r\nHost: " + url.authority() +
                      "\r\nUser-Agent: cpeed\r\nAccept: application/json\r\nConnection: close\r\n";
    for (const auto& h : headers) req += h + "\r\n";
    if (!body.empty() || method == "POST" || method == "PUT" || method == "DELETE")
        req += "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: " + std::to_string(body.size()) +
               "\r\n";
    req += "\r\n" + body;
    std::string raw;
    try {
        s.write_all(req.data(), req.size());
        char buf[16384];
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        try {
            for (;;) {
                if (std::chrono::steady_clock::now() > deadline) throw NetError("http timeout: " + url.host + url.target.substr(0, url.target.find('?')));
                raw.append(buf, s.read_some(buf, sizeof buf, 200));
                const auto he = raw.find("\r\n\r\n");
                if (he != std::string::npos) {  // stop early once the body is complete
                    const std::string head = raw.substr(0, he + 2);
                    const std::string cl = detail::header(head, "Content-Length");
                    if (!cl.empty() && raw.size() >= he + 4 + std::stoul(cl)) break;
                    if (cl.empty() && raw.size() >= he + 9 && raw.compare(raw.size() - 5, 5, "0\r\n\r\n") == 0 &&
                        detail::lower(detail::header(head, "Transfer-Encoding")).find("chunked") != std::string::npos)
                        break;
                }
            }
        } catch (const NetError& e) {
            if (raw.find("\r\n\r\n") == std::string::npos || std::string(e.what()).find("closed") == std::string::npos)
                throw;
        }
    } catch (const NetError& e) {
        throw HttpError(e.what(), true);
    }
    const auto he = raw.find("\r\n\r\n");
    const std::string head = raw.substr(0, he + 2);
    HttpResponse r;
    const auto sp = head.find(' ');
    if (head.rfind("HTTP/1.", 0) != 0 || sp == std::string::npos) throw HttpError("bad http response", true);
    r.status = std::stoi(head.substr(sp + 1, 3));
    r.retry_after = std::atoi(detail::header(head, "Retry-After").c_str());
    r.body = raw.substr(he + 4);
    const std::string cl = detail::header(head, "Content-Length");
    if (detail::lower(detail::header(head, "Transfer-Encoding")).find("chunked") != std::string::npos)
        r.body = detail::dechunk(r.body);
    else if (!cl.empty())
        r.body.resize(std::stoul(cl));
    return r;
}

inline HttpResponse http_get(const std::string& url_str, int timeout_ms = 15'000) {
    return http_request("GET", url_str, {}, {}, timeout_ms);
}

}  // namespace cpeed::net
