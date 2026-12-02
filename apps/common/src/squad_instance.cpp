#include "squad_instance/squad_instance.hpp"
#include "squad_instance/settlement_id.hpp"

#include <algorithm>

namespace squad_instance {

SquadInstanceService::SquadInstanceService(apollo::game::social::PartyManager& parties,
                                           apollo::game::world::World* local_world,
                                           std::uint32_t local_world_id)
    : parties_(parties), local_world_(local_world), local_world_id_(local_world_id) {}

void SquadInstanceService::register_world(std::uint32_t world_id, std::size_t max_instances) {
    worlds_[world_id].max_instances = max_instances;
}

void SquadInstanceService::set_max_squad_size(std::size_t max_members) noexcept {
    max_squad_size_ = max_members;
}

void SquadInstanceService::set_member_online(MemberOnlineFn fn) { member_online_ = std::move(fn); }

void SquadInstanceService::set_remote_spawner(RemoteSpawnFn fn) {
    remote_spawner_ = std::move(fn);
}

void SquadInstanceService::set_instance_started(InstanceStartedFn fn) {
    instance_started_ = std::move(fn);
}

void SquadInstanceService::set_instance_closing(InstanceClosingFn fn) {
    instance_closing_ = std::move(fn);
}

void SquadInstanceService::set_business_sink(SettlementLedger::BusinessSink fn) {
    business_sink_ = std::move(fn);
}

void SquadInstanceService::set_credential_dir(const std::string& dir) {
    credential_store_ = std::make_unique<SettlementCredentialStore>(dir);
}

void SquadInstanceService::set_settlement_record_dir(const std::string& dir) {
    record_store_ = std::make_unique<SettlementRecordStore>(dir);
}

std::size_t SquadInstanceService::ingest_restored_settlement_records() {
    if (!record_store_) return 0;
    std::size_t pending = 0;
    for (const auto& record : record_store_->load_all()) {
        // Recovery sweep (D13 §2.2 fault injection 3 "process restart"): pending is
        // the only record not durably confirmed yet - kept for retry/reconciliation,
        // counted for host logs; cancelled/done are archive-only (done is deleted,
        // cancelled pays no rewards) and are never driven or auto-resent.
        if (record.lifecycle != SettlementLifecycle::Pending) continue;
        ++pending;
        // Automatic redrive of pending (D13): members whose intent (score) is known
        // but unconfirmed get 958 resent - same settlement ID, with Base's dedup loop
        // as a backstop against double crediting (paid members are not repaid, unpaid
        // ones are topped up); if the business face cannot accept for now (offline,
        // migrating, transport unreachable), the entry stays pending for the next sweep.
        // With no business face (not wired) or no member intent (reward not adjudicated
        // = manual repair surface), nothing is driven automatically and the record stays.
        if (!business_sink_) continue;
        std::size_t confirmed = record.confirmed.size();
        for (const auto& [player, score] : record.intent) {
            if (record.confirmed.count(player)) continue;
            if (business_sink_(player, score, record.settlement_id) ==
                SettlementLedger::ApplyError::Ok &&
                record_store_->confirm(record.settlement_id, player, score)) {
                ++confirmed;
            }
        }
        // Delete the sole record only after all required durable confirmations (D13 §2.1).
        if (!record.members.empty() && confirmed == record.members.size()) {
            (void)record_store_->complete(record.settlement_id);
        }
    }
    return pending;
}

std::size_t SquadInstanceService::maybe_redrive_pending(
    std::chrono::milliseconds interval,
    std::chrono::steady_clock::time_point now, bool link_ready) {
    // Disabled (host starts only one sweep) or recovery record face not wired: nothing
    // to do. Skip while the link is down without advancing the cadence - the first tick
    // with a live link after Base's delayed recovery runs the catch-up sweep (no tick
    // dragging, no treating network timeouts as payment failures).
    if (interval.count() <= 0 || !record_store_ || !link_ready) return 0;
    // Cadence gate (retry pacing): sweep again only if >= interval has elapsed since
    // the last actual sweep - pending entries awaiting top-up are completed on schedule,
    // not by restart alone. steady_clock is monotonic (the host injects now every game
    // tick; tests inject a synthetic time).
    if (last_redrive_ && now - *last_redrive_ < interval) {
        return 0;
    }
    last_redrive_ = now;
    return ingest_restored_settlement_records();
}

std::optional<SettlementLifecycle> SquadInstanceService::settlement_record_state(
    std::uint64_t settlement_id) const {
    if (!record_store_) return std::nullopt;
    for (const auto& record : record_store_->load_all()) {
        if (record.settlement_id == settlement_id) return record.lifecycle;
    }
    return std::nullopt;
}

std::vector<SettlementRepairEntry> SquadInstanceService::settlement_repair_entries() const {
    if (!record_store_) return {};
    return record_store_->pending_repair_entries();
}

bool SquadInstanceService::adjudicate_settlement_score(
    std::uint64_t settlement_id, std::uint64_t player_id, std::int64_t score) {
    if (!record_store_) return false;  // No recovery record face (not wired) - nowhere to land an adjudication
    return record_store_->adjudicate(settlement_id, player_id, score);
}

std::vector<SettlementCancelledPartial>
SquadInstanceService::cancelled_settlement_partials() const {
    if (!record_store_) return {};
    return record_store_->cancelled_partials();
}

void SquadInstanceService::enable_admission_credentials(std::string issuer,
                                                       std::uint64_t ttl_ms) {
    admission_credential_face_ = std::make_unique<AdmissionCredentialFace>();
    admission_credential_face_->set_issuer(std::move(issuer), ttl_ms);
}

bool SquadInstanceService::ingest_admission_credential(
    const AdmissionCredential& credential) {
    return admission_credential_face_ &&
           admission_credential_face_->ingest(credential);
}

std::size_t SquadInstanceService::ingest_restored_credentials() {
    if (!credential_store_) return 0;
    std::size_t ingested = 0;
    for (const auto& [party_id, marks] : credential_store_->load_all()) {
        pending_restore_marks_[party_id] = marks;
        ++ingested;
    }
    return ingested;
}

SquadInstanceService::EnterError SquadInstanceService::enter(std::uint64_t party_id,
                                                             std::uint64_t player_id) {
    const auto* binding = find_by_party(party_id);
    if (!binding) return EnterError::NoBinding;
    if (binding->world_id != local_world_id_ || !local_world_)
        return EnterError::NotLocal;
    const bool in_roster =
        std::find(binding->members.begin(), binding->members.end(), player_id) !=
        binding->members.end();
    if (!in_roster) return EnterError::NotRoster;

    // D11 admission credential (mandatory once the admission face is enabled): five
    // gates - identity / expiry / target / single consumption / roster snapshot.
    // Verification does not consume - consumption waits for successful instance entry
    // (a failed entry does not burn the credential).
    std::uint64_t credential_id = 0;
    if (admission_credential_face_) {
        auto* party = parties_.find(party_id);
        const auto* current_roster = party ? &party->members() : &binding->members;
        const auto [reject, matched] = admission_credential_face_->verify(
            party_id, binding->instance_id, player_id, *current_roster);
        switch (reject) {
            case AdmissionReject::Ok: credential_id = matched; break;
            case AdmissionReject::NoCredential: return EnterError::CredentialMissing;
            case AdmissionReject::Expired: return EnterError::CredentialExpired;
            case AdmissionReject::NotTarget: return EnterError::CredentialNotTarget;
            case AdmissionReject::AlreadyConsumed: return EnterError::CredentialConsumed;
            case AdmissionReject::RosterChanged: return EnterError::CredentialRosterChanged;
        }
    }

    auto* instance = local_world_->find_instance(binding->instance_id);
    if (!instance) return EnterError::NoBinding;
    // First entry drives setup: Create->Initialize->Waiting (members may pre-enter); reject on failure.
    if (instance->state() == apollo::game::world::Instance::State::Create) {
        if (!instance->initialize() || !instance->ready())
            return EnterError::StateRejected;
    }
    // Admission window = Waiting/Running; late entry is rejected during settlement and in terminal states.
    if (instance->state() != apollo::game::world::Instance::State::Waiting &&
        instance->state() != apollo::game::world::Instance::State::Running)
        return EnterError::StateRejected;
    if (!instance->enter(apollo::game::core::PlayerId{player_id}))
        return EnterError::Duplicate;
    // D11 single consumption: consume only after a successful instance entry (the reuse criterion).
    if (admission_credential_face_ && credential_id != 0)
        admission_credential_face_->consume(credential_id);
    return EnterError::Ok;
}

SquadInstanceService::EnterError SquadInstanceService::start_gameplay(
    std::uint64_t party_id, std::uint64_t requester_id) {
    const auto* binding = find_by_party(party_id);
    if (!binding) return EnterError::NoBinding;
    if (binding->world_id != local_world_id_ || !local_world_)
        return EnterError::NotLocal;
    auto* party = parties_.find(party_id);
    if (!party || party->leader_player_id() != requester_id)
        return EnterError::NotLeader;

    auto* instance = local_world_->find_instance(binding->instance_id);
    if (!instance) return EnterError::NoBinding;
    // Start only when everyone is present: all members from the accepted snapshot must be inside.
    for (const auto member : binding->members) {
        if (!instance->has_player(apollo::game::core::PlayerId{member}))
            return EnterError::NotAllEntered;
    }
    if (!instance->start()) return EnterError::StateRejected;
    if (instance_started_) instance_started_(binding->instance_id, binding->scene_id);
    return EnterError::Ok;
}

SquadInstanceService::LeaveError SquadInstanceService::leave(std::uint64_t party_id,
                                                             std::uint64_t player_id) {
    const auto* binding = find_by_party(party_id);
    if (!binding) return LeaveError::NoBinding;
    if (binding->world_id != local_world_id_ || !local_world_)
        return LeaveError::NotLocal;
    const bool in_roster = std::find(binding->members.begin(), binding->members.end(),
                                     player_id) != binding->members.end();
    if (!in_roster) return LeaveError::NotRoster;
    auto* instance = local_world_->find_instance(binding->instance_id);
    if (!instance) return LeaveError::NoBinding;
    if (!instance->leave(apollo::game::core::PlayerId{player_id}))
        return LeaveError::NotInInstance;
    // D11 admission credential rearm: re-entry after leaving goes through the enter
    // admission window (the single-consumption right is restored within the validity
    // period; a replay within that period without an intervening leave still counts as
    // reuse).
    if (admission_credential_face_)
        admission_credential_face_->rearm(player_id, binding->instance_id);
    // Everyone left (disconnects count the same) = failure verdict: nobody remains to continue in Running.
    if (instance->state() == apollo::game::world::Instance::State::Running &&
        instance->player_count() == 0) {
        fail_running(*binding, instance);
    }
    return LeaveError::Ok;
}

bool SquadInstanceService::abort(std::uint64_t party_id) {
    const auto* binding = find_by_party(party_id);
    if (!binding) return false;
    if (binding->world_id != local_world_id_ || !local_world_) return false;
    auto* instance = local_world_->find_instance(binding->instance_id);
    if (!instance) return false;
    // Only pre-settlement phases (Create..Running) may cancel and close out; during settlement use dismiss.
    if (!instance->cancel()) return false;
    // D13 failure cancel: mark the sole record cancelled (no success rewards; the already-paid part stays with the record).
    if (record_store_) (void)record_store_->cancel(binding->instance_id);
    return evict_and_release(*binding);
}

void SquadInstanceService::fail_running(const ActiveSquadInstance& binding,
                                        apollo::game::world::Instance* instance) {
    if (auto it = gameplay_.find(binding.instance_id); it != gameplay_.end())
        it->second.all_exited = true;
    // D13 failure cancel: mark the sole record cancelled - no success rewards (the
    // already-paid part is kept with the record for downstream handling, never silently
    // deleted).
    if (record_store_) (void)record_store_->cancel(binding.instance_id);
    // Failure path: cancellation pays no success rewards (battle resets with cancel; no settlement event stream).
    instance->cancel();
}

bool SquadInstanceService::evict_and_release(const ActiveSquadInstance& binding) {
    auto* instance = local_world_ ? local_world_->find_instance(binding.instance_id)
                                  : nullptr;
    if (!instance) return false;
    // Remove players one by one per the accepted roster (a precondition for destroy).
    for (const auto member : binding.members) {
        instance->leave(apollo::game::core::PlayerId{member});
    }
    // Advance the settlement chain from its current phase to the terminal state (Finishing->Rewarding->Draining->Destroyed).
    const auto advanced = [&]() {
        if (instance->state() == apollo::game::world::Instance::State::Finishing &&
            !instance->settle())
            return false;
        if (instance->state() == apollo::game::world::Instance::State::Rewarding &&
            !instance->drain())
            return false;
        if (instance->state() == apollo::game::world::Instance::State::Draining &&
            !instance->destroy())
            return false;
        return instance->state() == apollo::game::world::Instance::State::Destroyed;
    }();
    if (!advanced) return false;
    // Double reclamation (release triggers the closing hook -> destroys the Instance and
    // the temporary Scene; entities/AOI are released with the Scene), clearing the books.
    return release(binding.instance_id);
}

SquadInstanceService::GameplayError SquadInstanceService::resolve_running(
    std::uint64_t party_id, const ActiveSquadInstance** binding,
    apollo::game::world::Instance** instance) {
    *binding = find_by_party(party_id);
    if (!*binding) return GameplayError::NoBinding;
    if ((*binding)->world_id != local_world_id_ || !local_world_)
        return GameplayError::NotLocal;
    auto* inst = local_world_->find_instance((*binding)->instance_id);
    if (!inst) return GameplayError::NoBinding;
    // Goals, spawning, kill reports and timeout checks are accepted only during Running
    // gameplay; late inputs are rejected during settlement (from Finishing on) and in
    // terminal states.
    if (inst->state() != apollo::game::world::Instance::State::Running)
        return GameplayError::NotRunning;
    *instance = inst;
    return GameplayError::Ok;
}

SquadInstanceService::GameplayError SquadInstanceService::set_goal(
    std::uint64_t party_id, const GameplayGoal& goal) {
    const ActiveSquadInstance* binding = nullptr;
    apollo::game::world::Instance* instance = nullptr;
    if (const auto resolved = resolve_running(party_id, &binding, &instance);
        resolved != GameplayError::Ok) {
        return resolved;
    }
    if (goal.monsters_to_defeat == 0) return GameplayError::InvalidGoal;
    auto& state = gameplay_[binding->instance_id];
    if (state.goal_set) return GameplayError::AlreadySet;
    state.goal = goal;
    state.goal_set = true;
    state.goal_base_ticks = instance->tick_count();
    return GameplayError::Ok;
}

SquadInstanceService::GameplayError SquadInstanceService::spawn_wave(
    std::uint64_t party_id, std::uint64_t count) {
    const ActiveSquadInstance* binding = nullptr;
    apollo::game::world::Instance* instance = nullptr;
    if (const auto resolved = resolve_running(party_id, &binding, &instance);
        resolved != GameplayError::Ok) {
        return resolved;
    }
    auto& state = gameplay_[binding->instance_id];
    if (!state.goal_set) return GameplayError::NoGoal;
    if (count == 0) return GameplayError::InvalidRequest;
    // Quota cap: total monsters inside the instance never exceed what the goal requires.
    if (state.spawned + count > state.goal.monsters_to_defeat)
        return GameplayError::WaveTooLarge;
    auto* scene = local_world_->find_scene(binding->scene_id);
    if (!scene) return GameplayError::NoBinding;
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto id = apollo::game::core::EntityId{++monster_seq_};
        scene->spawn_entity(std::make_shared<MonsterEntity>(id));
        state.monsters.push_back(id);
    }
    state.spawned += count;
    return GameplayError::Ok;
}

SquadInstanceService::GameplayError SquadInstanceService::report_monster_defeated(
    std::uint64_t party_id, std::uint64_t monster_entity_id,
    std::uint64_t reporter_player_id) {
    const ActiveSquadInstance* binding = nullptr;
    apollo::game::world::Instance* instance = nullptr;
    if (const auto resolved = resolve_running(party_id, &binding, &instance);
        resolved != GameplayError::Ok) {
        return resolved;
    }
    auto& state = gameplay_[binding->instance_id];
    if (!state.goal_set) return GameplayError::NoGoal;
    const auto monster_id = apollo::game::core::EntityId{monster_entity_id};
    const auto it = std::find(state.monsters.begin(), state.monsters.end(), monster_id);
    if (it == state.monsters.end()) return GameplayError::UnknownMonster;
    state.monsters.erase(it);
    if (auto* scene = local_world_->find_scene(binding->scene_id))
        scene->despawn_entity(monster_id);
    ++state.defeated;
    // Kill -> battle input (the positive score path): enters the input sequence with the next Instance::tick.
    apollo::game::battle::BattleInput input;
    input.player_id = reporter_player_id;
    input.opcode = 1;  // Attack hit (the only verdict semantics in the skeleton phase)
    state.pending_battle_inputs.push_back(input);
    // Goal completion holds: finish happens on the next tick (in advance_tick) - this
    // tick first feeds the kill score into the battle input sequence, then settles, so
    // the hit's score is not lost.
    if (state.defeated >= state.goal.monsters_to_defeat) state.goal_met = true;
    return GameplayError::Ok;
}

SquadInstanceService::GameplayError SquadInstanceService::advance_tick(
    std::uint64_t party_id, std::uint64_t ticks, double delta_seconds) {
    const ActiveSquadInstance* binding = nullptr;
    apollo::game::world::Instance* instance = nullptr;
    if (const auto resolved = resolve_running(party_id, &binding, &instance);
        resolved != GameplayError::Ok) {
        return resolved;
    }
    auto& state = gameplay_[binding->instance_id];
    // Battle inputs for accepted kills enter with the first tick (the next tick of the
    // instance gameplay clock). Input tick stamps are set as they ride that tick - the
    // verdict stage filters on (in.tick == tick_index), and the tick number is unknown
    // at enqueue time, so it cannot be assigned earlier.
    auto battle_inputs = std::move(state.pending_battle_inputs);
    state.pending_battle_inputs.clear();
    for (std::uint64_t i = 0; i < ticks; ++i) {
        if (i == 0 && !battle_inputs.empty()) {
            const auto ride_tick =
                static_cast<std::uint32_t>(instance->tick_count() + 1);
            for (auto& in : battle_inputs) in.tick = ride_tick;
            instance->tick(delta_seconds, battle_inputs);
        } else {
            instance->tick(delta_seconds);
        }
    }
    // Goal reached (success path): the score is in the battle input sequence; the Instance enters settlement.
    if (state.goal_met && !state.timed_out) instance->finish();
    // Timeout (failure path): cancellation pays no success rewards; settlement likewise begins.
    if (state.goal_set && !state.timed_out && state.goal.timeout_ticks != 0 &&
        instance->tick_count() - state.goal_base_ticks >= state.goal.timeout_ticks) {
        state.timed_out = true;
        // D13 failure cancel (timeout): mark the sole record cancelled - no success rewards.
        if (record_store_) (void)record_store_->cancel(binding->instance_id);
        instance->cancel();
    }
    return GameplayError::Ok;
}

std::optional<GameplayProgress> SquadInstanceService::gameplay(
    std::uint64_t party_id) const {
    const auto* binding = find_by_party(party_id);
    if (!binding) return std::nullopt;
    const auto it = gameplay_.find(binding->instance_id);
    if (it == gameplay_.end()) return std::nullopt;
    GameplayProgress progress;
    progress.goal_set = it->second.goal_set;
    progress.monsters_to_defeat = it->second.goal.monsters_to_defeat;
    progress.monsters_spawned = it->second.spawned;
    progress.monsters_defeated = it->second.defeated;
    progress.timed_out = it->second.timed_out;
    progress.all_exited = it->second.all_exited;
    progress.monsters_alive.reserve(it->second.monsters.size());
    for (const auto& monster : it->second.monsters)
        progress.monsters_alive.push_back(monster.value());
    if (binding->world_id == local_world_id_ && local_world_) {
        if (auto* instance = local_world_->find_instance(binding->instance_id))
            progress.ticks_elapsed = instance->tick_count();
    }
    return progress;
}

SettlementLedger::ApplyError SquadInstanceService::credit_settlement(
    std::uint64_t party_id, std::uint64_t player_id, std::int64_t score) {
    const auto* binding = find_by_party(party_id);
    if (!binding) return SettlementLedger::ApplyError::UnknownPlayer;
    // D03 "one Instance has only one settlement submitter": settlement write authority
    // follows the instance's owning World - a remote World can hold a binding without a
    // local instance, so a non-owning process must not post credits through the explicit
    // reward entry point (symmetric with the NotLocal guards in enter/start/abort/dismiss).
    if (binding->world_id != local_world_id_ || !local_world_)
        return SettlementLedger::ApplyError::UnknownPlayer;
    const auto it = settlements_.find(binding->instance_id);
    if (it == settlements_.end()) return SettlementLedger::ApplyError::UnknownPlayer;
    return it->second->apply(player_id, score);
}

std::size_t SquadInstanceService::retry_settlement(std::uint64_t party_id) {
    const auto* binding = find_by_party(party_id);
    if (!binding) return 0;
    // Same settlement write-authority guard: a non-owning World must not top up credits
    // (remote pending credits are handled by the owner's own redrive path - this process
    // has no local instance at all and must not create a second submitter).
    if (binding->world_id != local_world_id_ || !local_world_) return 0;
    const auto it = settlements_.find(binding->instance_id);
    return it == settlements_.end() ? 0 : it->second->retry();
}

void SquadInstanceService::restore_settlement(
    std::uint64_t party_id, const std::vector<std::uint64_t>& applied_players) {
    const auto* binding = find_by_party(party_id);
    if (!binding) return;
    // Restore backfill is also a settlement write-authority surface: a non-owning World
    // does not backfill (a remote process must not use stale archive traces to create a
    // false impression of posted credits here).
    if (binding->world_id != local_world_id_ || !local_world_) return;
    if (const auto it = settlements_.find(binding->instance_id); it != settlements_.end())
        it->second->restore(applied_players);
}

std::optional<SettlementLedger::Snapshot> SquadInstanceService::settlement(
    std::uint64_t party_id) const {
    const auto* binding = find_by_party(party_id);
    if (!binding) return std::nullopt;
    const auto it = settlements_.find(binding->instance_id);
    if (it == settlements_.end()) return std::nullopt;
    return it->second->snapshot();
}

bool SquadInstanceService::dismiss(std::uint64_t party_id) {
    const auto* binding = find_by_party(party_id);
    if (!binding) return false;
    if (binding->world_id != local_world_id_ || !local_world_) return false;
    auto* instance = local_world_->find_instance(binding->instance_id);
    if (!instance) return false;
    // Close out only after entering settlement; gameplay phases (Create..Running) return false (policy close-out uses abort).
    switch (instance->state()) {
        case apollo::game::world::Instance::State::Finishing:
        case apollo::game::world::Instance::State::Rewarding:
        case apollo::game::world::Instance::State::Draining:
        case apollo::game::world::Instance::State::Destroyed:
            break;
        default:
            return false;
    }
    return evict_and_release(*binding);
}

LaunchError SquadInstanceService::validate(const LaunchRequest& request,
                                           std::vector<std::uint64_t>& members) const {
    if (request.map_id == 0) return LaunchError::InvalidRequest;
    auto* party = parties_.find(request.party_id);
    if (!party) return LaunchError::PartyNotFound;
    if (party->leader_player_id() != request.requester_id) return LaunchError::NotLeader;
    members = party->members();
    if (members.empty() || members.size() > max_squad_size_) return LaunchError::PartyTooLarge;
    for (const auto member : members) {
        if (member_online_ && !member_online_(member)) return LaunchError::MemberOffline;
        if (busy_members_.contains(member)) return LaunchError::MemberBusy;
    }
    return LaunchError::Ok;
}

std::optional<std::uint32_t> SquadInstanceService::pick_world() const {
    // Prefer local: saves one cross-process spawn; otherwise take the first free slot in ascending world_id order.
    if (const auto it = worlds_.find(local_world_id_);
        it != worlds_.end() && it->second.used < it->second.max_instances) {
        return local_world_id_;
    }
    for (const auto& [world_id, slot] : worlds_) {
        if (slot.used < slot.max_instances) return world_id;
    }
    return std::nullopt;
}

LaunchResult SquadInstanceService::launch(const LaunchRequest& request) {
    LaunchResult result;
    // Drain gate (P4 update drain batch): stop allocating new instances during closure -
    // existing instances keep serving until settled and destroyed; the allocator picks
    // another World or cancels the reservation when it sees Draining.
    if (drain_.load(std::memory_order_acquire)) {
        result.error = LaunchError::Draining;
        return result;
    }
    std::vector<std::uint64_t> members;
    result.error = validate(request, members);
    if (result.error != LaunchError::Ok) return result;

    const auto chosen = pick_world();
    if (!chosen) {
        result.error = LaunchError::NoWorldCapacity;
        return result;
    }
    result.world_id = *chosen;

    if (*chosen == local_world_id_) {
        if (!local_world_) {
            result.error = LaunchError::SpawnRejected;
            return result;
        }
        // One dedicated temporary Scene per Instance: at most one instance per scene (P2 contract).
        apollo::game::world::SceneDescriptor descriptor;
        descriptor.map_id = request.map_id;
        descriptor.map_name =
            request.map_name.empty() ? "squad-instance" : request.map_name;
        descriptor.width = request.width;
        descriptor.height = request.height;
        if (!descriptor.is_valid()) {
            result.error = LaunchError::InvalidRequest;
            return result;
        }
        auto* scene = local_world_->create_scene(descriptor);
        if (!scene) {
            result.error = LaunchError::SpawnRejected;
            return result;
        }
        const auto name = "squad-" + std::to_string(request.party_id) + "-" +
                          std::to_string(name_seq_++);
        auto instance = local_world_->create_instance(scene->scene_id(), name);
        if (!instance) {
            local_world_->destroy_scene(scene->scene_id());
            result.error = LaunchError::SpawnRejected;
            return result;
        }
        // Acceptance opens the ledger: the settlement roster equals the accepted snapshot
        // members; the battle settlement stage goes through the ledger (IRewardSink,
        // one-way port) -> returned business requests (958/959) land in Base's anchor
        // long-term state (P2-4 idempotent posting; todo L84 cross-boundary discipline:
        // no local anchor pointer).
        auto ledger = std::make_unique<SettlementLedger>();
        // Stable gameplay/settlement ID = (salt << 32) | instance number (L132 settlement
        // idempotency key plus a simulation-generation domain: the instance number is a
        // bare in-process counter that resets to 1 on restart, so using it directly would
        // collide across generations and make Base's dedup loop silently drop rewards as
        // duplicates; the salt folds in the process incarnation - retries and replay after
        // a lost receipt stay the same for the same instance and player, but differ across
        // cells and process generations; with no salt configured the legacy contract uses
        // instance_id directly). The battle seed still matches the Instance id for
        // deterministic recomputation.
        const auto settlement_id =
            compose_settlement_id(settlement_id_salt_, instance->id());
        ledger->begin(members, settlement_id);
        // D13 settlement recovery record: opening the ledger creates the sole intent
        // record (pending) - the durable settlement intent surface (what to pay, how far
        // it got, terminal state). Confirmation bits are written per player as credits
        // post; the record is deleted only when all required confirmations are done
        // (D13 §2.1); failure cancellation marks it cancelled.
        if (record_store_) {
            (void)record_store_->open(settlement_id, request.party_id,
                                      local_world_id_, instance->id(), members);
            // Intent surface (D13 automatic redrive of pending): as soon as a score is
            // decided (settlement-stage adjudication) the intent is persisted - after a
            // restart unconfirmed members are redriven from it (958 resent with the same
            // settlement ID).
            ledger->set_intent_sink(
                [store = record_store_.get(), sid = settlement_id](
                    std::uint64_t player_id, std::int64_t score) {
                    (void)store->set_intent(sid, player_id, score);
                });
            ledger->set_confirmation_sink(
                [store = record_store_.get(), sid = settlement_id,
                 ledger_ptr = ledger.get()](std::uint64_t player_id,
                                            std::int64_t score) {
                    (void)store->confirm(sid, player_id, score);
                    // All required durable confirmations done -> mark done and delete the
                    // sole record (the ledger snapshot is authoritative: complete means
                    // every roster member is applied).
                    if (ledger_ptr->snapshot().complete) {
                        (void)store->complete(sid);
                    }
                });
        }
        // Business acceptance surface (P1 settlement migration): the only posting path
        // is a business request (958/959) returned by the accepted wire; not wired = no
        // posting path, everything stays pending and unposted.
        if (business_sink_) {
            ledger->set_business_sink(business_sink_);
        }
        // Dedup credential surface (real reward persistence): posting first durably
        // commits a (party, player, score) credential; if the commit fails, the credit
        // stays pending and unposted.
        if (credential_store_) {
            ledger->set_credential_sink(
                [store = credential_store_.get(), party_id = request.party_id](
                    std::uint64_t player_id, std::int64_t score) {
                    return store->record_applied(party_id, player_id, score);
                });
            // Generation continuity (load on restart): backfill applied markers for
            // players already credited before the crash - replay does not double-credit;
            // markers are written back into credentials (surviving a second crash) and
            // pending markers are consumed.
            if (const auto rit = pending_restore_marks_.find(request.party_id);
                rit != pending_restore_marks_.end()) {
                std::vector<std::uint64_t> applied;
                applied.reserve(rit->second.size());
                for (const auto& [player_id, score] : rit->second) {
                    credential_store_->record_applied(request.party_id, player_id,
                                                       score);
                    applied.push_back(player_id);
                }
                ledger->restore(applied);
                pending_restore_marks_.erase(rit);
            }
        }
        // battle lives and dies with the instance: the enter stage collects participants
        // (forwarded through Instance::enter), tick advances with the Instance gameplay
        // clock, and finish settles and posts credits; the seed is instance_id (a
        // deterministic recomputation baseline, gameplay numbers follow the gameplay batch).
        auto battle = std::make_unique<apollo::game::battle::BattleRuntime>(
            instance->id(), instance->id(), ledger.get());
        if (!instance->attach_battle(std::move(battle))) {
            local_world_->destroy_instance(instance->id());
            local_world_->destroy_scene(scene->scene_id());
            result.error = LaunchError::SpawnRejected;
            return result;
        }
        settlements_[instance->id()] = std::move(ledger);
        result.scene_id = scene->scene_id();
        result.instance_id = instance->id();
    } else {
        if (!remote_spawner_) {
            result.error = LaunchError::SpawnRejected;
            return result;
        }
        auto spawned = remote_spawner_(*chosen, request);
        if (!spawned) {
            result.error = LaunchError::SpawnRejected;
            return result;
        }
        result.instance_id = spawned->first;
        result.scene_id = spawned->second;
    }

    ActiveSquadInstance binding;
    binding.party_id = request.party_id;
    binding.world_id = result.world_id;
    binding.instance_id = result.instance_id;
    binding.scene_id = result.scene_id;
    binding.members = std::move(members);
    for (const auto member : binding.members) busy_members_.insert(member);
    party_to_instance_[binding.party_id] = binding.instance_id;
    ++worlds_[result.world_id].used;
    // D11 admission credential issuance: issued per member at acceptance close-out from the accepted snapshot (expiring, single-use).
    // Issuer=Base switch-over (acceptance-reroute batch): wire-issued mode skips self-issue
    // -- the credential comes back from Base over the 976 push-down and enters through
    // ingest_admission_credential; until it lands, enter reports CredentialMissing (the
    // asynchronous window between acceptance and eligibility stamping).
    if (admission_credential_face_ && !wire_issued_credentials_) {
        admission_credential_face_->issue_for(
            binding.party_id, binding.instance_id,
            static_cast<std::uint64_t>(binding.world_id), binding.members);
    }
    active_.emplace(result.instance_id, std::move(binding));
    return result;
}

bool SquadInstanceService::release(std::uint64_t instance_id) {
    auto it = active_.find(instance_id);
    if (it == active_.end()) return false;
    if (it->second.world_id == local_world_id_) {
        if (!local_world_) return false;
        auto* instance = local_world_->find_instance(instance_id);
        if (!instance || !instance->is_destroyed()) return false;
        // The closing hook fires before Scene/Instance reclamation: the host destroys its
        // private script state here and removes anything left inside the instance (see
        // set_instance_closing for the hook).
        if (instance_closing_) instance_closing_(instance_id);
        if (!local_world_->destroy_instance(instance_id)) return false;
    }
    erase_binding(it);
    return true;
}

const ActiveSquadInstance* SquadInstanceService::find_by_party(
    std::uint64_t party_id) const noexcept {
    const auto it = party_to_instance_.find(party_id);
    if (it == party_to_instance_.end()) return nullptr;
    const auto bind = active_.find(it->second);
    return bind != active_.end() ? &bind->second : nullptr;
}

const ActiveSquadInstance* SquadInstanceService::find_by_instance(
    std::uint64_t instance_id) const noexcept {
    const auto it = active_.find(instance_id);
    return it != active_.end() ? &it->second : nullptr;
}

std::vector<ActiveSquadInstance> SquadInstanceService::activeBindings() const {
    std::vector<ActiveSquadInstance> bindings;
    bindings.reserve(active_.size());
    for (const auto& [instance_id, binding] : active_) {
        bindings.push_back(binding);
    }
    return bindings;
}

std::size_t SquadInstanceService::active_count() const noexcept { return active_.size(); }

std::size_t SquadInstanceService::used_capacity(std::uint32_t world_id) const noexcept {
    const auto it = worlds_.find(world_id);
    return it != worlds_.end() ? it->second.used : 0;
}

void SquadInstanceService::erase_binding(
    std::unordered_map<std::uint64_t, ActiveSquadInstance>::iterator it) {
    if (const auto pit = party_to_instance_.find(it->second.party_id);
        pit != party_to_instance_.end()) {
        party_to_instance_.erase(pit);
    }
    gameplay_.erase(it->second.instance_id);
    settlements_.erase(it->second.instance_id);
    // Credential lifetime = settlement generation: reclaimed at the terminal state (pending markers from restart load are consumed for the same party)
    if (credential_store_) credential_store_->erase(it->second.party_id);
    // D11 entry admission credentials: reclaimed with the binding when the instance reaches a terminal state (same generation contract as settlement credentials).
    if (admission_credential_face_)
        admission_credential_face_->drop_instance(it->second.instance_id);
    for (const auto member : it->second.members) busy_members_.erase(member);
    auto wit = worlds_.find(it->second.world_id);
    if (wit != worlds_.end() && wit->second.used > 0) --wit->second.used;
    active_.erase(it);
}

} // namespace squad_instance
