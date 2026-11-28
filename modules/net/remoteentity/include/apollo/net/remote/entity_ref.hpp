#pragma once
//
// RemoteEntityRef — remote entity reference (one of the remote-entity-call four-part set).
//
// Explicitly expresses "which entity is being called, whether the target is
// an anchor/avatar/ghost, and which route version applies".
// Design: docs/zh/architecture/remote-entity-call-design.md §5.1.
//

#include <cstdint>
#include <string>

namespace apollo::net::remote {

enum class EntityDomain : std::int32_t {
    Anchor = 0,
    World  = 1,
    Proxy  = 2,
    Ghost  = 3,
};

enum class AuthorityRole : std::int32_t {
    Authoritative = 0,
    Replica       = 1,
    ForwardOnly   = 2,
};

struct RemoteEntityRef {
    std::uint64_t entity_id     = 0;
    EntityDomain  domain        = EntityDomain::Anchor;
    std::string   target_app;
    AuthorityRole role          = AuthorityRole::Authoritative;
    std::uint64_t route_version = 0;
    // Topology version (D07 split version domains): layout generation of the
    // host, a separate domain from route_version — layout evolution does not
    // push the routing watermark and vice versa; 0 = undeclared.
    std::uint64_t topology_version = 0;
    std::uint64_t shard_key     = 0;
};

}  // namespace apollo::net::remote
