#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>

namespace cpeed::net {

struct Url {
    bool tls{};
    std::string host;
    std::uint16_t port{};
    std::string target;  // path and query, starting with '/'

    // Host header value: port only when it is not the scheme default.
    std::string authority() const {
        const bool default_port = port == (tls ? 443 : 80);
        return default_port ? host : host + ":" + std::to_string(port);
    }
};

// Accepts http, https, ws and wss URLs. IPv6 literals are not supported.
inline Url parse_url(const std::string& s) {
    Url u;
    const auto scheme_end = s.find("://");
    if (scheme_end == std::string::npos) throw std::invalid_argument("bad url: " + s);
    const std::string scheme = s.substr(0, scheme_end);
    if (scheme == "https" || scheme == "wss") u.tls = true;
    else if (scheme == "http" || scheme == "ws") u.tls = false;
    else throw std::invalid_argument("unsupported scheme: " + s);
    const auto rest = s.substr(scheme_end + 3);
    const auto slash = rest.find_first_of("/?");
    std::string hostport = rest.substr(0, slash);
    u.target = slash == std::string::npos ? "/" : rest.substr(slash);
    if (u.target[0] == '?') u.target.insert(0, "/");
    const auto colon = hostport.rfind(':');
    if (colon != std::string::npos) {
        const auto p = std::stoul(hostport.substr(colon + 1));
        if (p == 0 || p > 65535) throw std::invalid_argument("bad port: " + s);
        u.port = static_cast<std::uint16_t>(p);
        hostport.resize(colon);
    } else {
        u.port = u.tls ? 443 : 80;
    }
    if (hostport.empty()) throw std::invalid_argument("missing host: " + s);
    u.host = hostport;
    return u;
}

}  // namespace cpeed::net
