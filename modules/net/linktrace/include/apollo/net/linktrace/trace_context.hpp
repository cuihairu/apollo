#pragma once
//
// trace subset context primitives (P3-3 batch · logging.md §5.1: borrow the
// W3C model without an SDK — trace_id/span_id + traceparent semantics,
// including the sampling flag).
//
// Semantics (ruled in logging.md §5.1):
//   - generated at the process entry point (first touch of a client session /
//     first generation site of a cross-process message);
//   - span boundaries = message boundaries; head sampling rate is very low
//     (default 1/10⁴), the decision is made in the root process (gateway),
//     the flag propagates with the envelope, and downstream does not re-sample;
//   - sampled spans go to the log stream as structured lines (span_emitter;
//     no OTLP).
//
// TraceContext is "parent chain information sent to the next hop": trace_id +
// the sender's span_id (used as parent by the peer) + the sampling flag.
// This process's own span record carries a separate span_id from span_emitter.
// Pure value face, zero platform branches (POSIX/Windows identical).

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace apollo::net::trace {

inline constexpr std::size_t kTraceIdSize = 16;  // W3C trace-id
inline constexpr std::size_t kSpanIdSize = 8;    // W3C span-id

using TraceId = std::array<std::uint8_t, kTraceIdSize>;
using SpanId = std::array<std::uint8_t, kSpanIdSize>;

struct TraceContext {
    TraceId trace_id{};                    // All zeros = no trace carried
    SpanId parent_span_id{};               // Sender's span (peer's parent); all zeros = root
    bool sampled = false;                  // W3C flags bit0 (head sampling decision propagates with the chain)

    bool has_trace() const;                // trace_id is not all zeros
};

// hex round trip (lowercase; shared by traceparent and span lines). from_* is
// strict: any length/character mismatch returns false (contents of out are not
// promised).
std::string to_hex(const std::uint8_t* data, std::size_t size);
bool from_hex(std::string_view hex, std::uint8_t* out, std::size_t size);

// W3C traceparent version-00："00-<32hex trace-id>-<16hex parent-id>-<2hex flags>"
// (only bit0 of flags = sampled). An empty parent (root) is serialized as
// sixteen '0's — duality with the envelope's empty bytes carrier is handled
// by the envelope codec layer; this string face always carries full ids.
std::string to_traceparent(const TraceContext& ctx);

// false = malformed (length/characters/version not 00/zero trace-id/zero parent-id).
bool from_traceparent(std::string_view tp, TraceContext& out);

}  // namespace apollo::net::trace
