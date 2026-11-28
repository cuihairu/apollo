#pragma once

#include "apollo/game/core/entity.hpp"
#include "apollo/game/world/instance.hpp"

#include <cstdint>
#include <string_view>

namespace apollo::game::world {

enum class WorldSessionState : std::uint8_t {
    Entering = 0,
    Active,
    Suspended,
    TransferringOut,
    TransferringIn,
    Leaving,
    Closed,
};

class WorldSession {
public:
    using SessionId = std::uint64_t;
    // Player identity uses the strongly typed core::PlayerId (P0-2): no
    // implicit conversion to/from EntityId, ruling out "entity ID passed as a
    // player ID" (a historical defect in world_app.cpp). SessionId stays an
    // alias (the connection domain's identity; still passed as raw values
    // across faces, matching the gateway session face).
    using PlayerId = apollo::game::core::PlayerId;

    WorldSession(SessionId session_id, PlayerId player_id);

    SessionId session_id() const;
    PlayerId player_id() const;

    void bind_avatar(apollo::game::core::EntityId avatar_entity_id);
    apollo::game::core::EntityId avatar_entity_id() const;

    void assign_map_instance(Instance::InstanceId map_instance_id);
    Instance::InstanceId map_instance_id() const;

    void assign_world(std::uint32_t world_id);
    std::uint32_t world_id() const;

    void assign_space(std::uint64_t space_id);
    std::uint64_t space_id() const;

    void set_state(WorldSessionState state);
    WorldSessionState state() const;

    void set_route_version(std::uint64_t route_version);
    std::uint64_t route_version() const;

    // ---- State-machine guarded transitions (P0-4, lifecycle section 2
    //      audit close-out) ----
    // A false return always means "the current state does not allow this
    // transition" and the state is unchanged; Closed/Leaving are protected
    // states: a Closed session cannot resume/suspend/transfer.
    [[nodiscard]] bool suspend();   // Active only
    [[nodiscard]] bool resume();    // Suspended only
    [[nodiscard]] bool begin_transfer(std::uint32_t target_world_id,
                                      Instance::InstanceId target_map_instance_id,
                                      std::uint64_t target_space_id,
                                      bool inbound = false);  // Active only
    // Disconnect occurs mid-transfer (P1-1, lifecycle section 2.3 gap 4):
    // TransferringOut/In -> Suspended suspension window; the pending target is
    // kept and resolved after reconnect by exactly one of the two paths —
    // complete_transfer (continue onto the target) or abort_transfer (roll back).
    [[nodiscard]] bool suspend_from_transfer();
    // Transfer close-out guard (P1-1 asynchronization): callable directly
    // while TransferringOut/In, or while suspended after a disconnect with a
    // pending transfer (following suspend_from_transfer); plain Suspended
    // (no pending) is still rejected.
    [[nodiscard]] bool can_resolve_pending_transfer() const noexcept;
    [[nodiscard]] bool complete_transfer();
    [[nodiscard]] bool abort_transfer();                      // clear pending, roll back to the pre-transfer state
    [[nodiscard]] bool begin_leave();                         // Leaving/Closed rejected

    // ---- Disconnect suspension window (P1-6, lifecycle section 2.4) ----
    // Windowed form of suspend(): deadline = now + window (the tick domain is
    // the caller's choice; the world side does not depend on a real clock);
    // resume_token and the window share one TTL — a dead token means a dead
    // window, validated by the double key (session_id, token) (same shape as
    // the directory's resume (session_id, anchor_epoch)). The window sweep
    // lives in WorldSessionManager.
    [[nodiscard]] bool suspend_window(std::uint64_t now_tick, std::uint64_t window_ticks,
                                      std::uint64_t resume_token);
    // Resume within the window: Suspended only, token must match and not be expired
    [[nodiscard]] bool resume(std::uint64_t resume_token, std::uint64_t now_tick);
    // Whether the window has expired (sweep predicate; no window = deadline 0 never expires)
    [[nodiscard]] bool resume_window_expired(std::uint64_t now_tick) const noexcept;
    [[nodiscard]] std::uint64_t resume_token() const noexcept;
    [[nodiscard]] std::uint64_t resume_deadline_tick() const noexcept;

    std::uint32_t pending_world_id() const;
    Instance::InstanceId pending_map_instance_id() const;
    std::uint64_t pending_space_id() const;

    static std::string_view to_string(WorldSessionState state);

private:
    SessionId session_id_ = 0;
    PlayerId player_id_{};
    apollo::game::core::EntityId avatar_entity_id_{};    
    Instance::InstanceId map_instance_id_ = 0;
    std::uint32_t world_id_ = 0;
    std::uint64_t space_id_ = 0;
    WorldSessionState state_ = WorldSessionState::Entering;
    std::uint64_t route_version_ = 0;
    std::uint32_t pending_world_id_ = 0;
    Instance::InstanceId pending_map_instance_id_ = 0;
    std::uint64_t pending_space_id_ = 0;
    WorldSessionState pre_transfer_state_ = WorldSessionState::Active;  // rollback landing spot for abort
    std::uint64_t resume_deadline_tick_ = 0;  // 0 = no window
    std::uint64_t resume_token_ = 0;
};

} // namespace apollo::game::world
