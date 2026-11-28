#pragma once
//
// Push exit seam (ADR-013: keep the interface but no implementation -- swap in
// the InterServerLink base after collector face M1, net-abstraction §5.7;
// disconnect-degradation semantics land with L4).
//
// The only v1 implementation is a no-op push: the local structured file is
// already the source of truth (logging.md §1: "the local file is the source of
// truth, collection is an optimization"); the seam only pins the call shape --
// the ingestion path passes every parsed line through the sink, and swapping
// implementations at L4 leaves the retrieval face untouched. Hard line of the
// three prohibitions: no implementation may open a per-process port.

#include "logger/structured_line.hpp"

namespace logger {

class IPushSink {
public:
    virtual ~IPushSink() = default;
    // Ingestion callback: invoked once per parsed structured line (before
    // filtering -- the push face sees everything; filtering is a local concern
    // of the retrieval face)
    virtual void on_record(const StructuredLine& record) = 0;
};

// v1 no-op push implementation: a zero-side-effect placeholder
class NullPushSink final : public IPushSink {
public:
    void on_record(const StructuredLine&) override {}
};

} // namespace logger
