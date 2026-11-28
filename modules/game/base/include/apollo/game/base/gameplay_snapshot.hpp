#pragma once

#include <cstdint>

namespace apollo::game::base {

// Read-only gameplay snapshot (player-object-model §lifecycle: "when entering
// gameplay, supply admission data and a read-only snapshot of basic attributes;
// cell creates scene entities"): the value carrier projecting Base long-lived
// profile data into the cell — a pure value type, one-way, no write-back.
//
// Cross-boundary discipline (todo L84): across the Base/simulation-domain
// boundary, pass only snapshot values, never base::Avatar* pointers — passing a
// pointer across lends the simulation domain the profile host's memory address,
// leaking long-term write authority with it. Rebuilding cell::Avatar on a scene
// change always projects from this value type (cell::Avatar::project_from); local
// Avatar pointers are no longer carried via SceneTransferRequest.
//
// Fields cover only long-lived attributes with a real consumption point on the
// cell side; growth dimensions (level/exp and other charter §6 values) are added
// later when the gameplay batch wires them into the cell — no placeholder fields
// are drawn in this batch.
//
// The production surface (constructed Base-side from PlayerData/Avatar long-lived
// fields and delivered through the admission chain) lands with todo L148 ("Base
// validates the party … cell admission binds each member's original Base and
// snapshot"): this type pins only the consumer-side contract and does not claim
// the production chain is complete.
struct GameplaySnapshot {
    // Home zone (term-contract §1.1): assigned at login, never migrated by scene
    // switches
    std::uint32_t home_zone_id = 0;
    // Basic attributes (PlayerData long-lived fields maxHp/hp): the entry seed
    // value for cell::Avatar combat HP; no snapshot = Avatar factory state (100/100)
    int max_hp = 100;
    int hp = 100;

    [[nodiscard]] bool operator==(const GameplaySnapshot&) const noexcept = default;
};

} // namespace apollo::game::base
