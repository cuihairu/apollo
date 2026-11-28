#pragma once

// Frame delineation (net M1 core · increment 1; net-abstraction §3 L1 frame
// format + §5.6 M1 row).
//
// One set of frame semantics shared by two paths (§5.6 M0 "one set of
// semantics, one layer"): the client path and the inter-process path differ
// only in transport and topology, the frame format is one.
//
// Wire shape (16B header + payload + 4B trailer check, all little-endian):
//   magic u16 (0x5041, byte order 'A''P')
//   ver   u8  (=1)
//   flags u8  (bit0 = control: the link's own frames Hello/Ack/Ping/Pong;
//                 payload frames are 0)
//   seq   u32 (monotonically increasing within a link; peers dedup by epoch)
//   len   u32 (payload byte count, excluding header and trailer check)
//   rsvd  u16 (=0)
//   hcrc  u16 (low 16 bits of the truncated CRC32C of the first 14 bytes —
//                 protects len, a bad header can be resynchronized)
//   payload len B
//   pcrc  u32 (CRC32C of the payload)
//
// Error tolerance boundary: bad header (magic/hcrc fail) → resynchronize
// byte-by-byte scanning for the next magic; len over the limit or trailer
// check failure → protocol error (the Parser result carries fatal, the link
// disconnects on it — payload-level corruption on a TCP stream can only be an
// implementation bug, silently skipping would mask a delineation slip).
//
// This layer does not interpret payload semantics: a business frame payload =
// u16 msg id + payload (same envelope discipline as offload_wire, the id
// belongs to the contract internal domain); control frame payload is defined
// by InterServerLink.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace apollo::net::link {

// CRC32C (Castagnoli, reflected polynomial 0x82F63B78).
// Check value: crc32c("123456789") == 0xE3069283.
std::uint32_t crc32c(const std::uint8_t* data, std::size_t size) noexcept;
std::uint32_t crc32c(const std::vector<std::uint8_t>& data) noexcept;

inline constexpr std::uint16_t kFrameMagic = 0x5041;  // 'A','P'
inline constexpr std::uint8_t kFrameVersion = 1;
inline constexpr std::size_t kFrameHeaderSize = 16;
inline constexpr std::size_t kFrameTailSize = 4;
inline constexpr std::uint32_t kFlagControl = 0x01;  // link's own frames
                                                     // (Hello/Ack/Ping/Pong)
inline constexpr std::uint32_t kFlagReliable = 0x02;  // reliable business
                                                      // frames: receiver dedups
                                                      // by seq + cumulative ack

// Payload limit (no legitimate inter-process message has a single frame over
// 1 MiB; going over is a protocol error and disconnects).
inline constexpr std::uint32_t kMaxPayload = 1024 * 1024;

struct Frame {
    std::uint8_t flags = 0;
    std::uint32_t seq = 0;
    std::vector<std::uint8_t> payload;
};

bool is_control(const Frame& frame) noexcept;

// Encode one frame appended to out. seq is allocated by the caller (the link
// layer).
void append_frame(std::vector<std::uint8_t>& out, std::uint32_t seq, std::uint8_t flags,
                  const std::uint8_t* payload, std::size_t size);

inline void append_frame(std::vector<std::uint8_t>& out, std::uint32_t seq, std::uint8_t flags,
                         const std::vector<std::uint8_t>& payload) {
    append_frame(out, seq, flags, payload.data(), payload.size());
}

// Streaming frame parsing. feed accepts a byte stream of any length, emitting
// frames as soon as a whole one is buffered; a partial frame is kept for the
// next feed.
struct ParseOutcome {
    std::vector<Frame> frames;
    // Protocol error (len over the limit / trailer check failure): when true,
    // frames are void and the link must disconnect.
    bool fatal = false;
    // Number of bytes dropped during resynchronization (bad-header scan;
    // observation face, not an error).
    std::size_t resync_dropped = 0;
};

class FrameParser {
public:
    // Feed bytes, emit complete frames. Once fatal=true the parser is void
    // (recreating it means new-link semantics).
    ParseOutcome feed(const std::uint8_t* data, std::size_t size);
    ParseOutcome feed(const std::vector<std::uint8_t>& data) {
        return feed(data.data(), data.size());
    }

    std::size_t buffered() const { return buf_.size(); }
    void reset();

private:
    std::vector<std::uint8_t> buf_;
};

}  // namespace apollo::net::link