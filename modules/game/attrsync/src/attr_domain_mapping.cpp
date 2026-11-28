// attr_domain_mapping — contract sync-mask → AttrDomain mapping implementation (attribute-sync §2.2).

#include "apollo/game/attrsync/attr_domain_mapping.hpp"

namespace apollo::game::attrsync {

AttrDomain domain_from_sync_mask(std::uint8_t sync_mask) {
    // Widest visibility wins: WORLD > APPR/PROP > GUILD > TEAM > SELF
    if (sync_mask & kSyncMaskWorld) {
        return AttrDomain::kWorld;
    }
    if (sync_mask & (kSyncMaskAppr | kSyncMaskProp)) {
        return AttrDomain::kPublic;
    }
    if (sync_mask & kSyncMaskGuild) {
        return AttrDomain::kGuild;
    }
    if (sync_mask & kSyncMaskTeam) {
        return AttrDomain::kTeam;
    }
    if (sync_mask & kSyncMaskSelf) {
        return AttrDomain::kSelf;
    }
    // Empty mask (or only IMMEDIATE/DB bits) = default public
    return AttrDomain::kPublic;
}

bool is_group_scoped(AttrDomain domain) {
    return domain == AttrDomain::kTeam || domain == AttrDomain::kGuild;
}

void apply_contract_domains(EntityAttrs& attrs,
                            const ContractAttrEntry* entries,
                            std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        attrs.set_domain(entries[i].attr_id,
                         domain_from_sync_mask(entries[i].sync_mask));
    }
}

}  // namespace apollo::game::attrsync
