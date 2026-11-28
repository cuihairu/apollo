#pragma once
//
// RouteResolver — route resolver (one of the remote-entity-call four-part set).
//
// Finds the current real host (target_app) for an entity_id, validates the
// route version, and decides whether forwarding is needed.
// Design: docs/zh/architecture/remote-entity-call-design.md
// §5.4 + §7 stale-route handling.
//
// Threading discipline: resolve is const/read-only; update_route/clear are
// called by the host's single writer (during assembly or from route refresh
// callbacks). In-process route table; cross-process route refresh goes through
// RouteControl messages (envelope kind=RouteControl).
//

#include <cstdint>
#include <optional>
#include <unordered_map>

#include "apollo/net/remote/entity_ref.hpp"

namespace apollo::net::remote {

class RouteResolver {
public:
    // Resolve the entity's current route; nullopt = unknown entity (route refresh needed)
    std::optional<RemoteEntityRef> resolve(std::uint64_t entity_id) const;

    // Update/insert a route (route_version increases monotonically)
    void update_route(const RemoteEntityRef& ref);

    // Clear the route table (process restart / full refresh)
    void clear();

    // Current route version (incremented on every update_route)
    std::uint64_t route_version() const;

    // Route table size
    std::size_t size() const;

private:
    std::unordered_map<std::uint64_t, RemoteEntityRef> routes_;
    std::uint64_t                                      route_version_ = 0;
};

}  // namespace apollo::net::remote
