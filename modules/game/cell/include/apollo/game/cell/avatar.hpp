#pragma once

#include "apollo/game/core/entity.hpp"
#include "apollo/game/base/gameplay_snapshot.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace apollo::game::cell {

// D16 migration runtime state (value semantics): the cross-scene migration
// payload for the cell's authoritative simulation state — distinct from
// base::GameplaySnapshot (entry seeding values from the Base's long-lived
// profile). The entity ID stays stable across migration; hp is the cell's
// simulated state (restore overwrites the snapshot-seeded value); the input
// sequence watermark moves with the migration (clearing it on migration would
// defeat the old-packet replay gate). Fields only cover "state that actually
// exists on Avatar" — cooldowns, gameplay clocks, and script state (the rest
// of the D16 §3.1 checklist) have no fields yet and will grow with their
// respective gameplay batches; this batch does not stub them.
struct AvatarRuntimeState {
    apollo::game::core::EntityId entity_id{};
    int hp = 0;
    int max_hp = 0;
    std::uint64_t last_reconciled_seq = 0;

    [[nodiscard]] bool operator==(const AvatarRuntimeState&) const noexcept = default;
};

// Avatar lifecycle states (term-contract §1.2 / player-object-model §3).
// "born on scene entry, dies on scene exit":
//   Active    — inside a scene, may take part in the three responsibilities
//               (movement/combat/AOI broadcast);
//   Suspended — idling in the disconnect keep-alive window (#12 disconnect
//               keep-alive window); scene removes and destroys when the window
//               expires;
//   Leaving   — scene exit initiated (act change/logout), no new input
//               accepted, awaiting destruction on the scene side;
//   Frozen    — migration freeze window (D16 source freeze): no input/damage
//               accepted, awaiting migration outcome (unfreeze back to Active
//               or destroyed with source cleanup); the source object is not
//               moved until migration is confirmed.
enum class AvatarState : std::uint8_t {
    Active = 0,
    Suspended,
    Leaving,
    Frozen,
};

// In-scene spatial authority (player-object-model §2 Cell simplification):
// after narrowing its responsibilities, Cell has just three — movement
// authority (reconcile), combat authority, AOI broadcast. Connection,
// persistence, cross-scene, and disconnect are all outside its scope.
//
// Lifecycle is managed by Scene (from P0-3, instance.enter / instance.leave
// take over entry/exit); on act changes, state is projected from Avatar
// (Base) (long-lived attributes such as home_zone_id).
class Avatar {
public:
    // name is a snapshot projected at creation (the avatar domain has no such
    // field for now; P0-2 passes it in from outside; projection surfaces like
    // attributes/equipment/long-term buffs extend with the P0-4 object model).
    Avatar(apollo::game::core::PlayerId player_id,
           apollo::game::core::EntityId entity_id,
           std::string name = {});

    [[nodiscard]] apollo::game::core::PlayerId player_id() const noexcept;
    [[nodiscard]] apollo::game::core::EntityId entity_id() const noexcept;
    [[nodiscard]] const std::string& name() const noexcept;
    void set_name(std::string name) noexcept;

    // ---- Scene ownership (scene is the only spatial unit; attach is called by the scene entry/exit API) ----
    [[nodiscard]] std::uint64_t scene_id() const noexcept;
    void attach_scene(std::uint64_t scene_id) noexcept;
    void detach_scene() noexcept;

    // ---- Lifecycle ----
    [[nodiscard]] AvatarState state() const noexcept;
    void suspend() noexcept;
    void resume() noexcept;
    void begin_leave() noexcept;

    // ---- Migration freeze window (D16 source freeze): the source object is not moved until confirmed ----
    // freeze: Active → Frozen (no input/damage accepted, awaiting migration
    // outcome); only Active can freeze.
    // unfreeze: Frozen → Active (the only exit on the cancel path — source
    // unfreeze when a conditional commit fails).
    void freeze() noexcept;
    void unfreeze() noexcept;

    // ---- Movement authority (Cell responsibility 1): server-authoritative position + client reconcile ----
    struct Position {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    [[nodiscard]] const Position& position() const noexcept;
    void set_position(const Position& position) noexcept;  // scene initialization / act-change landing point

    // Client movement input (view sequence): accepted only when the sequence is
    // at least the applied sequence — rejects out-of-order/stale rollback
    // packets (minimal anti-cheat surface; the cost model is re-evaluated in
    // the P3-2 performance batch). Returns whether the input was accepted.
    bool reconcile(std::uint64_t view_seq, const Position& target) noexcept;
    [[nodiscard]] std::uint64_t last_reconciled_seq() const noexcept;

    // ---- Combat authority (Cell responsibility 2): the sole settlement side is at the scene thread's tick boundary ----
    [[nodiscard]] int hp() const noexcept;
    [[nodiscard]] int max_hp() const noexcept;
    void set_hp(int hp, int max_hp) noexcept;
    bool apply_damage(int amount) noexcept;  // returns whether this settlement killed the avatar (hp<=0)

    // ---- AOI broadcast (Cell responsibility 3): viewer set + broadcast slot ----
    void add_viewer(apollo::game::core::EntityId viewer);
    void remove_viewer(apollo::game::core::EntityId viewer);
    [[nodiscard]] bool is_viewer(apollo::game::core::EntityId viewer) const noexcept;
    [[nodiscard]] const std::vector<apollo::game::core::EntityId>& viewers() const noexcept;
    [[nodiscard]] std::size_t viewer_count() const noexcept;

    // Broadcast outlet: the OA·OI set is maintained by Scene (P0-3); this
    // class only counts (testable and observable). P0-2 semantics: the viewer
    // set is a skeleton, and the real broadcast path arrives with scene
    // integration.
    void broadcast() noexcept;
    [[nodiscard]] std::uint64_t broadcast_count() const noexcept;

    // ---- Avatar projection (player-object-model §3): long-lived attributes from a read-only gameplay snapshot ----
    // One-way copy (value projection; only snapshot values cross boundaries,
    // never an Avatar pointer — todo L84 discipline).
    void project_from(const apollo::game::base::GameplaySnapshot& snapshot) noexcept;
    [[nodiscard]] bool has_projection() const noexcept;
    [[nodiscard]] std::uint32_t home_zone_id() const noexcept;

    // ---- D16 migration: cell-authoritative runtime capture/seed (value semantics, separate from projection) ----
    // capture: freeze the state before the source freezes (hp/max_hp/sequence
    // watermark/entity ID);
    // restore: seed on the target side (entity ID must match — a mismatched
    // entity is rejected without changing state; out-of-range hp is clamped
    // the same way as set_hp; the sequence watermark is moved as-is to prevent
    // old-packet replay).
    [[nodiscard]] AvatarRuntimeState capture_runtime() const noexcept;
    [[nodiscard]] bool restore_runtime(const AvatarRuntimeState& state) noexcept;

private:
    apollo::game::core::PlayerId player_id_;
    apollo::game::core::EntityId entity_id_;
    std::string name_;
    std::uint64_t scene_id_ = 0;
    AvatarState state_ = AvatarState::Active;
    Position position_{};
    std::uint64_t last_reconciled_seq_ = 0;
    // Factory state 100/100; project_from seeds from a read-only gameplay
    // snapshot (hp during combat is the cell's simulated state; the snapshot
    // only sets the entry value)
    int hp_ = 100;
    int max_hp_ = 100;
    std::vector<apollo::game::core::EntityId> viewers_;
    std::uint64_t broadcast_count_ = 0;
    std::uint32_t home_zone_id_ = 0;
    bool projected_ = false;  // whether at least one Avatar projection has completed (act-change correctness check)
};

using AvatarPtr = std::shared_ptr<Avatar>;

} // namespace apollo::game::cell