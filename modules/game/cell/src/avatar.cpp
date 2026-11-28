#include "apollo/game/cell/avatar.hpp"

#include <algorithm>

namespace apollo::game::cell {

Avatar::Avatar(apollo::game::core::PlayerId player_id,
               apollo::game::core::EntityId entity_id,
               std::string name)
    : player_id_(player_id)
    , entity_id_(entity_id)
    , name_(std::move(name)) {
}

apollo::game::core::PlayerId Avatar::player_id() const noexcept {
    return player_id_;
}

apollo::game::core::EntityId Avatar::entity_id() const noexcept {
    return entity_id_;
}

const std::string& Avatar::name() const noexcept {
    return name_;
}

void Avatar::set_name(std::string name) noexcept {
    name_ = std::move(name);
}

std::uint64_t Avatar::scene_id() const noexcept {
    return scene_id_;
}

void Avatar::attach_scene(std::uint64_t scene_id) noexcept {
    scene_id_ = scene_id;
    state_ = AvatarState::Active;  // entering a scene means alive
}

void Avatar::detach_scene() noexcept {
    scene_id_ = 0;
    state_ = AvatarState::Leaving;
}

AvatarState Avatar::state() const noexcept {
    return state_;
}

void Avatar::suspend() noexcept {
    if (state_ == AvatarState::Active) {
        state_ = AvatarState::Suspended;
    }
}

void Avatar::resume() noexcept {
    if (state_ == AvatarState::Suspended) {
        state_ = AvatarState::Active;
    }
}

void Avatar::begin_leave() noexcept {
    if (state_ != AvatarState::Leaving) {
        state_ = AvatarState::Leaving;
    }
}

void Avatar::freeze() noexcept {
    if (state_ == AvatarState::Active) {
        state_ = AvatarState::Frozen;  // migration source freeze: no input/damage until confirmed
    }
}

void Avatar::unfreeze() noexcept {
    if (state_ == AvatarState::Frozen) {
        state_ = AvatarState::Active;  // cancel-path source unfreeze: object never left, restore original state
    }
}

const Avatar::Position& Avatar::position() const noexcept {
    return position_;
}

void Avatar::set_position(const Position& position) noexcept {
    position_ = position;
}

bool Avatar::reconcile(std::uint64_t view_seq, const Position& target) noexcept {
    // Movement authority: monotonic sequence gate. Out-of-order input (less
    // than or equal to an applied sequence) is rejected outright to prevent
    // replay of client rollback packets; the only write paths for the
    // server-authoritative position are set_position/reconcile (both record
    // the sequence).
    if (state_ != AvatarState::Active) {
        return false;  // suspended / leaving-scene states do not accept movement input
    }
    if (view_seq <= last_reconciled_seq_) {
        return false;
    }
    last_reconciled_seq_ = view_seq;
    position_ = target;
    return true;
}

std::uint64_t Avatar::last_reconciled_seq() const noexcept {
    return last_reconciled_seq_;
}

int Avatar::hp() const noexcept {
    return hp_;
}

int Avatar::max_hp() const noexcept {
    return max_hp_;
}

void Avatar::set_hp(int hp, int max_hp) noexcept {
    max_hp_ = std::max(max_hp, 1);
    hp_ = std::clamp(hp, 0, max_hp_);
}

bool Avatar::apply_damage(int amount) noexcept {
    if (state_ == AvatarState::Leaving || state_ == AvatarState::Frozen) {
        return false;  // leaving-scene / migration-frozen states no longer settle damage
    }
    hp_ = std::clamp(hp_ - std::max(amount, 0), 0, max_hp_);
    return hp_ <= 0;
}

void Avatar::add_viewer(apollo::game::core::EntityId viewer) {
    if (std::find(viewers_.begin(), viewers_.end(), viewer) == viewers_.end()) {
        viewers_.push_back(viewer);
    }
}

void Avatar::remove_viewer(apollo::game::core::EntityId viewer) {
    auto it = std::remove(viewers_.begin(), viewers_.end(), viewer);
    viewers_.erase(it, viewers_.end());
}

bool Avatar::is_viewer(apollo::game::core::EntityId viewer) const noexcept {
    return std::find(viewers_.begin(), viewers_.end(), viewer) != viewers_.end();
}

const std::vector<apollo::game::core::EntityId>& Avatar::viewers() const noexcept {
    return viewers_;
}

std::size_t Avatar::viewer_count() const noexcept {
    return viewers_.size();
}

void Avatar::broadcast() noexcept {
    ++broadcast_count_;
}

std::uint64_t Avatar::broadcast_count() const noexcept {
    return broadcast_count_;
}

void Avatar::project_from(const apollo::game::base::GameplaySnapshot& snapshot) noexcept {
    // player-object-model §3: on act changes, long-lived attributes are copied
    // one-way from the read-only gameplay snapshot (value projection; no
    // profile pointer held — todo L84 cross-boundary discipline). The suspend
    // keep-alive window is driven on the session/scene side (scene.cpp suspend)
    // and is no longer coupled to the profile host's runtime state.
    home_zone_id_ = snapshot.home_zone_id;
    max_hp_ = std::max(snapshot.max_hp, 1);
    hp_ = std::clamp(snapshot.hp, 0, max_hp_);
    projected_ = true;
}

bool Avatar::has_projection() const noexcept {
    return projected_;
}

std::uint32_t Avatar::home_zone_id() const noexcept {
    return home_zone_id_;
}

AvatarRuntimeState Avatar::capture_runtime() const noexcept {
    AvatarRuntimeState state;
    state.entity_id = entity_id_;
    state.hp = hp_;
    state.max_hp = max_hp_;
    state.last_reconciled_seq = last_reconciled_seq_;
    return state;
}

bool Avatar::restore_runtime(const AvatarRuntimeState& state) noexcept {
    if (state.entity_id != entity_id_) {
        return false;  // entity ID stays stable across migration (D16): reject seeding with a mismatched entity, leave state unchanged
    }
    max_hp_ = std::max(state.max_hp, 1);
    hp_ = std::clamp(state.hp, 0, max_hp_);
    last_reconciled_seq_ = state.last_reconciled_seq;
    return true;
}

} // namespace apollo::game::cell