#include "admin/metrics_http.hpp"

#if !defined(_WIN32)

#include "apollo/net/link/tcp_transport.hpp"

#include <cstring>
#include <sstream>

namespace apollo::admin {

namespace {

// Read the full response text (walks line by line with getline semantics, no
// internal state -- with no bound on the response length, Content-Length would
// settle it in one shot; this implementation does not parse headers and simply
// stops at EOF)
constexpr std::size_t kReadChunk = 4096;

}  // namespace

MetricsHttp::MetricsHttp(MetricsHttpConfig config, MetricsHub& hub)
    : config_(std::move(config)), hub_(hub) {}

bool MetricsHttp::start() {
    if (listener_.listening()) {
        return true;
    }
    return listener_.start(config_.host, config_.port);
}

void MetricsHttp::stop() {
    listener_.close();
    conns_.clear();
}

std::uint16_t MetricsHttp::port() const { return listener_.port(); }

std::size_t MetricsHttp::connections() const { return conns_.size(); }

std::uint64_t MetricsHttp::served() const {
    return served_.load(std::memory_order_relaxed);
}

std::uint64_t MetricsHttp::refused() const {
    return refused_.load(std::memory_order_relaxed);
}

std::uint64_t MetricsHttp::aborted() const {
    return aborted_.load(std::memory_order_relaxed);
}

void MetricsHttp::accept_new() {
    for (;;) {
        auto transport = listener_.accept();
        if (transport == nullptr) {
            break;  // No new connections this tick
        }
        if (conns_.size() >= config_.max_connections) {
            ++refused_;  // Over the cap: count as refused (destroying the
                         // transport closes the fd)
            continue;
        }
        Conn conn;
        conn.transport = std::move(transport);
        conn.deadline_ms = 0;  // The host pump injects the clock within this
                               // same tick
        conns_.push_back(std::move(conn));
    }
}

void MetricsHttp::pump(std::uint64_t now_ms) {
    if (!listener_.listening()) {
        return;
    }
    accept_new();

    for (std::size_t i = 0; i < conns_.size();) {
        Conn& conn = conns_[i];
        if (conn.deadline_ms == 0) {
            conn.deadline_ms = now_ms;  // Stamp the clock as soon as it is
                                        // entered in the table
        }
        if (now_ms - conn.deadline_ms > config_.write_timeout_ms) {
            ++aborted_;  // Timed out before the request was complete or the
                         // response drained; drop it (a slow consumer must not
                         // pin a connection slot)
            conn.transport->close();
            conns_.erase(conns_.begin() + i);
            continue;
        }
        if (!conn.queued) {
            if (!read_and_maybe_answer(conn, now_ms)) {
                ++aborted_;  // Read side <0 = peer closed or errored: drop the
                             // connection
                conn.transport->close();
                conns_.erase(conns_.begin() + i);
                continue;
            }
            if (!conn.queued) {
                ++i;  // Request headers incomplete; try again next tick
                continue;
            }
            continue;  // Response was generated this tick -- advance the
                       // write-out next tick (the outbound box advances per
                       // tick)
        }
        if (!write_out(conn)) {
            ++aborted_;  // Write error = peer already closed
            conn.transport->close();
            conns_.erase(conns_.begin() + i);
            continue;
        }
        if (conn.sent >= conn.response.size()) {
            conn.transport->close();
            ++served_;
            conns_.erase(conns_.begin() + i);
            continue;
        }
        ++i;
    }
}

bool MetricsHttp::read_and_maybe_answer(Conn& conn, std::uint64_t now_ms) {
    std::uint8_t buf[kReadChunk];
    for (;;) {
        const int n = conn.transport->read(buf, sizeof buf);
        if (n < 0) {
            return false;  // Peer closed or errored (the TCP seam contract)
        }
        if (n == 0) {
            break;  // No data this tick (EAGAIN, not a disconnect)
        }
        conn.recv.append(reinterpret_cast<const char*>(buf),
                         static_cast<std::size_t>(n));
    }
    if (conn.queued) {
        return true;
    }
    if (conn.recv.find("\r\n\r\n") == std::string::npos) {
        return true;  // Request headers incomplete
    }
    conn.recv.erase(conn.recv.find("\r\n\r\n") + 4);  // Single-response
                                                      // semantics; discard the
                                                      // surplus
    const std::string body = hub_.render(now_ms);
    std::ostringstream out;
    if (conn.recv.rfind("GET /metrics", 0) == 0) {
        out << "HTTP/1.1 200 OK\r\n"
            << "Content-Type: text/plain; version=0.0.4\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n\r\n"
            << body;
    } else {
        const std::string msg = "Not Found\r\n";
        out << "HTTP/1.1 404 Not Found\r\n"
            << "Content-Type: text/plain; charset=utf-8\r\n"
            << "Content-Length: " << msg.size() << "\r\n"
            << "Connection: close\r\n\r\n"
            << msg;
    }
    conn.response = out.str();
    conn.queued = true;
    return true;
}

bool MetricsHttp::write_out(Conn& conn) {
    const std::uint8_t* data = reinterpret_cast<const std::uint8_t*>(
                                    conn.response.data()) +
                                conn.sent;
    const std::size_t rest = conn.response.size() - conn.sent;
    const int n = conn.transport->write(data, rest);
    if (n < 0) {
        return false;  // Write failed (broken pipe)
    }
    conn.sent += static_cast<std::size_t>(n);  // Short write: push the rest on
                                               // the next tick
    return true;
}

}  // namespace apollo::admin

#endif  // !_WIN32
