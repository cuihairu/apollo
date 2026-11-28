#pragma once

// ID-based dispatcher (net M1 core · increment 2; sdk-contract §10.6 appendix: the C++ frame routing layer —
// the mechanism piece: msg id → route-table lookup → domain filter → handler).
//
// Mechanism/policy boundary: the whitelist and handlers are assembly policy (injected via Link config);
// dispatch and accounting are this class's mechanism. All three rejection kinds — unregistered id,
// domain overreach, and missing handler — are counted and reported, never silent and never thrown
// (correctness-core discipline: errors are data, not control flow).

#include "apollo/net/link/route_table.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace apollo::net::link {

enum class DispatchResult {
    kDispatched,       // Handler matched and delivered
    kUnknownId,        // No such id in the route table (not a contract message — reject)
    kDomainForbidden,  // Domain overreach (filtered by the uplink whitelist — reject)
    kNoHandler,        // Present in the table but no handler assembled in this process (counted; fallback backstop)
    kHandlerError,     // Handler threw (truncated frame/bad JSON, audit P1#11) — reject the frame
};

class Dispatcher {
public:
    // Payload view (id already stripped; data carries no id prefix and may be empty).
    using Handler = std::function<void(std::uint16_t id, const std::uint8_t* data,
                                       std::size_t size)>;

    // Route table (one per process, injected at assembly time; not owned).
    void set_route_table(const RouteTable* table) { table_ = table; }

    // Uplink domain whitelist (§11.3 domain filtering): empty set means no filtering (the mechanism
    // defaults open; policy is closed out by assembly — link config decides which domains pass the gate).
    void allow_domain(std::string domain) { allowed_.insert(std::move(domain)); }
    void clear_domains() { allowed_.clear(); }

    void set_handler(std::uint16_t id, Handler handler) {
        handlers_[id] = std::move(handler);
    }
    // Fallback (observation/passthrough hook when no handler is present; no-op by default).
    // Returning false counts the frame as kNoHandler (the default); return true when the
    // fallback consumes the frame itself.
    void set_fallback(Handler fallback) { fallback_ = std::move(fallback); }

    // Dispatch entry point after id extraction. Field-level payload invalidity belongs to each
    // handler's typed decoding.
    DispatchResult dispatch(std::uint16_t id, const std::uint8_t* data, std::size_t size);

    struct Stats {
        std::uint64_t dispatched = 0;
        std::uint64_t unknown_id = 0;
        std::uint64_t domain_forbidden = 0;
        std::uint64_t no_handler = 0;
        std::uint64_t handler_error = 0;  // Frames rejected because the handler threw (audit P1#11)
    };
    const Stats& stats() const { return stats_; }

private:
    const RouteTable* table_ = nullptr;
    std::unordered_set<std::string> allowed_;
    std::unordered_map<std::uint16_t, Handler> handlers_;
    Handler fallback_;
    Stats stats_;
};

}  // namespace apollo::net::link
