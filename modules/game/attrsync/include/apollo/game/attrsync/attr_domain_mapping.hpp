#pragma once
//
// attr_domain_mapping — contract sync-mask → AttrDomain mapping (attribute-sync §2.2).
//
// Division of labor: contract = data (the sync masks in sdks/contract/attrs.xml, generated into
// kAttrs[].sync), mechanism = this mapping, host = wiring (calls apply_contract_domains with the
// contract table at startup).
// This module carries no contract dependency edge: bit definitions are a local mirror, and
// contract-surface data is injected by the host. Drift risk between the mirror and the generated
// artifact is pinned down by static_asserts in tests/test_attr_domain_mapping.cpp.
//
// Mapping rule (widest visibility wins; execution form of the sdk-contract.md §10.2.4 worked example):
//   WORLD > APPR/PROP > GUILD > TEAM > SELF
//     WORLD      → kWorld      server-wide broadcast (upstream routing intent preserved; mechanism layer treats it as public)
//     APPR|PROP  → kPublic     AOI interest domain (appearance and attrs always visible within the interest range)
//     GUILD      → kGuild      guild members (decided by the group gate)
//     TEAM       → kTeam       team members (decided by the group gate)
//     SELF       → kSelf       owner only
//   - Empty mask → kPublic (consistent with the undeclared default in EntityAttrs::domain()).
//   - IMMEDIATE is a timing bit (same-tick delivery) and takes no part in domain mapping.
//   - The DB bit (0x04) belongs to storage.xml and is disabled at the contract surface; even if present it contributes no domain.
//   - TEAM|GUILD tie → kGuild (guild is wider than team).
//

#include <cstddef>
#include <cstdint>

#include "apollo/game/attrsync/attr_domain.hpp"
#include "apollo/game/attrsync/entity_attrs.hpp"

namespace apollo::game::attrsync {

// ── Contract sync mask bits (local mirror; canonical lives in apollo_contract.h:21-28) ─────
inline constexpr std::uint8_t kSyncMaskAppr = 0x01;
inline constexpr std::uint8_t kSyncMaskProp = 0x02;
inline constexpr std::uint8_t kSyncMaskSelf = 0x08;
inline constexpr std::uint8_t kSyncMaskTeam = 0x10;
inline constexpr std::uint8_t kSyncMaskGuild = 0x20;
inline constexpr std::uint8_t kSyncMaskWorld = 0x40;
inline constexpr std::uint8_t kSyncMaskImmediate = 0x80;

// Mask → domain (widest visibility wins; see the header note for the rules)
[[nodiscard]] AttrDomain domain_from_sync_mask(std::uint8_t sync_mask);

// Whether a domain is group-gated (kTeam/kGuild; kPublic/kSelf/kWorld are not —
// mechanism-layer contract: kSelf goes through the owner check, kPublic/kWorld are always visible)
[[nodiscard]] bool is_group_scoped(AttrDomain domain);

// Contract table entry: the host extracts (id + sync bits) from the generated kAttrs
struct ContractAttrEntry {
    std::uint32_t attr_id;
    std::uint8_t sync_mask;
};

// Table application: writes the contract-declared domain markers into EntityAttrs. Produces no history
// entries (a declaration is not a change); re-application is last-write-wins. A slice base's domain is
// inherited by slot composite ids (entity_attrs.hpp domain()), so declaring the base once suffices.
void apply_contract_domains(EntityAttrs& attrs,
                            const ContractAttrEntry* entries,
                            std::size_t count);

}  // namespace apollo::game::attrsync
