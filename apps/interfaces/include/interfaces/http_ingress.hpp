#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace apollo::net::tls {
class TlsServerContext;
}

namespace interfaces {

// Standalone interfaces HTTP/HTTPS ingress (L45 batch 4; the process-shell
// hosting face of docs/zh/index.md:40 "payment and channel callbacks are
// received by the optional interfaces HTTP/HTTPS ingress"). Pure pump model
// (zero internal threads, driven by the host's pump(), observer callbacks
// all on the pump thread) — the same transport/lifecycle discipline as the
// gateway ingress. The ws-side outbound face (platform reply send) opens
// with L50 business wiring (a thread-delivery seam will be added then).
//
// Route isolation discipline (todo L45): WS only rides the dedicated upgrade
// route (independent connection lifecycle, not fed to the HTTP handler);
// HTTP routes do not accept upgrades (400); a plain HTTP request on the
// upgrade route does not fall back (400). Responses are always
// Connection: close (one connection per request; keep-alive revisited at
// L50 business wiring).
//
// Budget face: request head 8 KiB cap (431); request body 1 MiB cap (413,
// rejected once the head is complete); request timeout requestTimeout
// (0 = unlimited; >0 = 408 and disconnect if unfinished within T of the
// first byte); concurrency cap maxConnections. tls null = plaintext HTTP
// (TcpListener base); non-null = HTTPS (TlsListener base, credentials must
// already be loaded).
//
// Windows: the link TCP/TLS base is not in the M1 batch (POSIX only) — this
// factory falls back to a null stub on Windows (compile-time fork with the
// same signature).

using ConnectionID = std::uint64_t;

struct ClientEndpoint {
    std::string address;
    std::uint16_t port{0};
};

enum class DisconnectReason {
    NormalClose,
    TransportError,
    Rejected,
};

struct HttpRequest {
    std::string method;
    std::string path;
    std::vector<std::pair<std::string, std::string>> headers;  // Names lowercased
    std::vector<std::uint8_t> body;
    // Byte-identical original request frame (request line + headers + the
    // declared-length body). Signature-verification fidelity face (todo L62):
    // the headers face is lowercased and the body face only carries the
    // declared body length — if a channel spec signs by original header
    // casing or over the whole frame, this is the only place the original
    // form survives.
    std::vector<std::uint8_t> raw_request;
};

struct HttpResponse {
    int status = 200;
    std::string reason = "OK";
    std::vector<std::pair<std::string, std::string>> headers;  // Extra headers (optional)
    std::vector<std::uint8_t> body;
    // Content-Length / Connection: close are added uniformly by the ingress;
    // no need to fill them in by hand.
};

using HttpHandler = std::function<HttpResponse(const HttpRequest&)>;

class IHttpIngressObserver {
public:
    virtual ~IHttpIngressObserver() = default;

    // One HTTP reply completed (including 4xx budget/route rejections;
    // ws upgrade acceptance is not on this face).
    virtual void onHttpHandled(ConnectionID connectionId, const HttpRequest& request,
                               int status) = 0;
    // WS dedicated-route lifecycle (upgrade accepted / binary framed / closed).
    virtual void onWsOpened(ConnectionID connectionId, const ClientEndpoint& endpoint) = 0;
    virtual void onWsBinary(ConnectionID connectionId, std::span<const std::uint8_t> payload) = 0;
    virtual void onWsClosed(ConnectionID connectionId, DisconnectReason reason) = 0;
};

struct HttpIngressConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 0;
    apollo::net::tls::TlsServerContext* tls = nullptr;  // Null = plaintext http
    std::size_t maxConnections = 0;
    std::uint64_t connectionIdBase = 0;  // ID-range base (parallel listeners occupy mutually exclusive ranges)
    // Request timeout budget (0 = unlimited): if unfinished within T of the
    // first request byte (incomplete head/body) → 408 + disconnect. Under
    // channel-callback retry semantics, a wedged half-request does not
    // consume the concurrency budget.
    std::chrono::milliseconds requestTimeout{0};
};

class HttpIngressServer {
public:
    virtual ~HttpIngressServer() = default;

    virtual void start() = 0;
    virtual void stop() = 0;
    virtual void pump() {}
    virtual std::uint16_t listenPort() const { return 0; }
    virtual void beginDrain() {}
    virtual std::size_t activeConnections() const { return 0; }
    virtual std::vector<ConnectionID> connectionIds() const { return {}; }

    // Route registration (effective before start). An HTTP route maps any
    // path to one handler (all methods); a ws route = dedicated upgrade
    // route (independent lifecycle, not fed to the http handler).
    virtual void setHttpRoute(std::string path, HttpHandler handler) = 0;
    virtual void setWsRoute(std::string path) = 0;

    virtual void setObserver(IHttpIngressObserver* observer) = 0;
};

std::unique_ptr<HttpIngressServer> makeHttpIngressServer(const HttpIngressConfig& config);

} // namespace interfaces
