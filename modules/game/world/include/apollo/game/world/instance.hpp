#pragma once

#include "apollo/game/battle/battle_runtime.hpp"
#include "apollo/game/core/entity.hpp"
#include "apollo/game/cell/avatar.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace apollo::game::world {

class Scene;

// Instance: a temporary dungeon created by a party of players; after entry the
// group completes gameplay goals such as monster spawns, settles, and exits,
// and the instance, its temporary scene, and its resources are finally
// destroyed. The application layer wires up creation and cleanup.
//
// Eight-state lifecycle (task brief §9 / improvement-plan P0-3, fields per
// state + a transition validation table):
//
//   Create --initialize--> Initialize --ready--> Waiting --start--> Running
//   Running --finish--> Finishing --settle--> Rewarding --drain--> Draining
//   Draining --destroy--> Destroyed (terminal state, irreversible)
//
// Validation table (is_transition_valid): only adjacent forward moves in the
// table above are legal; any regression/skip is rejected (the eight states are
// a one-way lifecycle; failures close out through the explicit cancel entry).
// After Destroyed every transition is rejected.
// Instance is "Scene's gameplay lifecycle carrier": Scene is the spatial
// runtime (after the P0-3 split), while Instance governs gameplay start/stop
// and the set of players present.
class Instance {
public:
    using InstanceId = std::uint64_t;  // held by Instance itself since P0-3
                                       // (formerly MapInstance::InstanceId)

    enum class State : std::uint8_t {
        Create = 0,
        Initialize,
        Waiting,
        Running,
        Finishing,
        Rewarding,
        Draining,
        Destroyed,
    };

    // Transition validation table: only adjacent forward moves are legal
    // (including the Destroyed terminal seal)
    static bool is_transition_valid(State from, State to);

    static std::string_view to_string(State state);

    Instance(InstanceId id, std::uint64_t scene_id, std::string name = {});

    [[nodiscard]] InstanceId id() const noexcept;
    [[nodiscard]] std::uint64_t scene_id() const noexcept;
    [[nodiscard]] const std::string& name() const noexcept;
    [[nodiscard]] State state() const noexcept;

    // State advance (goes through the validation table; an illegal transition
    // returns false with the state unchanged -- observable and verifiable)
    bool initialize();
    bool ready();
    bool start();
    bool finish();
    // Cancel/failure: enter Finishing to close out without granting success
    // rewards. The normal transition table keeps adjacent-forward moves only;
    // cancel is the explicit abnormal-termination entry.
    bool cancel();
    bool settle();
    bool drain();
    bool destroy();
    [[nodiscard]] bool is_destroyed() const noexcept;

    // ---- Player enter/leave (instance.enter / instance.leave -- task brief
    // §27 API section) ----
    // enter: admitted only in Waiting/Running (pre-entry while waiting, join
    // while running; all other states refuse). A false return (including
    // duplicate entry) has no side effects.
    bool enter(apollo::game::core::PlayerId player_id);
    bool leave(apollo::game::core::PlayerId player_id);
    [[nodiscard]] bool has_player(apollo::game::core::PlayerId player_id) const noexcept;
    [[nodiscard]] std::size_t player_count() const noexcept;
    [[nodiscard]] const std::vector<apollo::game::core::PlayerId>& players() const noexcept;

    // ---- Gameplay payload attachment (P2-2, task brief §16 "Scene
    // └─ BattleRuntime" ownership tree) ----
    // Instance is the gameplay lifecycle carrier (eight states);
    // BattleRuntime is its gameplay payload (five stages); one Instance holds
    // at most one battle. Attachment window = Create/Initialize/Waiting (load
    // at game start; refused from Running onward). Rewards are booked one-way
    // through the battle's IRewardSink; Instance never touches them.
    bool attach_battle(std::unique_ptr<apollo::game::battle::BattleRuntime> battle);
    [[nodiscard]] apollo::game::battle::BattleRuntime* battle() noexcept;
    [[nodiscard]] const apollo::game::battle::BattleRuntime* battle() const noexcept;

    // ---- Tick counting (gameplay cadence observation point; accumulated
    // only while Running) ----
    void tick(double delta_seconds) noexcept;
    // Advance with battle input (the real P2 upstream: client intent enters
    // the battle input sequence with each tick -- tick_index uses the
    // post-increment tick_count_; input order does not affect determinism:
    // the battle side sorts into canonical (player_id, opcode) order). Input
    // is dropped when not Running or when the battle is absent.
    void tick(double delta_seconds,
              const std::vector<apollo::game::battle::BattleInput>& battle_inputs) noexcept;
    [[nodiscard]] std::uint64_t tick_count() const noexcept;
    [[nodiscard]] double elapsed_seconds() const noexcept;

private:
    bool transition_to(State next);

    InstanceId id_ = 0;
    std::uint64_t scene_id_ = 0;
    std::string name_;
    State state_ = State::Create;
    std::vector<apollo::game::core::PlayerId> players_;  // order-preserving (entry order observable)
    std::unordered_set<std::uint64_t> player_index_;
    std::unique_ptr<apollo::game::battle::BattleRuntime> battle_;
    std::uint64_t tick_count_ = 0;
    double elapsed_seconds_ = 0.0;
};

using InstancePtr = std::shared_ptr<Instance>;

} // namespace apollo::game::world
