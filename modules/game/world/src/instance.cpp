#include "apollo/game/world/instance.hpp"

#include <algorithm>

namespace apollo::game::world {

bool Instance::is_transition_valid(State from, State to) {
    // Eight-state one-way lifecycle validation table (task brief section 9):
    // only advancement to the adjacent state is legal.
    switch (from) {
    case State::Create:
        return to == State::Initialize;
    case State::Initialize:
        return to == State::Waiting;
    case State::Waiting:
        return to == State::Running;
    case State::Running:
        return to == State::Finishing;
    case State::Finishing:
        return to == State::Rewarding;
    case State::Rewarding:
        return to == State::Draining;
    case State::Draining:
        return to == State::Destroyed;
    case State::Destroyed:
        return false;  // sealed terminal: any transition after Destroyed is rejected
    }
    return false;
}

std::string_view Instance::to_string(State state) {
    switch (state) {
    case State::Create:
        return "Create";
    case State::Initialize:
        return "Initialize";
    case State::Waiting:
        return "Waiting";
    case State::Running:
        return "Running";
    case State::Finishing:
        return "Finishing";
    case State::Rewarding:
        return "Rewarding";
    case State::Draining:
        return "Draining";
    case State::Destroyed:
        return "Destroyed";
    }
    return "Unknown";
}

Instance::Instance(InstanceId id, std::uint64_t scene_id, std::string name)
    : id_(id)
    , scene_id_(scene_id)
    , name_(std::move(name)) {
}

Instance::InstanceId Instance::id() const noexcept {
    return id_;
}

std::uint64_t Instance::scene_id() const noexcept {
    return scene_id_;
}

const std::string& Instance::name() const noexcept {
    return name_;
}

Instance::State Instance::state() const noexcept {
    return state_;
}

bool Instance::transition_to(State next) {
    if (!is_transition_valid(state_, next)) {
        return false;  // illegal transition: state unchanged (caller-visible validation failure)
    }
    state_ = next;
    return true;
}

bool Instance::initialize() {
    return transition_to(State::Initialize);
}

bool Instance::ready() {
    return transition_to(State::Waiting);
}

bool Instance::start() {
    if (!is_transition_valid(state_, State::Running)) return false;
    // For an instance with a battle attached, start first verifies that
    // participant collection is complete (battle.begin requires a non-empty
    // roster; on failure the instance state does not advance — the eight
    // states remain observably consistent with the five phases)
    if (battle_ && !battle_->begin()) {
        return false;
    }
    return transition_to(State::Running);
}

bool Instance::finish() {
    if (!transition_to(State::Finishing)) {
        return false;
    }
    // Tail end of the battle's five phases (Battling -> Rewarding -> Finished;
    // rewards are booked one-way via the sink)
    if (battle_ && battle_->phase() == apollo::game::battle::BattlePhase::Battling) {
        battle_->finish();
    }
    return true;
}

bool Instance::settle() {
    return transition_to(State::Rewarding);
}

bool Instance::cancel() {
    if (state_ != State::Create && state_ != State::Initialize && state_ != State::Waiting && state_ != State::Running)
        return false;
    battle_.reset();
    state_ = State::Finishing;
    return true;
}

bool Instance::drain() {
    return transition_to(State::Draining);
}

bool Instance::destroy() {
    if (!players_.empty() || !transition_to(State::Destroyed)) return false;
    battle_.reset();
    player_index_.clear();
    players_.clear();
    return true;
}

bool Instance::is_destroyed() const noexcept {
    return state_ == State::Destroyed;
}

bool Instance::enter(apollo::game::core::PlayerId player_id) {
    // Admission window: only Waiting (pre-entry) / Running (in progress) admit
    if (state_ != State::Waiting && state_ != State::Running) {
        return false;
    }
    if (!player_id.is_valid()) {
        return false;
    }
    if (player_index_.count(player_id.value()) != 0) {
        return false;  // reject duplicate entry
    }
    // Battle participant collection sync (only forwarded during the collection
    // phase, Created/Entering; entrants from Battling onward do not
    // participate — latecomers spectate; skeleton contract)
    if (battle_) {
        const auto phase = battle_->phase();
        if (phase == apollo::game::battle::BattlePhase::Created ||
            phase == apollo::game::battle::BattlePhase::Entering) {
            if (!battle_->enter_player(player_id.value())) {
                return false;  // if the battle side rejects (e.g. full), reject admission overall
            }
        }
    }
    player_index_.insert(player_id.value());
    players_.push_back(player_id);
    return true;
}

bool Instance::leave(apollo::game::core::PlayerId player_id) {
    if (player_index_.erase(player_id.value()) == 0) {
        return false;
    }
    auto it = std::find(players_.begin(), players_.end(), player_id);
    if (it != players_.end()) {
        players_.erase(it);
    }
    return true;
}

bool Instance::has_player(apollo::game::core::PlayerId player_id) const noexcept {
    return player_index_.count(player_id.value()) != 0;
}

std::size_t Instance::player_count() const noexcept {
    return players_.size();
}

const std::vector<apollo::game::core::PlayerId>& Instance::players() const noexcept {
    return players_;
}

void Instance::tick(double delta_seconds) noexcept {
    static const std::vector<apollo::game::battle::BattleInput> kNoInputs;
    tick(delta_seconds, kNoInputs);
}

void Instance::tick(double delta_seconds,
                    const std::vector<apollo::game::battle::BattleInput>& battle_inputs) noexcept {
    // Gameplay cadence: accumulate only in Running (waiting/settlement periods
    // do not count toward gameplay time)
    if (state_ != State::Running) {
        return;
    }
    ++tick_count_;
    elapsed_seconds_ += delta_seconds;
    // Battle tick hookup (P2-2): Running state drives the gameplay load;
    // tick_index uses the post-accumulation tick_count_ (strictly increasing,
    // consistent with battle's recompute contract). When there is no battle or
    // it is not Battling, inputs are dropped per tick (non-Running already
    // rejects them — same contract as the intent acceptance face).
    if (battle_ && battle_->phase() == apollo::game::battle::BattlePhase::Battling) {
        battle_->tick(static_cast<std::uint32_t>(tick_count_), battle_inputs);
    }
}

std::uint64_t Instance::tick_count() const noexcept {
    return tick_count_;
}

double Instance::elapsed_seconds() const noexcept {
    return elapsed_seconds_;
}

bool Instance::attach_battle(std::unique_ptr<apollo::game::battle::BattleRuntime> battle) {
    // Attachment window = the three startup-loading states; rejected from
    // Running onward; at most one battle per instance
    if (state_ != State::Create && state_ != State::Initialize && state_ != State::Waiting) {
        return false;
    }
    if (!battle || battle_) {
        return false;
    }
    battle_ = std::move(battle);
    return true;
}

apollo::game::battle::BattleRuntime* Instance::battle() noexcept {
    return battle_.get();
}

const apollo::game::battle::BattleRuntime* Instance::battle() const noexcept {
    return battle_.get();
}

} // namespace apollo::game::world
