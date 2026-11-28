#pragma once

// Contract wire codec (M1 upper-layer wiring batch · increment i;
// net-abstraction §5.7 envelope discipline: business frame payload = u16 LE
// msg id + payload, and the payload semantics are not interpreted before this
// layer — this class is the first interpreter: flat LE encode/decode per the
// field order and types of the generated header's MsgMeta).
//
// Wire shape (no tags, static schema — both sides take the field table from
// the same generated header, no layout travels in the frame):
//   Bool        1B 0/1
//   Int32       4B LE (value range checked on encode; out-of-range = encode failure)
//   Int64       8B LE
//   Float       4B IEEE754 LE
//   Double      8B IEEE754 LE
//   String      u32 LE length + utf8 bytes
//   Bytes       u32 LE length + raw bytes
//   Int64List   u32 LE element count + n×8B LE
//   StringList  u32 LE element count + per element (u32 LE length + bytes)
//
// Mechanism/source-of-truth split: the sole source of truth for field layout
// = the sdks/cpp/generated generated artifacts (the kMessages table) —
// contract changes propagate to the codec automatically, with no second copy
// of layout knowledge; the caller supplies a field-value sequence by id
// (order = the table order). Encode failure (id absent from the table / field
// count or type mismatch) produces no frame; decode failure (byte stream
// disagrees with the layout) = field-level illegality, charged to the
// handler's rejection count (dispatcher.hpp terms — only frame-level fatal
// cuts the connection).

#include "apollo_contract.h"

#include <cstdint>
#include <string>
#include <vector>

namespace apollo::net::wire {

// A unified field value across the nine WireType shapes (use the member
// matching the type; checked against the table's type at encode time).
struct FieldValue {
    std::int64_t integer = 0;              // Bool/Int32/Int64
    double real = 0;                       // Float/Double
    std::string text;                      // String
    std::vector<std::uint8_t> bytes;       // Bytes
    std::vector<std::int64_t> integers;    // Int64List
    std::vector<std::string> strings;      // StringList
};

// id → generated-header field table lookup (absent from the contract =
// nullptr). Shared by observability and preflight.
const apollo::contract::gen::MsgMeta* find_msg(std::uint16_t msg_id);

// Encode a payload per the field table. On success sets out (a message with
// no fields = an empty payload); on failure returns false and clears out.
bool encode_payload(std::uint16_t msg_id, const std::vector<FieldValue>& fields,
                    std::vector<std::uint8_t>& out);

// Encode a payload prefix per the field table (the first field_count fields):
// for the backward-compatible "old field count" wire format (e.g. the 10-field
// legacy cell frame before field 11 credential in 960). field_count must be
// ≤ the table's field count and == fields.size(). Returns false and clears
// out on failure.
bool encode_payload_fields(std::uint16_t msg_id,
                           const std::vector<FieldValue>& fields,
                           std::vector<std::uint8_t>& out,
                           std::size_t field_count);

// Payload decode (the part after the id has been stripped; normalized to the
// Dispatcher Handler's input view).
// false = id absent from the contract / field-level illegality / trailing
// bytes.
bool decode_payload(std::uint16_t msg_id, const std::uint8_t* data, std::size_t size,
                    std::vector<FieldValue>& fields);

// Payload decode (the first field_count fields, which must consume all bytes
// exactly): accepts backward-compatible "old field count" frames (dual to
// encode_payload_fields — the 10-field legacy cell frame before credential
// in 960). field_count must be ≤ the table's field count. false = id absent
// from the contract / field-level illegality / trailing bytes.
bool decode_payload_fields(std::uint16_t msg_id, const std::uint8_t* data,
                           std::size_t size, std::vector<FieldValue>& fields,
                           std::size_t field_count);

// u16 LE id + payload (the wire-shape view of the business frame payload
// envelope, dual to decode_envelope). Note: InterServerLink::send(msg_id,
// payload, …) seals this envelope itself — pass the bare payload; do not
// feed this function's output to send (a double envelope leaves the peer
// seeing an id prefix even after it strips one layer).
std::vector<std::uint8_t> append_envelope(std::uint16_t msg_id,
                                          const std::vector<std::uint8_t>& payload);

// Envelope decode (strip the id + decode the payload per the field table).
// false = truncated envelope / id absent from the contract / field-level
// illegality.
bool decode_envelope(const std::uint8_t* data, std::size_t size, std::uint16_t& msg_id,
                     std::vector<FieldValue>& fields);

}  // namespace apollo::net::wire
