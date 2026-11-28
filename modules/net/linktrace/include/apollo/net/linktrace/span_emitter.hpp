#pragma once
//
// Span emission seam (logging.md §5.1: sampled spans enter the log stream as
// structured line records — the default outlet is the structured rows of the
// cat=trace logger (six keys plus the span kv section), converging naturally
// with the existing push pipeline; no OTLP exporter is introduced).
//
// The emission point is a one-shot whole-span record at the end of message
// handling (start/end milliseconds both carried; dur_ms is computed on the
// fly at line level). Unsampled contexts return immediately at zero cost (no
// lock taken, no string built before emit).
//
// Test seam: set_span_sink injects a collector (process-wide); injecting
// nullptr restores the default line outlet. Exceptions thrown by the sink are
// swallowed — the observability face must not become a runtime dependency
// (same source as logging.md §5's three prohibitions).

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

#include "apollo/net/linktrace/trace_context.hpp"

namespace apollo::net::trace {

// Span id generation (only needs to be unique within the process — the chain
// correlation key is trace_id; process seed plus atomic counter mixed through
// splitmix64, thread-safe).
SpanId generate_span_id();

// Trace id generation (one new chain per message at the root process entry —
// span boundaries equal message boundaries, each intent gets its own chain on
// the M1 forwarding face; same mixing family as span ids, thread-safe).
TraceId generate_trace_id();

// Steady-clock milliseconds (the single clock contract for span timing —
// steady_clock since epoch, same form as logpush/metricspush).
std::uint64_t now_ms();

struct SpanRecord {
    std::string name;       // Span name (gateway_intent_forward / world_intent_execute …)
    TraceContext ctx;       // trace_id + originating parent + sampled (always true — unsampled spans are not emitted)
    SpanId span_id{};       // This span (source of parent_span_id for the peer's next hop)
    std::uint64_t start_ms = 0;
    std::uint64_t end_ms = 0;
};

using SpanSink = std::function<void(const SpanRecord&)>;

// Process-wide injection seam (test collector / specialized outlet;
// thread-safe — swaps guarded by a mutex, reads via a copied snapshot).
void set_span_sink(SpanSink sink);

// Format of the kv section on the default line outlet (appended after
// msg=span; public so format assertions can check it):
//   span name=<name> trace_id=<32hex> span_id=<16hex>
//        parent_span_id=<16hex|-> start_ms=<n> end_ms=<n> dur_ms=<n>
std::string span_log_line(const SpanRecord& record);

// Emit (only when sampled and trace is nonzero; otherwise returns at zero cost).
void emit_span(const SpanRecord& record);

}  // namespace apollo::net::trace
