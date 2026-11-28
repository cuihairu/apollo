#pragma once

// Wire face for crediting settlement scores (P1 core business and settlement migration;
// contracts 958/959): World gameplay-domain settlements are recorded as a returned business
// request — anchor write authority lives in Base (after the L19 data-ownership switch, World
// no longer holds anchor pointers across the boundary). The dialing base is StoreDial (same
// family as migration); the Base acceptance face is PlayerStore M1 dispatch (sharing the
// 933/935/937 demultiplexing).
//
// Idempotency contract: deduplication of repeated deliveries belongs to the caller's ledger
// (World-side SettlementLedger applied flag + retry top-up); Base only accepts and does not
// adjudicate replays — the same semantics as local anchor crediting (the AvatarRewardSink
// idempotency face = exp key + mark_dirty persisted through SaveQueue). When the anchor is
// temporarily unavailable (offline or Transferring during migration) → accepted=0, and the
// caller keeps the entry pending a top-up.
// Header-only direct-compile idiom (an app-domain file, not part of the game_session module).

#include "apollo/protocol/codec.hpp"
#include "apollo_contract.h"
#include "player_store/migration_wire.hpp"  // Reuse encodeFrame/decodeFrame/BodyReader from the same family

#include <cstdint>
#include <string>
#include <vector>

namespace player_store {

namespace protocol = apollo::protocol;  // Self-contained: works with any include order (redeclaring
                                        // the same alias is legal)

namespace business {

// Codec primitives are reused from the migration family (same directory, same idiom):
// put_*/BodyReader all live in the player_store::migration namespace.
using migration::put_u32;
using migration::put_u64;
using migration::put_bool;
using migration::put_str;
using migration::BodyReader;

static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_score_credit_request) == 958);
static_assert(static_cast<std::uint16_t>(apollo::contract::gen::MsgId::player_score_credit_reply) == 959);

// ---- Payload structures (field order = contract 958/959 field order) ----

struct ScoreCreditRequest {
    static constexpr std::uint16_t TYPE = 958;
    std::uint64_t request_id = 0;    // Caller correlation id (correlates a single delivery; not stable across retries)
    std::uint64_t player_id = 0;
    std::int64_t score = 0;          // Settlement score (feeds the exp key)
    std::uint32_t source_zone_id = 0; // Originating gameplay domain (diagnostics)
    std::uint64_t settlement_id = 0; // Stable gameplay/settlement id (invariant across retries / lost-reply replays; 0 = legacy contract)
};

struct ScoreCreditReply {
    static constexpr std::uint16_t TYPE = 959;
    std::uint64_t request_id = 0;
    std::uint64_t player_id = 0;
    bool accepted = false;           // 1 = committed to the anchor's long-term state; 0 = not yet writable (kept pending a top-up)
    std::string error_message;
    std::uint64_t settlement_id = 0; // Echoes the stable gameplay/settlement id (correlation/diagnostics)
    bool duplicate = false;          // 1 = replay of an already-accepted settlement id — no further crediting
};

inline std::vector<std::uint8_t> encodeBody(const ScoreCreditRequest& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.request_id);
    put_u64(b, m.player_id);
    put_u64(b, static_cast<std::uint64_t>(m.score));
    put_u32(b, m.source_zone_id);
    put_u64(b, m.settlement_id);
    return b;
}

inline std::vector<std::uint8_t> encodeBody(const ScoreCreditReply& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.request_id);
    put_u64(b, m.player_id);
    put_bool(b, m.accepted);
    put_str(b, m.error_message);
    put_u64(b, m.settlement_id);
    put_bool(b, m.duplicate);
    return b;
}

// ---- D19 real field-evolution compatibility (legacy shape = 4-field request / 4-field reply) ----
// 958/959 each evolved once: request+reply gained settlement_id, and the reply gained duplicate.
// While un-upgraded peers coexist, legacy-shape bytes must still interoperate:
//   Legacy writes, new reads: a legacy-peer frame is decoded and accepted by the new end —
//     the missing tail fields take defaults (settlement_id=0 keeps the existing "legacy
//     contract records no replays" loop semantics, duplicate=false);
//   New writes, legacy reads: the new end echoes replies in the request's frame shape
//     (score_credit_request_legacy_shape + handlePlayerScoreCreditRequest) — a legacy-shape
//     request gets a legacy-shape reply and a new-shape request gets the full-field reply;
//     the whole-frame rejection semantics of new frames against a true legacy peer are
//     verified against the decodeFrameLegacyStrict sample (a snapshot of the legacy peer's
//     implementation: common prefix + done()) — a legacy-peer rejection → structured
//     ERROR → the caller keeps the entry pending a top-up (no false acceptance, no crash).

inline std::vector<std::uint8_t> encodeBodyLegacy(const ScoreCreditRequest& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.request_id);
    put_u64(b, m.player_id);
    put_u64(b, static_cast<std::uint64_t>(m.score));
    put_u32(b, m.source_zone_id);
    return b;
}

inline std::vector<std::uint8_t> encodeBodyLegacy(const ScoreCreditReply& m) {
    std::vector<std::uint8_t> b;
    put_u64(b, m.request_id);
    put_u64(b, m.player_id);
    put_bool(b, m.accepted);
    put_str(b, m.error_message);
    return b;
}

inline bool decodeBody(BodyReader& r, ScoreCreditRequest& m) {
    std::uint64_t score = 0;
    const bool common = r.u64(m.request_id) && r.u64(m.player_id) &&
                        r.u64(score) && r.u32(m.source_zone_id);
    if (!common) {
        return false;
    }
    m.score = static_cast<std::int64_t>(score);
    if (r.done()) {
        m.settlement_id = 0;  // Legacy-peer frame: tail stable settlement id missing (0 = legacy contract)
        return true;
    }
    return r.u64(m.settlement_id);
}

inline bool decodeBody(BodyReader& r, ScoreCreditReply& m) {
    const bool common = r.u64(m.request_id) && r.u64(m.player_id) &&
                        r.boolean(m.accepted) && r.str(m.error_message);
    if (!common) {
        return false;
    }
    if (r.done()) {
        // Legacy-peer reply: no stable settlement id / replay flag; do not pollute the new face
        m.settlement_id = 0;
        m.duplicate = false;
        return true;
    }
    return r.u64(m.settlement_id) && r.boolean(m.duplicate);
}

// Snapshot of the legacy peer implementation (strict done()): how historical old code reads
// 958/959 — it consumes only the common prefix fields and rejects the whole frame if any
// trailing bytes remain (the new-write/legacy-read sample is verified against this contract).
inline bool decodeBodyLegacyStrict(BodyReader& r, ScoreCreditRequest& m) {
    std::uint64_t score = 0;
    return r.u64(m.request_id) && r.u64(m.player_id) && r.u64(score)
           && r.u32(m.source_zone_id)
           && (m.score = static_cast<std::int64_t>(score), true);
}

inline bool decodeBodyLegacyStrict(BodyReader& r, ScoreCreditReply& m) {
    return r.u64(m.request_id) && r.u64(m.player_id) && r.boolean(m.accepted)
           && r.str(m.error_message);
}

// Request frame-shape probe (replies echo the request's shape): common prefix consumed with
// nothing left = legacy shape (no settlement_id tail). Classify by shape, not by value — a
// new-shape request with an explicit settlement_id=0 is still new-shape.
inline bool score_credit_request_legacy_shape(
    const std::vector<std::uint8_t>& frame) {
    try {
        const auto header = protocol::MessageCodec::parseHeader(frame);
        if (header.type != ScoreCreditRequest::TYPE) {
            return false;
        }
        BodyReader r(frame, sizeof(protocol::MessageHeader));
        std::uint64_t a = 0, b = 0, c = 0;
        std::uint32_t d = 0;
        return r.u64(a) && r.u64(b) && r.u64(c) && r.u32(d) && r.done();
    } catch (...) {
        return false;
    }
}

// Legacy-shape frame assembly/parsing (header shared with the migration family; body carries
// only the legacy fields).
inline std::vector<std::uint8_t> encodeLegacyFrame(std::vector<std::uint8_t> body,
                                                   std::uint16_t type,
                                                   protocol::SessionID session_id) {
    protocol::MessageHeader header;
    header.magic = protocol::MessageHeader::MAGIC;
    header.version = protocol::MessageHeader::CURRENT_VERSION;
    header.type = type;
    header.length = static_cast<std::uint32_t>(body.size());
    header.sequence = 0;
    header.sessionId = session_id;
    auto head = protocol::MessageCodec::encodeHeader(header);
    body.insert(body.begin(), head.begin(), head.end());
    return body;
}

inline std::vector<std::uint8_t> encodeFrameLegacy(const ScoreCreditRequest& m,
                                                  protocol::SessionID session_id = 0) {
    return encodeLegacyFrame(encodeBodyLegacy(m), ScoreCreditRequest::TYPE, session_id);
}

inline std::vector<std::uint8_t> encodeFrameLegacy(const ScoreCreditReply& m,
                                                  protocol::SessionID session_id = 0) {
    return encodeLegacyFrame(encodeBodyLegacy(m), ScoreCreditReply::TYPE, session_id);
}

// Legacy peer implementation snapshot for frame reads: the historical old decodeFrame —
// common prefix + strict done() (rejects trailing bytes). This is the sample contract for
// whole-frame rejection of new-shape frames by a true legacy peer.
template <typename T, typename DecodeLegacy>
bool decodeFrameLegacyStrictImpl(const std::vector<std::uint8_t>& frame, T& out,
                                 protocol::SessionID& session_id, DecodeLegacy decode) {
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
    return decode(r, out) && r.done();
}

inline bool decodeFrameLegacyStrict(const std::vector<std::uint8_t>& frame,
                                    ScoreCreditRequest& out,
                                    protocol::SessionID& session_id) {
    return decodeFrameLegacyStrictImpl(
        frame, out, session_id,
        [](BodyReader& r, ScoreCreditRequest& m) { return decodeBodyLegacyStrict(r, m); });
}

inline bool decodeFrameLegacyStrict(const std::vector<std::uint8_t>& frame,
                                    ScoreCreditReply& out,
                                    protocol::SessionID& session_id) {
    return decodeFrameLegacyStrictImpl(
        frame, out, session_id,
        [](BodyReader& r, ScoreCreditReply& m) { return decodeBodyLegacyStrict(r, m); });
}

inline std::vector<std::uint8_t> encodeFrame(const ScoreCreditRequest& m,
                                             protocol::SessionID session_id = 0) {
    return migration::encodeFrame(m, session_id);
}

inline std::vector<std::uint8_t> encodeFrame(const ScoreCreditReply& m,
                                             protocol::SessionID session_id = 0) {
    return migration::encodeFrame(m, session_id);
}

inline bool decodeFrame(const std::vector<std::uint8_t>& frame, ScoreCreditRequest& out,
                        protocol::SessionID& session_id) {
    return migration::decodeFrame(frame, out, session_id);
}

inline bool decodeFrame(const std::vector<std::uint8_t>& frame, ScoreCreditReply& out,
                        protocol::SessionID& session_id) {
    return migration::decodeFrame(frame, out, session_id);
}

} // namespace business

} // namespace player_store
