#pragma once
//
// RpcTrace — RPC chain trace integration (the "RPC chain trace" piece of the remote-entity-call four-part set).
//
// Creates/propagates the trace context for RPC calls and emits spans. Reuses
// the existing linktrace primitives (TraceContext/SpanRecord/emit_span); no
// OTLP exporter is introduced.
// Design: docs/zh/architecture/remote-entity-call-design.md §7 + logging.md §5.1.
//

#include <cstdint>
#include <string>

#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/net/linktrace/trace_context.hpp"
#include "apollo/net/remote/entity_ref.hpp"

namespace apollo::net::remote {

class RpcTrace {
public:
    // Create a trace context for a new RPC call (fresh trace_id, root span)
    static apollo::net::trace::TraceContext create_context();

    // Emit a span for an RPC call (actually emitted only when sampled and trace id is non-zero)
    static void emit_rpc_span(const std::string& method_alias,
                              const RemoteEntityRef& ref,
                              const apollo::net::trace::TraceContext& ctx,
                              std::uint64_t start_ms,
                              std::uint64_t end_ms);

    // Extract/continue from the envelope trace context (the peer uses it as parent)
    static apollo::net::trace::TraceContext extract_context(
        const apollo::net::trace::TraceContext& envelope_ctx);
};

}  // namespace apollo::net::remote
