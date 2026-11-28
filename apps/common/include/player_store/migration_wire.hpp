#pragma once

// Player migration wire face (P0-2 route 2, step 1; backup-revive §9.2 five-step ①②③
// accepted on the zone side): codecs for the six contracts 933-938. IDs are pinned to the
// generator's MsgId (offload_wire discipline — never hand-write a second copy of the protocol
// numbers); a full frame = MessageCodec header + little-endian body (the read side uses strict
// fixed-length slicing: out-of-range is rejected, as are trailing bytes). The M1 base acceptance
// handler demultiplexes by frame type (933/935/937 → the PlayerStore migration face; everything
// else passes straight through to dispatchRequest).
// Header-only direct-compile idiom (an app-domain file, not part of the game_session module).

#include "apollo/protocol/codec.hpp"
#include "apollo_contract.h"

#include <cstdint>
#include <string>
#include <vector>

namespace player_store {

namespace protocol = apollo::protocol;  // Self-contained: works with any include order (redeclaring
                                        // the same alias is legal)

namespace migration {

static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_freeze_request) == 933);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_freeze_reply) == 934);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_snapshot_request) == 935);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_snapshot_reply) == 936);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_handoff_request) == 937);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_handoff_reply) == 938);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_migrate_request) == 942);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_migrate_reply) == 943);

// ---- Payload structures (field order = contract 933-938 field order) ----

struct FreezeRequest {
    static constexpr std::uint16_t TYPE = 933;
    std::uint64_t player_id = 0;
    std::uint64_t request_id = 0;   // Orchestration correlation key (monotonically assigned by the manager)
};

struct FreezeReply {
    static constexpr std::uint16_t TYPE = 934;
    std::uint64_t player_id = 0;
    std::uint64_t request_id = 0;
    bool accepted = false;          // 1 = writes stopped (Transferring + journal segment queued)
    std::string error_message;
};

struct SnapshotRequest {
    static constexpr std::uint16_t TYPE = 935;
    std::uint64_t player_id = 0;
    std::uint64_t request_id = 0;
};

struct SnapshotReply {
    static constexpr std::uint16_t TYPE = 936;
    std::uint64_t player_id = 0;
    std::uint64_t request_id = 0;
    bool success = false;           // 1 = snapshot ready (the old side flushes before sending)
    std::string error_message;
    std::string profile_json;       // Player profile JSON (carried verbatim per ADR-007)
    std::uint64_t session_id = 0;   // Anchor session id (0 = no session)
    std::uint32_t gateway_id = 0;
    std::uint32_t home_zone_id = 0;
};

struct HandoffRequest {
    static constexpr std::uint16_t TYPE = 937;
    std::uint64_t player_id = 0;
    std::uint64_t request_id = 0;
    std::uint64_t new_epoch = 0;    // Assigned by the manager's directory advance
    std::uint64_t session_id = 0;   // Dual anchor for resume
    std::uint32_t gateway_id = 0;
    std::string source_host;        // Source zone (empty = the snapshot was pre-staged by the orchestration face)
    std::uint32_t source_port = 0;
};

struct HandoffReply {
    static constexpr std::uint16_t TYPE = 938;
    std::uint64_t player_id = 0;
    std::uint64_t request_id = 0;
    bool accepted = false;          // 1 = authority handed over (new epoch in effect; irrevocable thereafter)
    std::string error_message;
};

// Orchestration family (ops/fleetctl → manager → the 933/937 execution faces; five-step ①③④ runs in series)
struct MigrateRequest {
    static constexpr std::uint16_t TYPE = 942;
    std::uint64_t request_id = 0;   // Orchestration correlation key (assigned by the caller)
    std::uint64_t player_id = 0;
    std::string source_host;
    std::uint32_t source_port = 0;
    std::string target_host;
    std::uint32_t target_port = 0;
    std::uint32_t target_zone_id = 0;
};

struct MigrateReply {
    static constexpr std::uint16_t TYPE = 943;
    std::uint64_t request_id = 0;
    std::uint64_t player_id = 0;
    bool ok = false;                // 1 = all of five-step ①③④ succeeded (irrevocable thereafter)
    std::uint64_t new_epoch = 0;    // Value handed over at step ③ (= old epoch + 1)
    std::string error_message;
    std::int64_t freeze_ms = 0;
    std::int64_t handoff_ms = 0;
    std::int64_t total_ms = 0;
};

// Migration snapshot (in-process form of the 936 payload; shared by the three zone-side faces —
// ② read-out / ②' staging / ③ authority handover. error_message is empty on success)
struct SnapshotData {
    bool success = false;
    std::string error_message;
    std::string profile_json;       // Player profile JSON (verbatim per ADR-007)
    std::uint64_t session_id = 0;
    std::uint32_t gateway_id = 0;
    std::uint32_t home_zone_id = 0;
};

// ---- Write side (little-endian; put family mirrors offload_wire) ----

inline void put_u16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    for (int i = 0; i < 2; ++i) {
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    }
}

inline void put_u32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    }
}

inline void put_u64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        b.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    }
}

inline void put_bool(std::vector<std::uint8_t>& b, bool v) {
    b.push_back(v ? 1 : 0);
}

inline void put_str(std::vector<std::uint8_t>& b, const std::string& s) {
    put_u32(b, static_cast<std::uint32_t>(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}

inline std::vector<std::uint8_t> encodeBody(const FreezeRequest& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.player_id);
    put_u64(b, m.request_id);
    return b;
}

inline std::vector<std::uint8_t> encodeBody(const FreezeReply& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.player_id);
    put_u64(b, m.request_id);
    put_bool(b, m.accepted);
    put_str(b, m.error_message);
    return b;
}

inline std::vector<std::uint8_t> encodeBody(const SnapshotRequest& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.player_id);
    put_u64(b, m.request_id);
    return b;
}

inline std::vector<std::uint8_t> encodeBody(const SnapshotReply& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.player_id);
    put_u64(b, m.request_id);
    put_bool(b, m.success);
    put_str(b, m.error_message);
    put_str(b, m.profile_json);
    put_u64(b, m.session_id);
    put_u32(b, m.gateway_id);
    put_u32(b, m.home_zone_id);
    return b;
}

inline std::vector<std::uint8_t> encodeBody(const HandoffRequest& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.player_id);
    put_u64(b, m.request_id);
    put_u64(b, m.new_epoch);
    put_u64(b, m.session_id);
    put_u32(b, m.gateway_id);
    put_str(b, m.source_host);
    put_u32(b, m.source_port);
    return b;
}

inline std::vector<std::uint8_t> encodeBody(const HandoffReply& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.player_id);
    put_u64(b, m.request_id);
    put_bool(b, m.accepted);
    put_str(b, m.error_message);
    return b;
}

inline std::vector<std::uint8_t> encodeBody(const MigrateRequest& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.request_id);
    put_u64(b, m.player_id);
    put_str(b, m.source_host);
    put_u32(b, m.source_port);
    put_str(b, m.target_host);
    put_u32(b, m.target_port);
    put_u32(b, m.target_zone_id);
    return b;
}

inline std::vector<std::uint8_t> encodeBody(const MigrateReply& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.request_id);
    put_u64(b, m.player_id);
    put_bool(b, m.ok);
    put_u64(b, m.new_epoch);
    put_str(b, m.error_message);
    put_u64(b, static_cast<std::uint64_t>(m.freeze_ms));
    put_u64(b, static_cast<std::uint64_t>(m.handoff_ms));
    put_u64(b, static_cast<std::uint64_t>(m.total_ms));
    return b;
}

// Full-frame assembly (MessageCodec header + body; sequence plays no part in RPC
// correlation — correlation lives in the linkrpc layer, so it is set to 0)
template <typename T>
std::vector<std::uint8_t> encodeFrame(const T& msg, protocol::SessionID session_id = 0) {
    auto body = encodeBody(msg);
    protocol::MessageHeader header;
    header.magic = protocol::MessageHeader::MAGIC;
    header.version = protocol::MessageHeader::CURRENT_VERSION;
    header.type = T::TYPE;
    header.length = static_cast<std::uint32_t>(body.size());
    header.sequence = 0;
    header.sessionId = session_id;
    auto head = protocol::MessageCodec::encodeHeader(header);
    std::vector<std::uint8_t> frame;
    frame.reserve(head.size() + body.size());
    frame.insert(frame.end(), head.begin(), head.end());
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

// ---- Read side (strict fixed-length slicing: out-of-range is rejected; trailing bytes are
// rejected by done()) ----

class BodyReader {
public:
    explicit BodyReader(const std::vector<std::uint8_t>& wire, std::size_t off = 0)
        : wire_(wire), off_(off) {}

    bool u16(std::uint16_t& out) {
        if (off_ + 2 > wire_.size()) {
            return false;
        }
        out = static_cast<std::uint16_t>(wire_[off_]) |
              static_cast<std::uint16_t>(static_cast<std::uint16_t>(wire_[off_ + 1]) << 8);
        off_ += 2;
        return true;
    }

    bool u32(std::uint32_t& out) {
        if (off_ + 4 > wire_.size()) {
            return false;
        }
        out = 0;
        for (int i = 0; i < 4; ++i) {
            out |= static_cast<std::uint32_t>(wire_[off_ + i]) << (8 * i);
        }
        off_ += 4;
        return true;
    }

    bool u64(std::uint64_t& out) {
        if (off_ + 8 > wire_.size()) {
            return false;
        }
        out = 0;
        for (int i = 0; i < 8; ++i) {
            out |= static_cast<std::uint64_t>(wire_[off_ + i]) << (8 * i);
        }
        off_ += 8;
        return true;
    }

    bool boolean(bool& out) {
        std::uint8_t v = 0;
        if (off_ + 1 > wire_.size()) {
            return false;
        }
        v = wire_[off_++];
        out = v != 0;
        return true;
    }

    bool str(std::string& out) {
        std::uint32_t n = 0;
        if (!u32(n) || off_ + n > wire_.size()) {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(wire_.data()) + off_, n);
        off_ += n;
        return true;
    }

    bool done() const { return off_ == wire_.size(); }

private:
    const std::vector<std::uint8_t>& wire_;
    std::size_t off_;
};

inline bool decodeBody(BodyReader& r, FreezeRequest& m) {
    return r.u64(m.player_id) && r.u64(m.request_id);
}

inline bool decodeBody(BodyReader& r, FreezeReply& m) {
    return r.u64(m.player_id) && r.u64(m.request_id) && r.boolean(m.accepted)
           && r.str(m.error_message);
}

inline bool decodeBody(BodyReader& r, SnapshotRequest& m) {
    return r.u64(m.player_id) && r.u64(m.request_id);
}

inline bool decodeBody(BodyReader& r, SnapshotReply& m) {
    return r.u64(m.player_id) && r.u64(m.request_id) && r.boolean(m.success)
           && r.str(m.error_message) && r.str(m.profile_json) && r.u64(m.session_id)
           && r.u32(m.gateway_id) && r.u32(m.home_zone_id);
}

inline bool decodeBody(BodyReader& r, HandoffRequest& m) {
    return r.u64(m.player_id) && r.u64(m.request_id) && r.u64(m.new_epoch)
           && r.u64(m.session_id) && r.u32(m.gateway_id) && r.str(m.source_host)
           && r.u32(m.source_port);
}

inline bool decodeBody(BodyReader& r, HandoffReply& m) {
    return r.u64(m.player_id) && r.u64(m.request_id) && r.boolean(m.accepted)
           && r.str(m.error_message);
}

inline bool decodeBody(BodyReader& r, MigrateRequest& m) {
    return r.u64(m.request_id) && r.u64(m.player_id) && r.str(m.source_host)
           && r.u32(m.source_port) && r.str(m.target_host) && r.u32(m.target_port)
           && r.u32(m.target_zone_id);
}

inline bool decodeBody(BodyReader& r, MigrateReply& m) {
    std::uint64_t timing = 0;
    return r.u64(m.request_id) && r.u64(m.player_id) && r.boolean(m.ok)
           && r.u64(m.new_epoch) && r.str(m.error_message)
           && r.u64(timing) && (m.freeze_ms = static_cast<std::int64_t>(timing), true)
           && r.u64(timing) && (m.handoff_ms = static_cast<std::int64_t>(timing), true)
           && r.u64(timing) && (m.total_ms = static_cast<std::int64_t>(timing), true);
}

// Full-frame parsing (type must be exactly T::TYPE; frame length must match header.length;
// parseHeader's throwing faces — truncation/bad magic — are normalized to false here).
template <typename T>
bool decodeFrame(const std::vector<std::uint8_t>& frame, T& out,
                 protocol::SessionID& session_id) {
    protocol::MessageHeader header;
    try {
        header = protocol::MessageCodec::parseHeader(frame);
    } catch (...) {
        return false;
    }
    if (header.type != T::TYPE) {
        return false;
    }
    if (frame.size() != sizeof(protocol::MessageHeader) + header.length) {
        return false;
    }
    session_id = header.sessionId;
    BodyReader r(frame, sizeof(protocol::MessageHeader));
    return decodeBody(r, out) && r.done();
}

} // namespace migration
} // namespace player_store
