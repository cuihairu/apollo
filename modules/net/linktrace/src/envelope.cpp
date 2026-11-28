#include "apollo/net/linktrace/envelope.hpp"

#include <cstring>

#include "apollo/net/wire/contract_wire.hpp"

namespace apollo::net::trace {

namespace {

std::vector<apollo::net::wire::FieldValue> to_wire_fields(const EnvelopeFields& in) {
    using apollo::net::wire::FieldValue;
    std::vector<FieldValue> fields(14);
    fields[0].integer = static_cast<std::int64_t>(in.message_type);
    fields[1].integer = in.flags;
    fields[2].integer = static_cast<std::int64_t>(in.request_id);
    fields[3].text = in.source_app;
    fields[4].text = in.target_app;
    fields[5].integer = static_cast<std::int64_t>(in.entity_id);
    fields[6].text = in.method_alias;
    fields[7].integer = static_cast<std::int64_t>(in.route_version);
    fields[8].integer = static_cast<std::int64_t>(in.authority_epoch);
    // Trace length validation happens in the pack/unpack body; here the
    // empty/full carrier is decided by has_trace
    if (in.trace.has_trace()) {
        fields[9].bytes.assign(in.trace.trace_id.begin(), in.trace.trace_id.end());
        fields[10].bytes.assign(in.trace.parent_span_id.begin(), in.trace.parent_span_id.end());
    }
    fields[11].bytes = in.payload;
    // Routing hints (multi-cell batches; 0 = absent) — two trailing fields,
    // the existing 12-field order is untouched
    fields[12].integer = static_cast<std::int64_t>(in.cell_id);
    fields[13].integer = static_cast<std::int64_t>(in.space_id);
    return fields;
}

}  // namespace

bool pack_envelope(const EnvelopeFields& in, std::vector<std::uint8_t>& out) {
    using apollo::net::wire::encode_payload;

    out.clear();

    EnvelopeFields sane = in;
    sane.flags = (sane.trace.has_trace() && sane.trace.sampled) ? kFlagSampled : 0;

    // An empty trace carries no bytes (contract term: empty = absent); a
    // non-empty trace always carries the full 16/8 bytes
    auto fields = to_wire_fields(sane);
    if (!encode_payload(
            static_cast<std::uint16_t>(apollo::contract::gen::MsgId::internal_envelope), fields,
            out)) {
        out.clear();
        return false;
    }
    return true;
}

bool unpack_envelope(const std::uint8_t* data, std::size_t size, EnvelopeFields& out) {
    using apollo::net::wire::decode_payload_fields;

    out = EnvelopeFields{};
    std::vector<apollo::net::wire::FieldValue> fields;
    // Rolling upgrade mixing old-end envelopes from before the multi-cell
    // batch (12 fields) with 13/14-field new ends (old gateway → new World):
    // fields are flat with no tags and the frame does not self-describe its
    // field count — probe in 14→13→12 order and accept whichever decode
    // consumes exactly all bytes (a new-end 14-field frame cannot be
    // misjudged as 13/12; a genuinely bad frame is rejected at every level
    // for leftover bytes or field-level illegality). Missing trailing routing
    // hint fields default to 0 (hints absent; World falls back to
    // first-ready).
    constexpr std::uint16_t kEnvelopeId =
        static_cast<std::uint16_t>(apollo::contract::gen::MsgId::internal_envelope);
    if (!decode_payload_fields(kEnvelopeId, data, size, fields, 14)
        && !decode_payload_fields(kEnvelopeId, data, size, fields, 13)
        && !decode_payload_fields(kEnvelopeId, data, size, fields, 12)) {
        return false;
    }
    const std::size_t field_count = fields.size();

    out.message_type = static_cast<EnvelopeKind>(fields[0].integer);
    out.flags = static_cast<std::int32_t>(fields[1].integer);
    out.request_id = static_cast<std::uint64_t>(fields[2].integer);
    out.source_app = fields[3].text;
    out.target_app = fields[4].text;
    out.entity_id = static_cast<std::uint64_t>(fields[5].integer);
    out.method_alias = fields[6].text;
    out.route_version = static_cast<std::uint64_t>(fields[7].integer);
    out.authority_epoch = static_cast<std::uint64_t>(fields[8].integer);

    const auto& trace_bytes = fields[9].bytes;
    const auto& parent_bytes = fields[10].bytes;
    if (trace_bytes.empty()) {
        // Empty carrier = no trace; parent must be empty too (half-carried = malformed)
        if (!parent_bytes.empty()) return false;
    } else {
        if (trace_bytes.size() != kTraceIdSize) return false;
        if (parent_bytes.size() != kSpanIdSize) return false;
        std::copy(trace_bytes.begin(), trace_bytes.end(), out.trace.trace_id.begin());
        std::copy(parent_bytes.begin(), parent_bytes.end(), out.trace.parent_span_id.begin());
        out.trace.sampled = (out.flags & kFlagSampled) != 0;
    }

    out.payload = fields[11].bytes;
    if (!out.payload.empty() && out.payload.size() < 2) return false;  // Incomplete u16 id
    // Routing hints (multi-cell batches; 0 = absent) — two trailing fields,
    // default 0 (legacy 12-field frames)
    if (field_count >= 13) {
        out.cell_id = static_cast<std::uint64_t>(fields[12].integer);
    }
    if (field_count >= 14) {
        out.space_id = static_cast<std::uint64_t>(fields[13].integer);
    }
    return true;
}

bool split_payload(const std::vector<std::uint8_t>& payload, std::uint16_t& inner_id,
                   const std::uint8_t*& body, std::size_t& body_size) {
    if (payload.size() < 2) return false;
    inner_id = static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(payload[0]) |
        (static_cast<std::uint16_t>(payload[1]) << 8));
    body = payload.data() + 2;
    body_size = payload.size() - 2;
    return true;
}

}  // namespace apollo::net::trace
