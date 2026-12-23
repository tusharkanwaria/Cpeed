#pragma once
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include "url.hpp"

namespace cpeed::net {

struct NetError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

namespace detail {
inline std::string ssl_error() {
    char buf[256];
    const unsigned long e = ERR_get_error();
    if (!e) return std::strerror(errno);
    ERR_error_string_n(e, buf, sizeof buf);
    return buf;
}

// HTTPS_PROXY (CONNECT tunnel), honouring NO_PROXY host and domain-suffix entries.
inline bool proxy_for(const std::string& host, std::string& phost, std::uint16_t& pport) {
    const char* p = std::getenv("HTTPS_PROXY");
    if (!p || !*p) p = std::getenv("https_proxy");
    if (!p || !*p) return false;
    if (host == "localhost" || host == "::1" || host.rfind("127.", 0) == 0) return false;
    const char* np = std::getenv("NO_PROXY");
    if (!np) np = std::getenv("no_proxy");
    if (np) {
        std::string list = np;
        std::size_t start = 0;
        while (start <= list.size()) {
            auto end = list.find(',', start);
            if (end == std::string::npos) end = list.size();
            std::string entry = list.substr(start, end - start);
            start = end + 1;
            while (!entry.empty() && entry[0] == ' ') entry.erase(0, 1);
            if (entry.rfind("*.", 0) == 0) entry.erase(0, 1);
            if (entry.empty()) continue;
            if (entry == "*" || entry == host) return false;
            if (entry[0] == '.' && host.size() > entry.size() &&
                host.compare(host.size() - entry.size(), entry.size(), entry) == 0)
                return false;
            if (entry[0] != '.' && host.size() > entry.size() &&
                host.compare(host.size() - entry.size(), entry.size(), entry) == 0 &&
                host[host.size() - entry.size() - 1] == '.')
                return false;
        }
    }
    std::string s = p;
    if (s.find("://") == std::string::npos) s = "http://" + s;
    if (s.find('@') != std::string::npos)
        throw NetError("proxies with credentials are not supported");
    const Url u = parse_url(s);
    phost = u.host;
    pport = u.port;
    return true;
}
}  // namespace detail

// One TCP connection, optionally TLS (certificate and hostname verified against the
// system trust store, or SSL_CERT_FILE / SSL_CERT_DIR).
class Stream {
public:
    Stream() = default;
    ~Stream() { close(); }
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    void connect(const Url& url, int timeout_ms = 10'000) {
        close();
        std::string phost;
        std::uint16_t pport = 0;
        const bool via_proxy = url.tls && detail::proxy_for(url.host, phost, pport);
        tcp_connect(via_proxy ? phost : url.host, via_proxy ? pport : url.port, timeout_ms);
        if (via_proxy) tunnel(url, timeout_ms);
        if (url.tls) tls_handshake(url.host);
    }

    void write_all(const void* data, std::size_t n) {
        const auto* p = static_cast<const char*>(data);
        while (n > 0) {
            int w;
            if (ssl_) {
                w = SSL_write(ssl_, p, static_cast<int>(n));
                if (w <= 0) throw NetError("tls write failed: " + detail::ssl_error());
            } else {
                w = static_cast<int>(::send(fd_, p, n, MSG_NOSIGNAL));
                if (w < 0) {
                    if (errno == EINTR) continue;
                    throw NetError(std::string("write failed: ") + std::strerror(errno));
                }
            }
            p += w;
            n -= static_cast<std::size_t>(w);
        }
    }

    // Up to n bytes. Returns 0 if nothing arrived within timeout_ms.
    // Throws NetError when the peer closes or on any error.
    std::size_t read_some(void* buf, std::size_t n, int timeout_ms) {
        if (fd_ < 0) throw NetError("not connected");
        if (!(ssl_ && SSL_pending(ssl_) > 0)) {
            pollfd pfd{fd_, POLLIN, 0};
            const int r = ::poll(&pfd, 1, timeout_ms);
            if (r < 0) {
                if (errno == EINTR) return 0;
                throw NetError(std::string("poll failed: ") + std::strerror(errno));
            }
            if (r == 0) return 0;
        }
        if (ssl_) {
            const int r = SSL_read(ssl_, buf, static_cast<int>(n));
            if (r > 0) return static_cast<std::size_t>(r);
            const int err = SSL_get_error(ssl_, r);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) return 0;  // e.g. a session ticket
            if (err == SSL_ERROR_ZERO_RETURN) throw NetError("connection closed by peer");
            throw NetError("tls read failed: " + detail::ssl_error());
        }
        const auto r = ::recv(fd_, buf, n, 0);
        if (r > 0) return static_cast<std::size_t>(r);
        if (r == 0) throw NetError("connection closed by peer");
        if (errno == EINTR || errno == EAGAIN) return 0;
        throw NetError(std::string("read failed: ") + std::strerror(errno));
    }

    void close() {
        if (ssl_) {
            SSL_shutdown(ssl_);
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    bool connected() const { return fd_ >= 0; }

private:
    static SSL_CTX* context() {
        static SSL_CTX* ctx = [] {
            SSL_CTX* c = SSL_CTX_new(TLS_client_method());
            if (!c) throw NetError("SSL_CTX_new failed");
            SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
            SSL_CTX_set_verify(c, SSL_VERIFY_PEER, nullptr);
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
            // Servers often close without close_notify; HTTP framing still detects truncation.
            SSL_CTX_set_options(c, SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif
            if (SSL_CTX_set_default_verify_paths(c) != 1) throw NetError("cannot load CA certificates");
            return c;
        }();
        return ctx;
    }

    void tcp_connect(const std::string& host, std::uint16_t port, int timeout_ms) {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        const int rc = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
        if (rc != 0) throw NetError("cannot resolve " + host + ": " + gai_strerror(rc));
        std::string last = "no addresses";
        for (addrinfo* a = res; a; a = a->ai_next) {
            const int fd = ::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
            if (fd < 0) continue;
            timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);  // bounds connect() too
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);  // and blocking TLS reads
            if (::connect(fd, a->ai_addr, a->ai_addrlen) == 0) {
                const int one = 1;
                ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                fd_ = fd;
                break;
            }
            last = std::strerror(errno);
            ::close(fd);
        }
        ::freeaddrinfo(res);
        if (fd_ < 0) throw NetError("cannot connect to " + host + ":" + std::to_string(port) + ": " + last);
    }

    void tunnel(const Url& url, int timeout_ms) {
        const std::string target = url.host + ":" + std::to_string(url.port);
        const std::string req = "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n";
        write_all(req.data(), req.size());
        std::string resp;
        char c;
        while (resp.size() < 8192 && resp.find("\r\n\r\n") == std::string::npos) {
            if (read_some(&c, 1, timeout_ms) == 0) throw NetError("proxy timed out");
            resp += c;
        }
        const auto sp = resp.find(' ');
        if (sp == std::string::npos || resp.compare(sp + 1, 3, "200") != 0)
            throw NetError("proxy refused " + target + ": " + resp.substr(0, resp.find("\r\n")));
    }

    void tls_handshake(const std::string& host) {
        ssl_ = SSL_new(context());
        if (!ssl_) throw NetError("SSL_new failed");
        SSL_set_fd(ssl_, fd_);
        SSL_set_tlsext_host_name(ssl_, host.c_str());
        SSL_set1_host(ssl_, host.c_str());
        if (SSL_connect(ssl_) != 1) {
            const long v = SSL_get_verify_result(ssl_);
            std::string why = detail::ssl_error();
            if (v != X509_V_OK) why = std::string("certificate: ") + X509_verify_cert_error_string(v);
            throw NetError("tls handshake with " + host + " failed: " + why);
        }
    }

    int fd_{-1};
    SSL* ssl_{nullptr};
};

}  // namespace cpeed::net
