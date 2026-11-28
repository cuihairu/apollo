#pragma once
//
// 932 internal_envelope codec seam (remote-entity-call quartet, semantic
// layer batch: InternalMessageEnvelope lands as the first contract item;
// field order = generated header table order, which is the single source of
// truth).
//
// This seam consolidates the 12-field packing/unpacking plus trace length
// validation so the calling faces (gateway send face / cell receive face) do
// not duplicate field index knowledge. Division of labor with the wire layer:
//   wire::append_envelope/decode_envelope = the linear envelope of a u16 id +
//     payload (generic);
//   trace::pack_envelope/unpack_envelope = the 932 field-level codec (the
//     envelope's inner type).
// Link send: pack(932) → link->send(932, …) (InterServerLink::send wraps its
// own u16 envelope, so feeding it the pack output gives the whole-frame
// payload); receive: wire strips the u16 → unpack.

#include <cstdint>
#include <string>
#include <vector>

#include "apollo/net/linktrace/trace_context.hpp"

namespace apollo::net::trace {

// Envelope flag bits (contract desc terms: bit0 = sampled trace hit)
inline constexpr std::int32_t kFlagSampled = 0x1;

// Four-way classification of the envelope inner type (remote-entity-call §6;
// 0 = unclassified)
enum class EnvelopeKind : std::int32_t {
    Unclassified = 0,
    EntityMethodCall = 1,
    RouteControl = 2,
    LifecycleEvent = 3,
    ReplicationCommand = 4,
};

struct EnvelopeFields {
    EnvelopeKind message_type = EnvelopeKind::Unclassified;
    std::int32_t flags = 0;                  // bit0 = sampled (cross-checked between pack/unpack and trace)
    std::uint64_t request_id = 0;
    std::string source_app;
    std::string target_app;
    std::uint64_t entity_id = 0;
    std::string method_alias;
    std::uint64_t route_version = 0;
    std::uint64_t authority_epoch = 0;
    TraceContext trace;                      // Empty trace_id = no trace carried
    std::vector<std::uint8_t> payload;       // u16 LE id + contract payload (inner layer is self-identifying)
    // Routing hints (multi-cell batch; 0 = not carried): the gateway maps the
    // target cell and space from RouteSnapshot into the envelope — the World
    // management side uses these to route simulation input to the cell owning
    // the space (ruled by its own authoritative assignment table; the hints
    // are a secondary source of truth), without going through the directory
    // proxy for every message.
    std::uint64_t cell_id = 0;
    std::uint64_t space_id = 0;
};

// false = contract-face mismatch (does not happen in normal packing; out is
// cleared). Flag bit0 is set from has_trace() && sampled — a message with no
// trace carrier does not carry the sampling bit.
bool pack_envelope(const EnvelopeFields& in, std::vector<std::uint8_t>& out);

// false = field-level invalidity (trace length not 16/8B, payload flag set
// but fewer than u16 bytes present, trailing bytes); out content is not
// promised.
bool unpack_envelope(const std::uint8_t* data, std::size_t size, EnvelopeFields& out);

// Payload linear split (u16 LE id + payload body) — dual to
// wire::append_envelope; the receive side strips the inner id then calls
// decode_payload.
bool split_payload(const std::vector<std::uint8_t>& payload, std::uint16_t& inner_id,
                   const std::uint8_t*& body, std::size_t& body_size);

}  // namespace apollo::net::trace
