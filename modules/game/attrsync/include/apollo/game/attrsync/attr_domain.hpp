#pragma once
//
// AttrDomain — attribute visibility domain (attribute-sync §2.2).
//
// The domain decides "field visibility": the same entity projects differently to different
// observers (both snapshots and deltas are pruned by domain).
// Once the contract batch lands, domain markers are generated from contract declarations;
// this enum is the mechanism-layer carrier.
//

#include <cstdint>

namespace apollo::game::attrsync {

enum class AttrDomain : std::uint8_t {
    kPublic = 0,  // AOI domain (default): visible to every observer within the interest range
    kSelf,        // Owner only (viewer == entity)
    kTeam,        // Owner + same-team members (decided by the group gate)
    kGuild,       // Guild members (decided by the group gate)
    kWorld,       // Server-wide broadcast (mechanism layer treats it as public; routing differences belong upstream)
};

}  // namespace apollo::game::attrsync
