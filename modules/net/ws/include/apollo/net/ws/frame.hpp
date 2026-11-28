#pragma once

// WebSocket frame codec (RFC 6455 §5; server side, pure codec — no sockets,
// no threads; incremental feed semantics mirror the link FrameParser: feed
// any-length byte streams and frames are produced once complete).
//
// Direction semantics: this parser reads client → server frames and enforces
// masking (unmasked means a fatal protocol error); encode produces
// server → client frames, unmasked (RFC §5.1).
//
// Error discipline matches the link frame layer: a protocol error is fatal,
// meaning disconnect, with no resynchronization (a ws stream has no magic
// anchor; silently skipping would misalign it permanently):
//   nonzero RSV bits / unmasked client frames / fragmented control frames /
//   control frame payload > 125 / reserved opcodes / declared length over
//   the cap / broken fragment sequences (orphan continuation, a new data
//   frame mid-fragmentation) / a close payload of exactly 1 byte.
//
// Control frames never enter application messages: ping → a pong reply is
// queued (payload echoed back); pong → accepted silently; close →
// peer_closed is set and a close reply is queued (echoing the code).
// Only application frames (text/binary, including reassembled fragments)
// enter messages — the host feeds the payload onward as the upper-layer
// application frame byte stream to the link frame parser.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace apollo::net::ws {

enum class OpCode : std::uint8_t {
    kContinuation = 0x00,
    kText = 0x01,
    kBinary = 0x02,
    kClose = 0x08,
    kPing = 0x09,
    kPong = 0x0A,
};

struct Message {
    OpCode opcode = OpCode::kBinary;  // a fragmented message takes the first fragment's opcode
    std::vector<std::uint8_t> payload;
};

// Message size cap (2 MiB by default: link frame cap of 1 MiB + 20B of
// header/trailer headroom + tolerance for fragmentation).
inline constexpr std::size_t kDefaultMaxMessage = 2 * 1024 * 1024;

class FrameParser {
public:
    explicit FrameParser(std::size_t max_message_bytes = kDefaultMaxMessage)
        : max_message_(max_message_bytes) {}

    struct Outcome {
        // Complete application messages (after fragment reassembly).
        std::vector<Message> messages;
        // Protocol error: when true, this frame stream must no longer be trusted and the host must disconnect.
        bool fatal = false;
        // The peer initiated the close: the host echoes the reply (pending_control) and then disconnects.
        bool peer_closed = false;
        // Control-frame replies (pong / close echo); the host sends them back to the peer verbatim.
        std::vector<std::uint8_t> pending_control;
    };

    Outcome feed(const std::uint8_t* data, std::size_t size);
    Outcome feed(const std::vector<std::uint8_t>& data) {
        return feed(data.data(), data.size());
    }

    std::size_t buffered() const { return buf_.size(); }
    void reset();

private:
    std::vector<std::uint8_t> buf_;
    bool in_fragment_ = false;
    OpCode first_opcode_ = OpCode::kBinary;
    std::vector<std::uint8_t> fragment_;
    std::size_t max_message_;
};

// Server-to-client frame emission (FIN=1, unmasked). Supports all len7 / ext16 / ext64 paths.
void append_frame(std::vector<std::uint8_t>& out, OpCode opcode,
                  const std::uint8_t* payload, std::size_t size);
inline void append_frame(std::vector<std::uint8_t>& out, OpCode opcode,
                         const std::vector<std::uint8_t>& payload) {
    append_frame(out, opcode, payload.data(), payload.size());
}

// Close reply (0x88 + code + reason, unmasked).
void append_close(std::vector<std::uint8_t>& out, std::uint16_t code,
                  const char* reason);

}  // namespace apollo::net::ws
