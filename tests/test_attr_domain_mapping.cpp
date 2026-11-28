// Contract sync-mask → AttrDomain mapping tests (attribute-sync §2.2, FW1016D already decided on the user's behalf).
// Pins: the mirror constants == the generated canonical bit definitions; the full truth table for widest-visibility-wins;
// the contract table's actual sync values → domains (sdk-contract.md §10.2.4 worked example); the table-apply helper.
#include <cstdint>
#include <cstring>
#include <cstddef>
#include <vector>

#include <gtest/gtest.h>

#include "apollo_contract.h"
#include "apollo/game/attrsync/attr_domain.hpp"
#include "apollo/game/attrsync/attr_domain_mapping.hpp"
#include "apollo/game/attrsync/entity_attrs.hpp"

using namespace apollo::game::attrsync;
namespace gen = apollo::contract::gen;

// ── Mirror constants pinned (canonical = sdks/cpp/generated/apollo_contract.h:21-28) ────
//
// attrsync does not pull in the contract dependency edge (contract data is injected by the host; the
// mechanism layer stays zero-coupled to contracts), so the bit definitions are mirrored locally; if the
// mirror drifts from the generated file this fails at compile time.

static_assert(kSyncMaskAppr == gen::kSyncAppr);
static_assert(kSyncMaskProp == gen::kSyncProp);
static_assert(kSyncMaskSelf == gen::kSyncSelf);
static_assert(kSyncMaskTeam == gen::kSyncTeam);
static_assert(kSyncMaskGuild == gen::kSyncGuild);
static_assert(kSyncMaskWorld == gen::kSyncWorld);
static_assert(kSyncMaskImmediate == gen::kSyncImmediate);

namespace {

// Take the highest-priority bit by the visibility total order: WORLD > APPR/PROP > GUILD > TEAM > SELF.
// The IMMEDIATE/DB bits do not take part in domain mapping; a mask holding only them is equivalent to empty.
constexpr std::uint8_t top_bit(std::uint8_t mask) {
    if (mask & kSyncMaskWorld) return kSyncMaskWorld;
    if (mask & (kSyncMaskAppr | kSyncMaskProp)) return kSyncMaskProp;
    if (mask & kSyncMaskGuild) return kSyncMaskGuild;
    if (mask & kSyncMaskTeam) return kSyncMaskTeam;
    if (mask & kSyncMaskSelf) return kSyncMaskSelf;
    return 0;
}

}  // namespace

// ── single bit ───────────────────────────────────────────────────

TEST(AttrDomainMapping, SingleFlagMaps) {
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskSelf), AttrDomain::kSelf);
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskTeam), AttrDomain::kTeam);
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskGuild), AttrDomain::kGuild);
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskProp), AttrDomain::kPublic);
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskAppr), AttrDomain::kPublic);
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskWorld), AttrDomain::kWorld);
}

TEST(AttrDomainMapping, EmptyMaskDefaultsPublic) {
    EXPECT_EQ(domain_from_sync_mask(0), AttrDomain::kPublic);
}

TEST(AttrDomainMapping, TimingAndStorageBitsIgnored) {
    // IMMEDIATE is a timing bit (sent within the same tick), it does not enter domain mapping
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskImmediate), AttrDomain::kPublic);
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskAppr | kSyncMaskImmediate), AttrDomain::kPublic);
    // the DB bit belongs to storage.xml (a contract-banned bit); even if present it contributes no domain
    EXPECT_EQ(domain_from_sync_mask(gen::kSyncDbBanned), AttrDomain::kPublic);
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskSelf | gen::kSyncDbBanned), AttrDomain::kSelf);
}

// ── multi-bit: widest visibility wins ────────────────────────────

TEST(AttrDomainMapping, WidestVisibilityWins) {
    // level = PROP TEAM WORLD (attrs.xml id=300) → kWorld (the whole-server routing intent is preserved)
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskProp | kSyncMaskTeam | kSyncMaskWorld),
              AttrDomain::kWorld);
    // SELF|TEAM → kTeam (a team is wider than oneself)
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskSelf | kSyncMaskTeam), AttrDomain::kTeam);
    // TEAM|GUILD → kGuild (a guild is wider than a team)
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskTeam | kSyncMaskGuild), AttrDomain::kGuild);
    // PROP|SELF / APPR|SELF → kPublic (the public bit is wider than the self bit)
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskProp | kSyncMaskSelf), AttrDomain::kPublic);
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskAppr | kSyncMaskSelf), AttrDomain::kPublic);
    // GUILD|WORLD → kWorld
    EXPECT_EQ(domain_from_sync_mask(kSyncMaskGuild | kSyncMaskWorld), AttrDomain::kWorld);
}

TEST(AttrDomainMapping, DomainIsDeterminedByHighestPriorityBit) {
    // Structural property (not a restatement of the rule): a multi-bit mask's domain == the domain of
    // its highest-priority bit. If the rule degenerated to "count bits" or "last bit wins", this
    // exhaustive loop would go red.
    for (int m = 0; m < 256; ++m) {
        const std::uint8_t mask = static_cast<std::uint8_t>(m);
        EXPECT_EQ(domain_from_sync_mask(mask), domain_from_sync_mask(top_bit(mask)))
            << "mask=" << m;
    }
}

TEST(AttrDomainMapping, GroupScopedPredicate) {
    EXPECT_TRUE(is_group_scoped(AttrDomain::kTeam));
    EXPECT_TRUE(is_group_scoped(AttrDomain::kGuild));
    EXPECT_FALSE(is_group_scoped(AttrDomain::kPublic));
    EXPECT_FALSE(is_group_scoped(AttrDomain::kSelf));
    EXPECT_FALSE(is_group_scoped(AttrDomain::kWorld));
}

// ── contract table's actual sync values → domain (sdk-contract.md §10.2.4 worked example) ──

TEST(AttrDomainMapping, ContractTableMatchesDocWorkedExample) {
    // hp=PROP, level=PROP TEAM WORLD, gold=SELF
    // → viewer=self {hp,level,gold}, teammates {hp,level}, bystanders {hp,level}
    auto sync_of = [](const char* name) -> std::uint8_t {
        for (const auto& meta : gen::kAttrs) {
            if (std::strcmp(meta.name, name) == 0) return meta.sync;
        }
        return 0xFF;
    };

    ASSERT_NE(sync_of("hp"), 0xFF);
    EXPECT_EQ(domain_from_sync_mask(sync_of("hp")), AttrDomain::kPublic);

    ASSERT_NE(sync_of("level"), 0xFF);
    EXPECT_EQ(domain_from_sync_mask(sync_of("level")), AttrDomain::kWorld);

    ASSERT_NE(sync_of("gold"), 0xFF);
    EXPECT_EQ(domain_from_sync_mask(sync_of("gold")), AttrDomain::kSelf);

    // weapon_appearance = APPR IMMEDIATE → appearance is always AOI-visible
    ASSERT_NE(sync_of("weapon_appearance"), 0xFF);
    EXPECT_EQ(domain_from_sync_mask(sync_of("weapon_appearance")), AttrDomain::kPublic);

    // online = WORLD → the whole server
    ASSERT_NE(sync_of("online"), 0xFF);
    EXPECT_EQ(domain_from_sync_mask(sync_of("online")), AttrDomain::kWorld);

    // the banned DB bit never appears in the table
    for (const auto& meta : gen::kAttrs) {
        EXPECT_EQ(meta.sync & gen::kSyncDbBanned, 0) << meta.name;
    }
}

// ── table-apply helper ───────────────────────────────────────────

TEST(AttrDomainMapping, ApplyContractDomains) {
    EntityAttrs attrs(1);
    const ContractAttrEntry entries[] = {
        {100, kSyncMaskProp},                                   // hp → kPublic
        {200, kSyncMaskSelf},                                   // gold → kSelf
        {300, kSyncMaskProp | kSyncMaskTeam | kSyncMaskWorld},  // level → kWorld
        {400, kSyncMaskAppr | kSyncMaskImmediate},              // weapon_appearance → kPublic
        {500, kSyncMaskTeam | kSyncMaskGuild},                  // → kGuild
    };
    apply_contract_domains(attrs, entries, 5);

    EXPECT_EQ(attrs.domain(100), AttrDomain::kPublic);
    EXPECT_EQ(attrs.domain(200), AttrDomain::kSelf);
    EXPECT_EQ(attrs.domain(300), AttrDomain::kWorld);
    EXPECT_EQ(attrs.domain(400), AttrDomain::kPublic);
    EXPECT_EQ(attrs.domain(500), AttrDomain::kGuild);
}

TEST(AttrDomainMapping, ApplyContractDomainsSliceInheritsBase) {
    EntityAttrs attrs(7);
    attrs.declare_slice(600, 4);
    const ContractAttrEntry entries[] = {
        {600, kSyncMaskSelf},  // the declaration writes only the base; slot domains inherit the base (entity_attrs.hpp:68-75)
    };
    apply_contract_domains(attrs, entries, 1);

    EXPECT_EQ(attrs.domain(600), AttrDomain::kSelf);
    EXPECT_EQ(attrs.domain(EntityAttrs::slice_slot_id(600, 1)), AttrDomain::kSelf);
    EXPECT_EQ(attrs.domain(EntityAttrs::slice_slot_id(600, 2)), AttrDomain::kSelf);
}

TEST(AttrDomainMapping, ApplyContractDomainsLastWins) {
    EntityAttrs attrs(1);
    const ContractAttrEntry first[] = {{100, kSyncMaskSelf}};
    apply_contract_domains(attrs, first, 1);
    EXPECT_EQ(attrs.domain(100), AttrDomain::kSelf);

    const ContractAttrEntry second[] = {{100, kSyncMaskTeam}};
    apply_contract_domains(attrs, second, 1);
    EXPECT_EQ(attrs.domain(100), AttrDomain::kTeam);
}

TEST(AttrDomainMapping, ApplyContractDomainsEmptyTableIsNoop) {
    EntityAttrs attrs(1);
    apply_contract_domains(attrs, nullptr, 0);
    EXPECT_EQ(attrs.domain(1), AttrDomain::kPublic);
}
