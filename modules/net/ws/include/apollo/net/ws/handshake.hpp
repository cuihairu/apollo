#pragma once

// WebSocket upgrade handshake (a pure codec on top of the net M1 core — no
// sockets, no threads; transport and lifetime belong to the host pump). The
// gateway game entry and the interfaces HTTP upgrade route each drive this
// piece; it does not embed a connection model.
//
// RFC 6455 §4.2 server side: feed upgrade request bytes incrementally; once
// the header terminator (\r\n\r\n) is accumulated, the parser is ready.
// Parsing only extracts fields; validity is a separate criterion
// (is_valid_upgrade) — parse success ≠ legal upgrade. The caller must reject
// illegal upgrades explicitly with make_reject_response (the upgrade route
// never falls back to plain HTTP).
// Responses are just bytes: sending them belongs to the transport layer
// (same seam for TCP/TLS).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace apollo::net::ws {

// Sec-WebSocket-Accept (RFC 6455 §4.2.2: base64 of SHA-1(key + GUID)).
// An empty key or a digest failure returns an empty string — no fake responses.
std::string compute_accept_key(const std::string& client_key);

struct UpgradeRequest {
    std::string method;             // first request-line segment (must be GET)
    std::string path;               // second request-line segment (upgrade route criterion)
    std::string key;                // Sec-WebSocket-Key
    int version = 0;                // Sec-WebSocket-Version (must be 13)
    bool upgrade_websocket = false; // Upgrade header value contains websocket (case-insensitive)
    bool connection_upgrade = false;  // Connection header token list contains upgrade
};

class HandshakeParser {
public:
    enum class State { kNeedMore, kReady, kBad };

    // Incremental feed: once the header terminator is accumulated the state is
    // kReady (subsequent bytes belong to the frame layer — this parser eats
    // headers only); over the cap or an unparseable request/header line → kBad.
    State feed(const std::uint8_t* data, std::size_t size);
    State feed(const std::vector<std::uint8_t>& data) {
        return feed(data.data(), data.size());
    }

    // Bytes after the header (frame bytes sent in the same chunk as the
    // header) are handed to the frame layer here — meaningful only after
    // kReady; later feeds append to the remainder; taking it clears it.
    std::vector<std::uint8_t> take_remainder();

    // Valid only after kReady.
    const UpgradeRequest& request() const { return request_; }

    void reset();

private:
    bool parse_buffer();

    std::vector<std::uint8_t> buf_;
    UpgradeRequest request_;
    bool done_ = false;
};

// Upgrade validity criteria (RFC 6455 §4.2.1): GET, a 24-character base64
// key, version 13, Upgrade: websocket, and Connection containing the upgrade
// token. Complete fields from the parse layer + passing these criteria =
// the upgrade can be accepted.
bool is_valid_upgrade(const UpgradeRequest& request);

// The 101 response (including the computed Sec-WebSocket-Accept).
std::vector<std::uint8_t> make_accept_response(const std::string& client_key);

// The 400 rejection response (no fallback on the upgrade route: rejection
// means disconnect, with the reason carried in the body).
std::vector<std::uint8_t> make_reject_response(const std::string& reason);

}  // namespace apollo::net::ws
