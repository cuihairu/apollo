// Squad instance unit tests (P2: launch admission, member entry and gameplay start, monster spawning, and goal/failure adjudication).
//
// Coverage:
//   1. Happy path: leader launches -> local World creates an independent Instance + temporary Scene;
//   2. Validation rejections: party missing / non-leader / oversized / member offline / member already in an instance;
//   3. Capacity adjudication: local full spills to remote; no capacity rejects; release reclaims capacity;
//   4. Recycle constraint: only terminal Instances are releasable, the Scene is reclaimed together with the Instance;
//   5. Entry and start: admission snapshot checks, scene creation on first entry, leader starts Running when the whole roster is in;
//   6. Entity isolation: each instance Scene has a private entity set and AOI;
//   7. Spawns and goals: quota-limited waves spawn into the Scene, kill reports meet the quota -> Finishing;
//   8. Failure adjudication: timeout -> cancel enters settlement (no success rewards), then the instance is releasable and reclaimed.

#include "apollo/game/core/entity.hpp"
#include "apollo/game/social/party.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/game/world/world.hpp"
#include "squad_instance/settlement_credential_store.hpp"
#include "squad_instance/settlement_id.hpp"
#include "squad_instance/settlement_record_store.hpp"
#include "squad_instance/squad_instance.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#define TEST_ASSERT(cond, msg)                                                               \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")"     \
                      << std::endl;                                                          \
            return false;                                                                    \
        }                                                                                    \
    } while (0)

namespace {

using apollo::game::social::PartyManager;
using apollo::game::world::World;
using squad_instance::ActiveSquadInstance;
using squad_instance::LaunchError;
using squad_instance::LaunchRequest;
using squad_instance::SquadInstanceService;

constexpr std::uint64_t kLeader = 100;
constexpr std::uint64_t kMemberB = 101;
constexpr std::uint64_t kMemberC = 102;
constexpr std::uint64_t kOutsider = 999;

LaunchRequest basic_request(std::uint64_t party_id, std::uint64_t requester = kLeader) {
    LaunchRequest req;
    req.party_id = party_id;
    req.requester_id = requester;
    req.map_id = 42;
    req.map_name = "squad-map";
    return req;
}

// Create a three-member party (first member is the leader) and return party_id.
std::uint64_t make_party(PartyManager& parties, std::uint64_t party_id,
                         std::uint64_t leader = kLeader,
                         std::uint64_t b = kMemberB, std::uint64_t c = kMemberC) {
    auto* party = parties.create(party_id, leader);
    party->add_member(b);
    party->add_member(c);
    return party_id;
}

bool test_squad_launch_happy_path() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, /*local_world_id=*/7);
    service.register_world(7, 4);

    const auto result = service.launch(basic_request(1));
    TEST_ASSERT(result.error == LaunchError::Ok, "launch accepted");
    TEST_ASSERT(result.world_id == 7, "local world chosen");
    TEST_ASSERT(result.instance_id != 0 && result.scene_id != 0, "ids allocated");

    auto* instance = world.find_instance(result.instance_id);
    TEST_ASSERT(instance != nullptr, "independent Instance created");
    TEST_ASSERT(instance->scene_id() == result.scene_id, "Instance bound to its Scene");
    TEST_ASSERT(world.find_instance_by_scene(result.scene_id) == instance,
                "Scene carries exactly this Instance");

    const auto* binding = service.find_by_party(1);
    TEST_ASSERT(binding != nullptr, "party binding recorded");
    TEST_ASSERT(binding->instance_id == result.instance_id, "binding instance id");
    TEST_ASSERT(binding->members.size() == 3, "roster snapshot taken");

    const auto* again = service.find_by_instance(result.instance_id);
    TEST_ASSERT(again != nullptr && again->party_id == 1, "instance lookup works");
    TEST_ASSERT(service.active_count() == 1, "active count");
    TEST_ASSERT(service.used_capacity(7) == 1, "capacity slot consumed");
    return true;
}

bool test_squad_launch_rejections() {
    PartyManager parties;
    World world;
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.set_max_squad_size(4);  // Admission size cap is lower than the Party capacity of 5

    // Party does not exist
    auto r = service.launch(basic_request(404));
    TEST_ASSERT(r.error == LaunchError::PartyNotFound, "unknown party rejected");

    // Launch by a non-leader
    make_party(parties, 1);
    LaunchRequest req = basic_request(1);
    req.requester_id = kMemberB;
    r = service.launch(req);
    TEST_ASSERT(r.error == LaunchError::NotLeader, "non-leader rejected");

    // Party size above the admission cap (5 members vs. cap 4)
    auto* party = parties.find(1);
    party->add_member(103);
    party->add_member(104);
    r = service.launch(basic_request(1));
    TEST_ASSERT(r.error == LaunchError::PartyTooLarge, "oversized party rejected");
    TEST_ASSERT(world.scene_count() == 0 && world.instance_count() == 0,
                "rejections create nothing");

    // Offline member (shrink the party below the cap first to avoid the size gate)
    party->leave(104);
    party->leave(103);
    service.set_member_online([](std::uint64_t id) { return id != kMemberC; });
    r = service.launch(basic_request(1));
    TEST_ASSERT(r.error == LaunchError::MemberOffline, "offline member rejected");
    return true;
}

bool test_squad_drain_gate() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    make_party(parties, 2, 200, 201, 202);
    SquadInstanceService service(parties, &world, /*local_world_id=*/7);
    service.register_world(7, 4);

    auto r = service.launch(basic_request(1));
    TEST_ASSERT(r.error == LaunchError::Ok, "pre-drain launch accepted");
    TEST_ASSERT(service.used_capacity(7) == 1, "slot consumed pre-drain");

    // Gate closed: new allocations rejected (Draining), existing instances unaffected
    service.set_drain(true);
    TEST_ASSERT(service.draining(), "gate closed");
    TEST_ASSERT(service.launch(basic_request(2, 200)).error == LaunchError::Draining,
                "launch rejected while draining");
    TEST_ASSERT(service.used_capacity(7) == 1, "no new slot while draining");
    TEST_ASSERT(service.enter(1, kLeader)
                    == SquadInstanceService::EnterError::Ok,
                "existing instance enter ok");
    TEST_ASSERT(service.enter(1, kMemberB)
                    == SquadInstanceService::EnterError::Ok,
                "existing instance enter ok");
    TEST_ASSERT(service.enter(1, kMemberC)
                    == SquadInstanceService::EnterError::Ok,
                "existing instance enter ok");
    TEST_ASSERT(service.start_gameplay(1, kLeader)
                    == SquadInstanceService::EnterError::Ok,
                "existing instance start ok");

    // Waiting side: instance teardown (abort cancellation path) -> binding/capacity returned
    TEST_ASSERT(service.abort(1), "abort closes existing instance");
    TEST_ASSERT(service.active_count() == 0, "binding reclaimed");
    TEST_ASSERT(service.used_capacity(7) == 0, "capacity returned");
    return true;
}

bool test_squad_launch_busy_member() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    make_party(parties, 2, 200, kMemberB, 202);  // Second party shares member B
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    auto r = service.launch(basic_request(1));
    TEST_ASSERT(r.error == LaunchError::Ok, "first party admitted");

    r = service.launch(basic_request(2, 200));
    TEST_ASSERT(r.error == LaunchError::MemberBusy, "member with active instance rejected");
    TEST_ASSERT(service.active_count() == 1, "no second binding created");
    return true;
}

bool test_squad_launch_capacity_and_recycle() {
    PartyManager parties;
    World world;
    make_party(parties, 1, kLeader, kMemberB, kMemberC);
    make_party(parties, 2, 200, 201, 202);
    make_party(parties, 3, 300, 301, 302);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 1);  // Local world hosts only one instance

    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "first admitted");
    auto r = service.launch(basic_request(2, 200));
    TEST_ASSERT(r.error == LaunchError::NoWorldCapacity, "capacity exhausted rejected");
    TEST_ASSERT(world.scene_count() == 1, "rejected request left no scene");

    // Non-terminal instances cannot be released
    const auto* binding = service.find_by_party(1);
    TEST_ASSERT(binding != nullptr, "binding present");
    TEST_ASSERT(!service.release(binding->instance_id), "active instance not releasable");

    // Release after reaching terminal state: Instance and temporary Scene reclaimed together, capacity slot returned
    const auto instance_id = binding->instance_id;  // release reclaims the binding, so copy the id first
    auto* instance = world.find_instance(instance_id);
    TEST_ASSERT(instance != nullptr, "instance resolvable");
    TEST_ASSERT(instance->cancel() && instance->settle() && instance->drain() &&
                    instance->destroy(),
                "instance reaches terminal state");
    TEST_ASSERT(service.release(instance_id), "terminal instance released");
    TEST_ASSERT(world.find_instance(instance_id) == nullptr && world.scene_count() == 0,
                "instance and temp scene reclaimed");
    TEST_ASSERT(service.used_capacity(1) == 0, "capacity slot returned");

    TEST_ASSERT(service.launch(basic_request(3, 300)).error == LaunchError::Ok,
                "capacity freed for next squad");
    return true;
}

bool test_squad_launch_selects_world_with_capacity() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    make_party(parties, 2, 200, 201, 202);
    make_party(parties, 3, 300, 301, 302);
    SquadInstanceService service(parties, &world, /*local_world_id=*/1);
    service.register_world(1, 1);  // Local world is full
    service.register_world(2, 2);  // Remote world has capacity

    std::map<std::uint32_t, LaunchRequest> remote_calls;
    service.set_remote_spawner([&remote_calls](std::uint32_t world_id,
                                               const LaunchRequest& req)
                                   -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
        remote_calls[world_id] = req;
        return std::make_pair(static_cast<std::uint64_t>(9000 + world_id),
                              static_cast<std::uint64_t>(8000 + world_id));
    });

    auto r = service.launch(basic_request(1));
    TEST_ASSERT(r.error == LaunchError::Ok && r.world_id == 1, "local first");
    TEST_ASSERT(world.instance_count() == 1, "local instance created");

    r = service.launch(basic_request(2, 200));
    TEST_ASSERT(r.error == LaunchError::Ok && r.world_id == 2, "overflow routed to remote");
    TEST_ASSERT(remote_calls.count(2) == 1, "remote spawner invoked once");
    TEST_ASSERT(remote_calls[2].party_id == 2 && remote_calls[2].map_id == 42,
                "remote request carries launch payload");
    TEST_ASSERT(r.instance_id == 9002 && r.scene_id == 8002, "remote ids propagated");
    TEST_ASSERT(world.instance_count() == 1, "remote spawn left local world untouched");
    TEST_ASSERT(service.active_count() == 2, "both bindings tracked");

    // Remote refusal: no binding created, no capacity consumed
    service.set_remote_spawner([](std::uint32_t, const LaunchRequest&)
                                   -> std::optional<std::pair<std::uint64_t, std::uint64_t>> {
        return std::nullopt;
    });
    auto refused = service.launch(basic_request(3, 300));
    TEST_ASSERT(refused.error == LaunchError::SpawnRejected, "remote refusal propagated");
    TEST_ASSERT(service.active_count() == 2, "refused launch bound nothing");
    TEST_ASSERT(service.find_by_party(3) == nullptr, "no binding for refused launch");
    return true;
}

bool test_squad_launch_temp_scene_fresh_per_instance() {
    PartyManager parties;
    World world;
    make_party(parties, 1, kLeader, kMemberB, kMemberC);
    make_party(parties, 2, 200, 201, 202);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    auto first = service.launch(basic_request(1));
    auto second = service.launch(basic_request(2, 200));
    TEST_ASSERT(first.error == LaunchError::Ok && second.error == LaunchError::Ok,
                "both squads admitted");
    TEST_ASSERT(first.scene_id != second.scene_id, "fresh temp scene per Instance");
    TEST_ASSERT(first.instance_id != second.instance_id, "independent instances");
    TEST_ASSERT(world.scene_count() == 2, "two temp scenes live");
    auto* inst = world.find_instance(first.instance_id);
    TEST_ASSERT(inst != nullptr &&
                world.find_instance_by_scene(second.scene_id) != inst,
                "scene-to-instance pairing is one-to-one");
    return true;
}

struct Case {
    const char* name;
    bool (*fn)();
};

// Minimal entity (for the isolation test; same pattern as CountingEntity in test_scene)
class TaggedEntity : public apollo::game::core::Entity {
public:
    explicit TaggedEntity(apollo::game::core::EntityId id) : Entity(id, "tagged") {}
};

bool test_squad_enter_and_start_gameplay() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    TEST_ASSERT(service.enter(404, kLeader) ==
                    SquadInstanceService::EnterError::NoBinding,
                "enter without binding rejected");

    std::uint64_t started_instance = 0, started_scene = 0;
    int started_calls = 0;
    service.set_instance_started(
        [&](std::uint64_t instance_id, std::uint64_t scene_id) {
            ++started_calls;
            started_instance = instance_id;
            started_scene = scene_id;
        });

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");
    TEST_ASSERT(service.enter(1, kOutsider) ==
                    SquadInstanceService::EnterError::NotRoster,
                "outsider enter rejected");
    auto* instance = world.find_instance(launch.instance_id);
    TEST_ASSERT(instance != nullptr &&
                    instance->state() == apollo::game::world::Instance::State::Create,
                "fresh instance in Create");

    // First entry drives Create->Initialize->Waiting
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::Ok,
                "leader enters");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Waiting,
                "first enter drives to Waiting");
    TEST_ASSERT(service.enter(1, kMemberB) == SquadInstanceService::EnterError::Ok,
                "member B enters");
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::Duplicate,
                "duplicate enter rejected");

    // Not all members in: non-leader rejected, missing members rejected
    TEST_ASSERT(service.start_gameplay(1, kMemberB) ==
                    SquadInstanceService::EnterError::NotLeader,
                "non-leader cannot start");
    TEST_ASSERT(service.start_gameplay(1, kLeader) ==
                    SquadInstanceService::EnterError::NotAllEntered,
                "start blocked until all roster entered");

    TEST_ASSERT(service.enter(1, kMemberC) == SquadInstanceService::EnterError::Ok,
                "member C enters");
    TEST_ASSERT(service.start_gameplay(1, kLeader) == SquadInstanceService::EnterError::Ok,
                "leader starts gameplay");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Running,
                "instance Running");
    TEST_ASSERT(started_calls == 1 && started_instance == launch.instance_id &&
                    started_scene == launch.scene_id,
                "started hook fired once with ids");
    TEST_ASSERT(service.start_gameplay(1, kLeader) ==
                    SquadInstanceService::EnterError::StateRejected,
                "second start rejected");
    return true;
}

bool test_squad_instance_isolation_between_instances() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    make_party(parties, 2, 200, 201, 202);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    const auto a = service.launch(basic_request(1));
    const auto b = service.launch(basic_request(2, 200));
    TEST_ASSERT(a.error == LaunchError::Ok && b.error == LaunchError::Ok, "both live");
    TEST_ASSERT(a.scene_id != b.scene_id, "distinct temp scenes");

    auto* scene_a = world.find_scene(a.scene_id);
    auto* scene_b = world.find_scene(b.scene_id);
    TEST_ASSERT(scene_a != nullptr && scene_b != nullptr && scene_a != scene_b,
                "independent Scene runtimes");

    // Entity isolation: scene A entities are invisible in scene B (both AOI and entity set are Scene-private)
    scene_a->spawn_entity(std::make_shared<TaggedEntity>(apollo::game::core::EntityId(10)));
    TEST_ASSERT(scene_a->get_entity_count() == 1, "scene A holds its entity");
    TEST_ASSERT(scene_b->get_entity_count() == 0, "scene B sees nothing of A");
    TEST_ASSERT(scene_b->get_entity(apollo::game::core::EntityId(10)) == nullptr,
                "entity lookup cannot cross scenes");

    scene_b->spawn_entity(std::make_shared<TaggedEntity>(apollo::game::core::EntityId(11)));
    TEST_ASSERT(scene_a->get_entity_count() == 1, "scene A unaffected by B spawn");
    return true;
}

// Run party 1 through the full startup flow (launch -> three members enter -> leader starts) and return the Running instance.
// launch_first=false is for cases where the binding already exists (admission checks are tested elsewhere).
apollo::game::world::Instance* run_party_to_running(SquadInstanceService& service,
                                                    World& world, bool launch_first = true) {
    if (launch_first && service.launch(basic_request(1)).error != LaunchError::Ok)
        return nullptr;
    for (const auto member : std::vector<std::uint64_t>{kLeader, kMemberB, kMemberC}) {
        if (service.enter(1, member) != SquadInstanceService::EnterError::Ok) return nullptr;
    }
    if (service.start_gameplay(1, kLeader) != SquadInstanceService::EnterError::Ok)
        return nullptr;
    const auto* binding = service.find_by_party(1);
    if (!binding) return nullptr;
    return world.find_instance(binding->instance_id);
}

bool test_squad_gameplay_goal_completion_drives_settlement() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    // No goal before start; set the goal after start, one goal per instance
    squad_instance::GameplayGoal goal;
    TEST_ASSERT(service.set_goal(404, goal) ==
                    SquadInstanceService::GameplayError::NoBinding,
                "goal without binding rejected");
    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    TEST_ASSERT(service.set_goal(1, goal) ==
                    SquadInstanceService::GameplayError::NotRunning,
                "goal rejected before Running");
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr &&
                    instance->state() == apollo::game::world::Instance::State::Running,
                "instance Running");
    TEST_ASSERT(service.set_goal(1, goal) ==
                    SquadInstanceService::GameplayError::InvalidGoal,
                "zero quota rejected");
    goal.monsters_to_defeat = 3;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set while Running");
    TEST_ASSERT(service.set_goal(1, goal) ==
                    SquadInstanceService::GameplayError::AlreadySet,
                "goal set once per instance");

    // Waves go into the instance-private Scene; the running total must not exceed the goal quota
    const auto* binding = service.find_by_party(1);
    auto* scene = world.find_scene(binding->scene_id);
    TEST_ASSERT(scene != nullptr && scene->get_entity_count() == 0, "scene empty pre-waves");
    TEST_ASSERT(service.spawn_wave(1, 2) == SquadInstanceService::GameplayError::Ok,
                "first wave admitted");
    TEST_ASSERT(scene->get_entity_count() == 2, "wave monsters live in instance scene");
    TEST_ASSERT(service.spawn_wave(1, 2) ==
                    SquadInstanceService::GameplayError::WaveTooLarge,
                "wave capped by quota");
    TEST_ASSERT(scene->get_entity_count() == 2, "rejected wave spawned nothing");
    TEST_ASSERT(service.spawn_wave(1, 0) ==
                    SquadInstanceService::GameplayError::InvalidRequest,
                "empty wave rejected");
    TEST_ASSERT(service.spawn_wave(1, 1) == SquadInstanceService::GameplayError::Ok,
                "final wave fills quota");

    // Kill reports: only this instance's monsters count; meeting the quota satisfies goal completion, settlement begins on the next tick
    //(success path -> Finishing: scores go into the battle input sequence first)
    TEST_ASSERT(service.report_monster_defeated(1, 424242) ==
                    SquadInstanceService::GameplayError::UnknownMonster,
                "unknown monster rejected");
    TEST_ASSERT(service.report_monster_defeated(1, 1, kLeader) ==
                    SquadInstanceService::GameplayError::Ok,
                "kill 1");
    TEST_ASSERT(service.report_monster_defeated(1, 1, kLeader) ==
                    SquadInstanceService::GameplayError::UnknownMonster,
                "dead monster not reportable twice");
    TEST_ASSERT(service.report_monster_defeated(1, 2, kMemberB) ==
                    SquadInstanceService::GameplayError::Ok,
                "kill 2");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Running,
                "quota not yet met");
    TEST_ASSERT(service.report_monster_defeated(1, 3, kMemberC) ==
                    SquadInstanceService::GameplayError::Ok,
                "kill 3 meets quota");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Running,
                "goal met pending tick");
    TEST_ASSERT(service.advance_tick(1, 1) == SquadInstanceService::GameplayError::Ok,
                "tick carries kill scores then settles");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Finishing,
                "goal completion drives settlement entry");
    TEST_ASSERT(scene->get_entity_count() == 0, "defeated monsters despawned");

    // Late gameplay inputs are rejected once settlement has begun
    TEST_ASSERT(service.report_monster_defeated(1, 4) ==
                    SquadInstanceService::GameplayError::NotRunning,
                "post-settlement kill rejected");
    TEST_ASSERT(service.spawn_wave(1, 1) == SquadInstanceService::GameplayError::NotRunning,
                "post-settlement spawn rejected");
    TEST_ASSERT(service.advance_tick(1) == SquadInstanceService::GameplayError::NotRunning,
                "post-settlement tick rejected");

    const auto progress = service.gameplay(1);
    TEST_ASSERT(progress.has_value() && progress->goal_set &&
                    progress->monsters_defeated == 3 && progress->monsters_spawned == 3,
                "progress reflects goal run");
    TEST_ASSERT(!progress->timed_out, "no timeout flagged");
    TEST_ASSERT(instance->settle(), "settlement advances to Rewarding");
    return true;
}

bool test_squad_gameplay_timeout_drives_failure_settlement() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    auto* instance = run_party_to_running(service, world);
    TEST_ASSERT(instance != nullptr, "running baseline");

    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 3;
    goal.timeout_ticks = 10;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal with timeout set");
    TEST_ASSERT(service.spawn_wave(1, 3) == SquadInstanceService::GameplayError::Ok,
                "wave spawned");

    // Gameplay clock is driven by Instance ticks; no failure before the deadline
    TEST_ASSERT(service.advance_tick(1, 5) == SquadInstanceService::GameplayError::Ok,
                "ticks advance");
    TEST_ASSERT(instance->tick_count() == 5, "instance gameplay clock advances");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Running,
                "within timeout");
    TEST_ASSERT(!service.gameplay(1)->timed_out, "no timeout yet");

    // Timeout -> failure adjudication: cancel enters settlement (no success rewards)
    TEST_ASSERT(service.advance_tick(1, 5) == SquadInstanceService::GameplayError::Ok,
                "timeout-crossing ticks accepted");
    TEST_ASSERT(service.gameplay(1)->timed_out, "timeout flagged");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Finishing,
                "failure drives settlement entry");
    TEST_ASSERT(service.report_monster_defeated(1, 1) ==
                    SquadInstanceService::GameplayError::NotRunning,
                "late kill rejected after failure");
    const auto progress = service.gameplay(1);
    TEST_ASSERT(progress->monsters_defeated == 0 && progress->timed_out,
                "no kills credited on failure");

    // Failure teardown runs the full terminal-state chain and release: Scene/Instance reclaimed, capacity returned
    for (const auto member : std::vector<std::uint64_t>{kLeader, kMemberB, kMemberC}) {
        TEST_ASSERT(instance->leave(apollo::game::core::PlayerId{member}), "member leaves");
    }
    TEST_ASSERT(instance->settle() && instance->drain() && instance->destroy(),
                "failure path reaches terminal state");
    TEST_ASSERT(service.release(instance->id()), "released");
    TEST_ASSERT(world.scene_count() == 0 && world.instance_count() == 0,
                "scene and instance reclaimed");
    TEST_ASSERT(service.used_capacity(1) == 0, "capacity returned");
    TEST_ASSERT(!service.gameplay(1).has_value(), "progress cleared with binding");
    return true;
}

bool test_squad_gameplay_guards_and_quotas() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    // Always reject without a binding or outside gameplay
    TEST_ASSERT(service.set_goal(404, {}) == SquadInstanceService::GameplayError::NoBinding,
                "goal without binding rejected");
    TEST_ASSERT(service.spawn_wave(404, 1) ==
                    SquadInstanceService::GameplayError::NoBinding,
                "spawn without binding rejected");
    TEST_ASSERT(service.report_monster_defeated(404, 1) ==
                    SquadInstanceService::GameplayError::NoBinding,
                "report without binding rejected");
    TEST_ASSERT(service.advance_tick(404) ==
                    SquadInstanceService::GameplayError::NoBinding,
                "tick without binding rejected");

    // Waiting (all members in, not started) is still outside gameplay
    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    for (const auto member : std::vector<std::uint64_t>{kLeader, kMemberB, kMemberC}) {
        TEST_ASSERT(service.enter(1, member) == SquadInstanceService::EnterError::Ok,
                    "roster enters");
    }
    const auto* binding = service.find_by_party(1);
    auto* instance = world.find_instance(binding->instance_id);
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Waiting,
                "Waiting pre-start");
    TEST_ASSERT(service.set_goal(1, {}) == SquadInstanceService::GameplayError::NotRunning,
                "goal rejected while Waiting");

    // Spawn/report before a goal is set: rejected; ticks still run (gameplay clock is decoupled from the goal)
    TEST_ASSERT(service.start_gameplay(1, kLeader) ==
                    SquadInstanceService::EnterError::Ok,
                "started");
    TEST_ASSERT(service.spawn_wave(1, 1) == SquadInstanceService::GameplayError::NoGoal,
                "spawn without goal rejected");
    TEST_ASSERT(service.report_monster_defeated(1, 1) ==
                    SquadInstanceService::GameplayError::NoGoal,
                "report without goal rejected");
    TEST_ASSERT(service.advance_tick(1, 3) == SquadInstanceService::GameplayError::Ok,
                "clock runs without goal");
    TEST_ASSERT(instance->tick_count() == 3, "ticks counted from start");

    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 2;
    goal.timeout_ticks = 100;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set after ticks");
    TEST_ASSERT(service.gameplay(1)->ticks_elapsed == 3,
                "progress clock mirrors instance clock");
    return true;
}


// Stand-in for the settlement business admission surface (in-process stand-in for the Base anchor long-term state): the ledger no longer holds an anchor pointer
// (todo L84 cross-boundary discipline); production credits go through the 958/959 business request; the stand-in records admitted scores per player as
// the Base-side truth, with a missing list injecting admission failures (pending/backfill paths).
// L132: the stand-in matches production semantics - replays of the same (player, settlement ID) are not double-credited (duplicate
// count is tracked); settlement_id = 0 uses the legacy contract with no replay tracking.
struct BusinessTable {
    std::map<std::uint64_t, std::int64_t> credited;  // Cumulative admitted score on the Base side
    std::map<std::uint64_t, std::size_t> submits;     // Business request count
    std::map<std::uint64_t, std::size_t> duplicates;  // Replay count for the same settlement ID
    std::set<std::uint64_t> missing;
    bool drop_reply = false;  // Lost-reply injection (D12 #1): Base has written, but the caller never received the reply
    bool submit(std::uint64_t id, std::int64_t score, std::uint64_t settlement_id) {
        if (missing.contains(id)) return false;
        ++submits[id];
        if (settlement_id != 0) {
            const bool seen = settled_ids[id].insert(settlement_id).second;
            if (!seen) {
                ++duplicates[id];  // Replay after a lost reply: admission is not double-credited
                return true;
            }
        }
        credited[id] += score;
        return !drop_reply;  // Lost reply: the table is credited (database written), but the caller treats it as not admitted
    }
    bool has(std::uint64_t id) const {
        return credited.contains(id) && !missing.contains(id);
    }
    std::map<std::uint64_t, std::set<std::uint64_t>> settled_ids;  // Player -> set of settlement IDs
};

BusinessTable make_business_table(std::initializer_list<std::uint64_t> ids) {
    BusinessTable table;
    for (const auto id : ids) table.credited.emplace(id, 0);
    return table;
}

std::int64_t exp_of(const BusinessTable& table, std::uint64_t id) {
    const auto it = table.credited.find(id);
    return it == table.credited.end() ? 0 : it->second;
}

// Wire the business admission seam (must be set before launch; admission reads this seam)
void wire_business_sink(squad_instance::SquadInstanceService& service,
                        BusinessTable& table) {
    service.set_business_sink(
        [&table](std::uint64_t player_id, std::int64_t score,
                 std::uint64_t settlement_id) {
        return table.submit(player_id, score, settlement_id)
                   ? squad_instance::SettlementLedger::ApplyError::Ok
                   : squad_instance::SettlementLedger::ApplyError::AvatarUnavailable;
    });
}

// Isolated on-disk directory (for settlement credential tests)
std::string make_tmp_dir(const char* tag) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() /
               ("apollo_squad_cred_" + std::string(tag) + "_" + std::to_string(now));
    std::filesystem::create_directories(dir);
    return dir.string();
}

bool test_squad_settlement_idempotent_credit_and_retry() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");
    TEST_ASSERT(!service.settlement(404).has_value(), "no settlement for unknown party");

    // Admission opens the ledger: the roster snapshot is recorded; not complete until credited
    auto snap = service.settlement(1);
    TEST_ASSERT(snap.has_value() && snap->roster_size == 3 && snap->applied == 0 &&
                    !snap->complete,
                "settlement opened with roster snapshot");

    // Explicit reward entry (host reward table/direct-test surface): idempotent - repeated credits are recorded once
    TEST_ASSERT(service.credit_settlement(1, kLeader, 50) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "leader credited");
    TEST_ASSERT(exp_of(table, kLeader) == 50, "reward lands on base exp");
    TEST_ASSERT(table.submits.at(kLeader) == 1,
                "settlement submits one business request to base");
    TEST_ASSERT(service.credit_settlement(1, kLeader, 50) ==
                    squad_instance::SettlementLedger::ApplyError::AlreadyApplied,
                "double credit refused");
    TEST_ASSERT(exp_of(table, kLeader) == 50, "no double exp on retry");
    TEST_ASSERT(service.credit_settlement(1, kOutsider, 10) ==
                    squad_instance::SettlementLedger::ApplyError::UnknownPlayer,
                "non-roster credit refused");

    // Business surface temporarily unavailable: credit stays pending; backfilled once after recovery
    table.missing.insert(kMemberC);
    TEST_ASSERT(service.credit_settlement(1, kMemberC, 30) ==
                    squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                "unavailable avatar unsettled");
    snap = service.settlement(1);
    TEST_ASSERT(snap->applied == 1 && snap->pending == 1 && !snap->complete,
                "partial settlement visible");
    table.missing.erase(kMemberC);
    TEST_ASSERT(service.retry_settlement(1) == 1, "retry drains unsettled");
    TEST_ASSERT(exp_of(table, kMemberC) == 30, "drained reward lands once");
    TEST_ASSERT(service.retry_settlement(1) == 0, "settled entries not re-credited");

    // Remaining members close out via backfill
    TEST_ASSERT(service.credit_settlement(1, kMemberB, 20) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "member B credited");
    snap = service.settlement(1);
    TEST_ASSERT(snap->complete && snap->applied == 3, "settlement complete");
    return true;
}

// D12 #1 (L132 settlement idempotence): database written but reply lost -> retry with the same settlement ID does not duplicate.
// Production contract = ledger (World-side pending credits, retry with the same settlement ID) plus Base-side dedup on settlement ID
// (the ring and exp are one persistence unit); the BusinessTable stand-in here models the same semantics
// (drop_reply injects "Base written but reply not delivered").
bool test_squad_settlement_lost_reply_retry_same_settlement_id() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader});
    wire_business_sink(service, table);
    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");

    // Lost reply: Base has credited the player, the ledger treats it as not admitted (pending backfill)
    table.drop_reply = true;
    TEST_ASSERT(service.credit_settlement(1, kLeader, 50) ==
                    squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                "lost reply deferred");
    TEST_ASSERT(exp_of(table, kLeader) == 50, "base wrote despite lost reply");
    auto snap = service.settlement(1);
    TEST_ASSERT(snap.has_value() && snap->pending == 1 && snap->applied == 0,
                "ledger shows pending after lost reply");

    // Reply restored -> backfill replays the same settlement ID: Base dedup hits, no double credit
    table.drop_reply = false;
    TEST_ASSERT(service.retry_settlement(1) == 1, "retry re-submits same settlement");
    TEST_ASSERT(exp_of(table, kLeader) == 50, "replay did not double credit");
    const auto dup = table.duplicates.find(kLeader);
    TEST_ASSERT(dup != table.duplicates.end() && dup->second == 1,
                "lost-reply replay flagged duplicate");
    snap = service.settlement(1);
    TEST_ASSERT(snap.has_value() && snap->applied == 1 && snap->pending == 0,
                "ledger closed after lost-reply replay");
    return true;
}

// L132 settlement ID simulated-generation domain: assembler pure function (settlement_id.hpp contract).
// Salt differentiates by domain (any change in world/cell/epoch yields a different value, same inputs are stable); 0 is reserved (unassembled
// = legacy contract using instance_id directly); over-wide instance numbers fold deterministically.
bool test_settlement_id_salt_and_compose_faces() {
    using squad_instance::compose_settlement_id;
    using squad_instance::settlement_id_salt;
    const auto salt_a = settlement_id_salt(1, 21, 1000);
    TEST_ASSERT(salt_a != 0, "assembled salt never 0");
    TEST_ASSERT(settlement_id_salt(1, 21, 1000) == salt_a, "salt deterministic");
    TEST_ASSERT(settlement_id_salt(1, 21, 2000) != salt_a,
                "epoch advance changes salt (process generation)");
    TEST_ASSERT(settlement_id_salt(1, 22, 1000) != salt_a,
                "cell identity changes salt (parallel cells)");
    TEST_ASSERT(settlement_id_salt(2, 21, 1000) != salt_a,
                "world identity changes salt");

    TEST_ASSERT(compose_settlement_id(0, 7) == 7,
                "unassembled salt keeps legacy instance id passthrough");
    TEST_ASSERT(compose_settlement_id(salt_a, 7) == ((salt_a << 32) | 7),
                "composed id = salt high | instance low");
    const auto folded = compose_settlement_id(salt_a, 0x1FFFFFFFFULL);
    TEST_ASSERT(folded == compose_settlement_id(salt_a, 0x1FFFFFFFFULL),
                "oversized instance fold deterministic");
    TEST_ASSERT((folded >> 32) == salt_a, "folded id stays in salt domain");
    return true;
}

// L132 gap closed: instance ids are bare in-process counters (reset to 1 on restart, each cell starts minting at 1),
// using them directly as settlement IDs collides across generations - Base dedup ring misjudges legitimate new-generation settlements as
// duplicates = silently dropped rewards. With the salt assembled: cross-process generations (epoch change) and cross-cell ids are distinct,
// and stable within a generation.
bool test_squad_settlement_id_generation_distinct() {
    // Legacy contract (no salt): same instance number in two generations -> same settlement ID (the current collision gap).
    {
        PartyManager parties;
        World world;
        make_party(parties, 1);
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        auto table = make_business_table({kLeader});
        wire_business_sink(service, table);
        const auto launch = service.launch(basic_request(1));
        TEST_ASSERT(launch.error == LaunchError::Ok, "legacy gen1 launched");
        TEST_ASSERT(service.credit_settlement(1, kLeader, 30) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "legacy gen1 credited");
        TEST_ASSERT(*table.settled_ids.at(kLeader).begin() == launch.instance_id,
                    "unwired salt keeps instance id verbatim (legacy)");
    }
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService gen1(parties, &world, 1);
    gen1.register_world(1, 4);
    gen1.set_settlement_id_salt(
        squad_instance::settlement_id_salt(1, 21, /*start_epoch=*/1000));
    auto table1 = make_business_table({kLeader});
    wire_business_sink(gen1, table1);
    const auto l1 = gen1.launch(basic_request(1));
    TEST_ASSERT(l1.error == LaunchError::Ok, "gen1 launched");
    TEST_ASSERT(gen1.credit_settlement(1, kLeader, 30) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "gen1 credited");
    const auto id1 = *table1.settled_ids.at(kLeader).begin();

    // New process generation in the same cell (same instance number after restart resetting to 1): salt differs -> settlement ID differs.
    World world2;
    SquadInstanceService gen2(parties, &world2, 1);
    gen2.register_world(1, 4);
    gen2.set_settlement_id_salt(
        squad_instance::settlement_id_salt(1, 21, /*start_epoch=*/2000));
    auto table2 = make_business_table({kLeader});
    wire_business_sink(gen2, table2);
    const auto l2 = gen2.launch(basic_request(1));
    TEST_ASSERT(l2.error == LaunchError::Ok && l2.instance_id == l1.instance_id,
                "gen2 re-mints same instance id (bare counter reset)");
    TEST_ASSERT(gen2.credit_settlement(1, kLeader, 30) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "gen2 credited");
    const auto id2 = *table2.settled_ids.at(kLeader).begin();
    TEST_ASSERT(id1 != id2,
                "new generation settlement id differs (no silent reward loss)");
    TEST_ASSERT(table2.duplicates.find(kLeader) == table2.duplicates.end(),
                "gen2 credit not misjudged duplicate");

    // Parallel cells (same world/generation/millisecond, different cell identity): salt differs -> settlement ID differs.
    World world3;
    SquadInstanceService gen3(parties, &world3, 1);
    gen3.register_world(1, 4);
    gen3.set_settlement_id_salt(
        squad_instance::settlement_id_salt(1, 22, /*start_epoch=*/1000));
    auto table3 = make_business_table({kLeader});
    wire_business_sink(gen3, table3);
    const auto l3 = gen3.launch(basic_request(1));
    TEST_ASSERT(l3.error == LaunchError::Ok && l3.instance_id == l1.instance_id,
                "parallel cell re-mints same instance id");
    TEST_ASSERT(gen3.credit_settlement(1, kLeader, 30) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "parallel cell credited");
    const auto id3 = *table3.settled_ids.at(kLeader).begin();
    TEST_ASSERT(id1 != id3 && id3 != id2, "parallel cell settlement id differs");
    return true;
}

// L132: dedup contract unchanged with the salt assembled - a lost-reply replay within the same generation still uses the same settlement ID -
// Base dedup hits and prevents double credit (stability within the composite key domain).
bool test_squad_settlement_id_salted_lost_reply_retry_same_id() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.set_settlement_id_salt(
        squad_instance::settlement_id_salt(1, 21, /*start_epoch=*/1000));
    auto table = make_business_table({kLeader});
    wire_business_sink(service, table);
    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");

    table.drop_reply = true;
    TEST_ASSERT(service.credit_settlement(1, kLeader, 50) ==
                    squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                "lost reply deferred");
    TEST_ASSERT(exp_of(table, kLeader) == 50, "base wrote despite lost reply");
    const auto first_id = *table.settled_ids.at(kLeader).begin();
    TEST_ASSERT((first_id >> 32) != 0, "salted id carries generation domain");

    table.drop_reply = false;
    TEST_ASSERT(service.retry_settlement(1) == 1, "retry re-submits same settlement");
    TEST_ASSERT(exp_of(table, kLeader) == 50, "replay did not double credit");
    TEST_ASSERT(table.duplicates.at(kLeader) == 1,
                "salted replay flagged duplicate exactly once");
    TEST_ASSERT(table.settled_ids.at(kLeader).size() == 1,
                "retry kept the same settlement id");
    return true;
}

bool test_squad_settlement_battle_settles_on_goal_completion() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");

    // Goal completion -> Instance finish -> battle settlement credits the full roster (existing reward interface)
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 1;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set");
    TEST_ASSERT(service.spawn_wave(1, 1) == SquadInstanceService::GameplayError::Ok,
                "wave spawned");
    const auto* binding = service.find_by_party(1);
    TEST_ASSERT(service.report_monster_defeated(1, 1) ==
                    SquadInstanceService::GameplayError::Ok,
                "goal met");
    TEST_ASSERT(service.advance_tick(1, 1) == SquadInstanceService::GameplayError::Ok,
                "settle tick");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Finishing,
                "settlement entered");
    auto snap = service.settlement(1);
    TEST_ASSERT(snap.has_value() && snap->complete && snap->applied == 3,
                "battle settle applied whole roster");

    // Battle settlement is closed out: explicit extra credits are always idempotently rejected
    TEST_ASSERT(service.credit_settlement(1, kLeader, 1) ==
                    squad_instance::SettlementLedger::ApplyError::AlreadyApplied,
                "post-settle credit refused");

    // No reporter attribution (reporter=0) -> the event is not credited to any roster member: a zero score still submits a business request, but
    // Base sees no increment (dirty-bit/write-authority semantics belong to Base; the ledger only admits, it does not adjudicate)
    TEST_ASSERT(exp_of(table, kLeader) == 0, "unattributed kill credits no exp");
    TEST_ASSERT(table.submits.at(kLeader) == 1 && exp_of(table, kLeader) == 0,
                "zero-score settle submits but credits nothing");
    return true;
}

// Kill report -> normal battle path score: the reporter's hit score is credited through the battle input sequence
//(the sole score source is battle hit events; no separate entry on the ledger side).
bool test_squad_kill_scores_flow_through_battle() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");

    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 1;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set");
    TEST_ASSERT(service.spawn_wave(1, 1) == SquadInstanceService::GameplayError::Ok,
                "wave spawned");

    // Kill with a reporter -> next tick's input sequence carries the hit -> finish -> settlement score > 0
    TEST_ASSERT(service.report_monster_defeated(1, 1, kLeader) ==
                    SquadInstanceService::GameplayError::Ok,
                "attributed kill");
    TEST_ASSERT(service.advance_tick(1, 1) == SquadInstanceService::GameplayError::Ok,
                "tick rides the hit then settles");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Finishing,
                "settlement entered after score ride");
    const auto snap = service.settlement(1);
    TEST_ASSERT(snap.has_value() && snap->complete && snap->applied == 3,
                "roster settled");
    TEST_ASSERT(exp_of(table, kLeader) > 0, "reporter score credited via battle");
    TEST_ASSERT(exp_of(table, kMemberB) == 0, "non-reporter scores nothing");
    TEST_ASSERT(table.submits.at(kLeader) == 1, "reporter score submitted to base");
    return true;
}

bool test_squad_settlement_recovery_and_failure_line() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");

    // Recovery surface: backfill the credited flags, replays are not double-credited (prevents duplicate settlement after restart)
    service.restore_settlement(1, {kLeader});
    TEST_ASSERT(service.credit_settlement(1, kLeader, 50) ==
                    squad_instance::SettlementLedger::ApplyError::AlreadyApplied,
                "restored mark dedups replay");
    TEST_ASSERT(exp_of(table, kLeader) == 0, "replay credits nothing");
    auto snap = service.settlement(1);
    TEST_ASSERT(snap->applied == 1 && !snap->complete, "restored state visible");

    // Failure path: timeout cancels the run - battle does not settle and no rewards are credited
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 3;
    goal.timeout_ticks = 1;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal with timeout");
    TEST_ASSERT(service.advance_tick(1, 2) == SquadInstanceService::GameplayError::Ok,
                "timeout crossed");
    snap = service.settlement(1);
    TEST_ASSERT(snap->applied == 1 && !snap->complete,
                "failure line settles no rewards");
    TEST_ASSERT(service.retry_settlement(1) == 0, "nothing to retry after failure");
    TEST_ASSERT(exp_of(table, kMemberB) == 0 && exp_of(table, kMemberC) == 0,
                "no exp on failure");

    // Terminal release clears the ledger along with the binding
    for (const auto member : std::vector<std::uint64_t>{kLeader, kMemberB, kMemberC}) {
        TEST_ASSERT(instance->leave(apollo::game::core::PlayerId{member}), "member leaves");
    }
    TEST_ASSERT(instance->settle() && instance->drain() && instance->destroy(),
                "terminal reached");
    TEST_ASSERT(service.release(launch.instance_id), "released");
    TEST_ASSERT(!service.settlement(1).has_value(), "settlement cleared with binding");
    return true;
}


// Leaving/Instance destruction does not unload long-term data (P1-3 acceptance): mid-run member departure (disconnect uses the same
// terms), and destruction after the remaining members succeed all leave Base long-term state intact - scores are not reset,
// profile views remain resolvable; rejecting a repeated leave likewise leaves data untouched.
bool test_squad_departure_keeps_long_term_state() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    auto* instance = run_party_to_running(service, world);
    TEST_ASSERT(instance != nullptr, "running baseline");

    // Seed existing long-term score into the Base profile (baseline: leave/destroy must not disturb stored data)
    TEST_ASSERT(service.credit_settlement(1, kMemberB, 40) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "pre-departure credit lands");
    TEST_ASSERT(exp_of(table, kMemberB) == 40, "baseline exp on base profile");

    // Member B leaves mid-run (disconnect uses the same terms): the Base profile stays loaded and the score is unchanged
    TEST_ASSERT(service.leave(1, kMemberB) == SquadInstanceService::LeaveError::Ok,
                "member departs mid-run");
    TEST_ASSERT(table.has(kMemberB), "leaver avatar still resolvable");
    TEST_ASSERT(exp_of(table, kMemberB) == 40, "departure leaves exp intact");
    TEST_ASSERT(service.leave(1, kMemberB) ==
                    SquadInstanceService::LeaveError::NotInInstance,
                "second departure rejected");
    TEST_ASSERT(table.has(kMemberB) && exp_of(table, kMemberB) == 40,
                "rejected departure also leaves data intact");

    // Remaining members reach the goal on the success path -> settlement credits only present hits (departed members are no longer credited)
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 1;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set");
    TEST_ASSERT(service.spawn_wave(1, 1) == SquadInstanceService::GameplayError::Ok,
                "wave spawned");
    TEST_ASSERT(service.report_monster_defeated(1, 1, kLeader) ==
                    SquadInstanceService::GameplayError::Ok,
                "leader meets goal");
    TEST_ASSERT(service.advance_tick(1, 1) == SquadInstanceService::GameplayError::Ok,
                "settle tick");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Finishing,
                "settlement entered");

    // Instance destruction (three-stage dismiss teardown): Base profiles of departed and present members are all preserved
    TEST_ASSERT(service.dismiss(1), "dismiss completes teardown");
    TEST_ASSERT(world.instance_count() == 0 && world.scene_count() == 0,
                "instance and scene reclaimed");
    TEST_ASSERT(service.active_count() == 0 && service.used_capacity(1) == 0,
                "binding cleared and capacity returned");

    // Destruction does not unload long-term data: all three Base profiles remain resolvable, the departed member's score is unchanged,
    // and present members' settlement scores are credited
    for (const auto id : {kLeader, kMemberB, kMemberC}) {
        TEST_ASSERT(table.has(id), "profile survives instance destroy");
    }
    TEST_ASSERT(exp_of(table, kMemberB) == 40, "departed member exp survives destroy");
    TEST_ASSERT(exp_of(table, kLeader) > 0, "leader battle settlement landed");
    return true;
}

bool test_squad_dismiss_evicts_players_and_reclaims() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    make_party(parties, 2, 200, 201, 202);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    int closing_calls = 0;
    service.set_instance_closing([&](std::uint64_t) { ++closing_calls; });

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");

    // In gameplay but not in settlement: teardown is not allowed
    TEST_ASSERT(!service.dismiss(1), "dismiss refused while Running");

    // Success path enters settlement -> teardown: remove players -> advance settlement -> destroy -> release
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 1;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set");
    TEST_ASSERT(service.spawn_wave(1, 1) == SquadInstanceService::GameplayError::Ok,
                "wave spawned");
    TEST_ASSERT(service.report_monster_defeated(1, 1) ==
                    SquadInstanceService::GameplayError::Ok,
                "goal met");
    TEST_ASSERT(service.advance_tick(1, 1) == SquadInstanceService::GameplayError::Ok,
                "settle tick");
    TEST_ASSERT(service.dismiss(1), "dismiss completes teardown");
    TEST_ASSERT(closing_calls == 1, "closing hook fired once");

    // World registry is clean: Instance and temporary Scene reclaimed together
    TEST_ASSERT(world.instance_count() == 0 && world.scene_count() == 0,
                "instance and temp scene reclaimed");
    TEST_ASSERT(world.find_instance(launch.instance_id) == nullptr &&
                    world.find_scene(launch.scene_id) == nullptr,
                "registry lookups empty");
    // Binding and ledger entries are cleared with it
    TEST_ASSERT(service.find_by_party(1) == nullptr && service.active_count() == 0,
                "binding erased");
    TEST_ASSERT(!service.gameplay(1).has_value() && !service.settlement(1).has_value(),
                "gameplay and settlement ledgers cleared");
    TEST_ASSERT(service.used_capacity(1) == 0, "capacity returned");

    // The failure path can also be torn down (timeout cancel -> Finishing)
    const auto second = service.launch(basic_request(2, 200));
    TEST_ASSERT(second.error == LaunchError::Ok, "capacity reusable after dismiss");
    (void)second;
    return true;
}

bool test_squad_dismiss_on_failure_line_and_guards() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    // Teardown without a binding is rejected
    TEST_ASSERT(!service.dismiss(404), "dismiss without binding refused");

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");

    // Teardown is not allowed in Create/Waiting
    TEST_ASSERT(!service.dismiss(1), "dismiss refused before settlement");
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");

    // Failure path: timeout enters settlement -> teardown
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 3;
    goal.timeout_ticks = 1;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal with timeout");
    TEST_ASSERT(service.advance_tick(1, 2) == SquadInstanceService::GameplayError::Ok,
                "timeout crossed");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Finishing,
                "failure settlement entered");
    TEST_ASSERT(service.dismiss(1), "dismiss completes failure teardown");
    TEST_ASSERT(world.instance_count() == 0 && world.scene_count() == 0,
                "failure path reclaims too");
    return true;
}

bool test_squad_late_input_refused_after_settlement() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");

    // Enter settlement (timeout failure path)
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 1;
    goal.timeout_ticks = 1;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set");
    TEST_ASSERT(service.advance_tick(1, 2) == SquadInstanceService::GameplayError::Ok,
                "timeout crossed");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Finishing,
                "settlement entered");

    // Late enter/start during settlement: always StateRejected (previously misreported as Duplicate)
    TEST_ASSERT(service.enter(1, kMemberB) ==
                    SquadInstanceService::EnterError::StateRejected,
                "late enter refused as StateRejected");
    TEST_ASSERT(service.start_gameplay(1, kLeader) ==
                    SquadInstanceService::EnterError::StateRejected,
                "late start refused");
    // Late gameplay input: NotRunning
    TEST_ASSERT(service.spawn_wave(1, 1) == SquadInstanceService::GameplayError::NotRunning,
                "late spawn refused");
    TEST_ASSERT(service.credit_settlement(1, kLeader, 5) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "settlement credit still accepted in settlement phase");

    TEST_ASSERT(service.dismiss(1), "dismissed");
    // Binding gone after teardown: every entry point returns NoBinding
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::NoBinding,
                "enter after dismiss is NoBinding");
    TEST_ASSERT(service.credit_settlement(1, kLeader, 5) ==
                    squad_instance::SettlementLedger::ApplyError::UnknownPlayer,
                "credit after dismiss refused");
    TEST_ASSERT(!service.dismiss(1), "second dismiss refused");
    return true;
}


bool test_squad_nobody_entered_abort_policy() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    make_party(parties, 2, 200, 201, 202);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    int closing_calls = 0;
    service.set_instance_closing([&](std::uint64_t) { ++closing_calls; });

    // Nobody entered (stuck in Create): policy teardown = abort with full reclamation
    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    TEST_ASSERT(service.abort(1), "abort reclaims never-entered instance");
    TEST_ASSERT(closing_calls == 1, "closing hook fired");
    TEST_ASSERT(world.instance_count() == 0 && world.scene_count() == 0,
                "nothing left behind");
    TEST_ASSERT(service.used_capacity(1) == 0, "capacity returned");
    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok,
                "same party can relaunch");

    // Partial entry (stuck in Waiting) can also be aborted, and players are removed
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::Ok,
                "leader enters");
    auto* instance = world.find_instance(service.find_by_party(1)->instance_id);
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Waiting,
                "Waiting after partial entry");
    TEST_ASSERT(service.abort(1), "abort from Waiting");
    TEST_ASSERT(world.instance_count() == 0 && world.scene_count() == 0,
                "Waiting abort reclaims");
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::NoBinding,
                "enter after abort is NoBinding");

    // Abort during gameplay: cancellation path (no success rewards), settlement view is empty
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);
    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "relaunched");
    instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 5;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set");
    TEST_ASSERT(service.abort(1), "abort mid-gameplay");
    TEST_ASSERT(!service.find_by_party(1) && service.gameplay(1) == std::nullopt,
                "binding and gameplay cleared");
    TEST_ASSERT(!service.settlement(1).has_value(),
                "settlement cleared with binding");
    TEST_ASSERT(exp_of(table, kLeader) == 0, "abort settles no rewards");
    TEST_ASSERT(service.launch(basic_request(2, 200)).error == LaunchError::Ok,
                "capacity freed for other squad");
    TEST_ASSERT(service.abort(2), "fresh instance abortable");
    // Abort without a binding and repeated abort are rejected (teardown releases the binding)
    TEST_ASSERT(!service.abort(404), "abort without binding refused");
    TEST_ASSERT(!service.abort(2), "second abort refused");
    return true;
}

bool test_squad_all_exit_drives_failure_line() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 5;  // No timeout set, to test the departure path in isolation
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal without timeout");

    // Non-roster departure is rejected
    TEST_ASSERT(service.leave(1, kOutsider) ==
                    SquadInstanceService::LeaveError::NotRoster,
                "outsider leave refused");
    TEST_ASSERT(service.leave(404, kLeader) ==
                    SquadInstanceService::LeaveError::NoBinding,
                "unknown party leave refused");

    // Mid-run departure can be followed by re-entry (Running admission window)
    TEST_ASSERT(service.leave(1, kMemberB) == SquadInstanceService::LeaveError::Ok,
                "member B leaves");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Running,
                "instance survives partial exit");
    TEST_ASSERT(service.enter(1, kMemberB) == SquadInstanceService::EnterError::Ok,
                "member B re-enters");

    // All members depart -> failure adjudication (nobody left to continue): enters settlement, no rewards
    TEST_ASSERT(service.leave(1, kMemberB) == SquadInstanceService::LeaveError::Ok,
                "member B leaves again");
    TEST_ASSERT(service.leave(1, kMemberC) == SquadInstanceService::LeaveError::Ok,
                "member C leaves");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Running,
                "leader alone keeps it running");
    TEST_ASSERT(service.leave(1, kLeader) == SquadInstanceService::LeaveError::Ok,
                "last member leaves");
    const auto progress = service.gameplay(1);
    TEST_ASSERT(progress.has_value() && progress->all_exited, "all-exit flagged");
    TEST_ASSERT(instance->state() == apollo::game::world::Instance::State::Finishing,
                "all-exit drives settlement entry");
    TEST_ASSERT(service.settlement(1)->applied == 0, "no rewards on all-exit");
    TEST_ASSERT(service.dismiss(1), "dismiss completes all-exit teardown");
    TEST_ASSERT(world.instance_count() == 0 && world.scene_count() == 0,
                "reclaimed after all-exit");
    return true;
}

bool test_squad_party_disband_aborts_instance() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    // Dismiss without a binding: no service-side action needed
    TEST_ASSERT(!service.abort(1), "abort without instance refused");

    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    auto* instance = run_party_to_running(service, world, /*launch_first=*/false);
    TEST_ASSERT(instance != nullptr, "running");
    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 5;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal set");

    // Party disband -> abort teardown: instance destroyed, members unbound (MemberBusy cleared)
    TEST_ASSERT(parties.disband(1, kLeader), "party disbanded");
    TEST_ASSERT(service.abort(1), "instance aborted on disband");
    TEST_ASSERT(world.instance_count() == 0 && world.scene_count() == 0,
                "disband teardown reclaims");
    TEST_ASSERT(service.active_count() == 0, "binding erased");
    // Members can form a new party and launch a new instance (busy flag cleared)
    auto* party2 = parties.create(2, kLeader);
    party2->add_member(kMemberB);
    party2->add_member(kMemberC);
    TEST_ASSERT(service.launch(basic_request(2)).error == LaunchError::Ok,
                "same members admitted in new party");
    return true;
}

bool test_squad_process_recovery_policy() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    // Process one: instance runs and credits one entry
    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");
    TEST_ASSERT(service.credit_settlement(1, kLeader, 40) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "credited in first process");
    TEST_ASSERT(exp_of(table, kLeader) == 40, "exp persisted via base profile");
    TEST_ASSERT(service.abort(1), "process one torn down");
    TEST_ASSERT(service.active_count() == 0, "process one settled down");

    // Process two (restart = fresh service/World, transient instance state dies with the process): starts admitting from scratch
    SquadInstanceService restarted(parties, &world, 1);
    restarted.register_world(1, 4);
    wire_business_sink(restarted, table);
    TEST_ASSERT(restarted.active_count() == 0, "no phantom bindings after restart");
    TEST_ASSERT(restarted.launch(basic_request(1)).error == LaunchError::Ok,
                "fresh admission after restart");

    // Recovery surface: backfill credited flags from persistent traces, replays are not double-credited
    restarted.restore_settlement(1, {kLeader});
    TEST_ASSERT(restarted.credit_settlement(1, kLeader, 40) ==
                    squad_instance::SettlementLedger::ApplyError::AlreadyApplied,
                "replay refused after restore");
    TEST_ASSERT(exp_of(table, kLeader) == 40, "no double exp across restart");
    return true;
}

// ---- Settlement dedup credential persistence (P2-4 real reward persistence): credits first commit the credential to disk,
// and after a process restart the credential is loaded and backfilled - replays not double-credited, pending credits not missed, terminal credentials reclaimed. ----

bool test_settlement_credential_store_roundtrip() {
    const auto dir = make_tmp_dir("store");
    squad_instance::SettlementCredentialStore store(dir);

    TEST_ASSERT(store.record_applied(5, kLeader, 40), "credential committed");
    TEST_ASSERT(store.record_applied(5, kMemberB, 20), "second credential committed");
    TEST_ASSERT(store.record_applied(5, kLeader, 40), "duplicate commit idempotent");

    auto marks = store.load_all();
    TEST_ASSERT(marks.size() == 1 && marks.count(5) == 1, "one party loaded");
    TEST_ASSERT(marks[5].size() == 2 && marks[5].at(kLeader) == 40 &&
                    marks[5].at(kMemberB) == 20,
                "applied players with scores loaded");

    TEST_ASSERT(store.record_applied(7, 200, 9), "second party committed");
    marks = store.load_all();
    TEST_ASSERT(marks.size() == 2 && marks[7].size() == 1, "two parties loaded");

    TEST_ASSERT(store.erase(5), "erase ok");
    TEST_ASSERT(!std::filesystem::exists(std::filesystem::path(dir) / "settlement_5.cred"),
                "credential file reclaimed");
    marks = store.load_all();
    TEST_ASSERT(marks.size() == 1 && marks.count(7) == 1, "erased party gone");

    // Garbage lines are skipped, parseable lines kept; leftover .tmp files from a crash are not credited
    {
        std::ofstream garbage(std::filesystem::path(dir) / "settlement_9.cred",
                              std::ios::binary | std::ios::trunc);
        garbage << "not a line\n123 45\nxxx\n";
    }
    marks = store.load_all();
    TEST_ASSERT(marks.size() == 2 && marks[9].size() == 1 && marks[9].at(123) == 45,
                "malformed lines skipped, parseable kept");

    // Directory cannot be created (path occupied by a regular file): commit failure is reported truthfully as false
    const auto blocker = std::filesystem::path(dir) / "blocker";
    {
        std::ofstream file(blocker, std::ios::binary | std::ios::trunc);
        file << "x";
    }
    squad_instance::SettlementCredentialStore blocked((blocker / "settlements").string());
    TEST_ASSERT(!blocked.record_applied(1, kLeader, 5), "uncommittable store reports false");
    TEST_ASSERT(blocked.load_all().empty(), "unreadable store loads empty");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

bool test_squad_settlement_credential_replay_dedup_across_restart() {
    PartyManager parties;
    make_party(parties, 1);
    const auto dir = make_tmp_dir("restart");

    // Generation one: two credits (no teardown - simulating process death, credentials remain on disk)
    {
        World world;
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        auto table = make_business_table({kLeader, kMemberB, kMemberC});
        wire_business_sink(service, table);
        service.set_credential_dir(dir);

        TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "gen1 launched");
        TEST_ASSERT(service.credit_settlement(1, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "leader credited");
        TEST_ASSERT(service.credit_settlement(1, kMemberB, 20) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "member B credited");
        TEST_ASSERT(exp_of(table, kLeader) == 40, "gen1 leader exp");
        TEST_ASSERT(
            std::filesystem::exists(std::filesystem::path(dir) / "settlement_1.cred"),
            "credential committed at credit time");
    }  // Generation one process dies (no teardown - instance not torn down)

    // Generation two: credentials load and backfill the new ledger - replay rejected, pending credits filled, credential rewritten, terminal cleanup
    {
        World world;
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        auto table = make_business_table({kLeader, kMemberB, kMemberC});
        wire_business_sink(service, table);
        service.set_credential_dir(dir);

        TEST_ASSERT(service.ingest_restored_credentials() == 1, "one credential ingested");
        TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "gen2 launched");

        // Already-credited player replay is rejected (Base exp starts from 0 in the new generation - double credit would add up to 80)
        TEST_ASSERT(service.credit_settlement(1, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::AlreadyApplied,
                    "leader replay refused across restart");
        TEST_ASSERT(service.credit_settlement(1, kMemberB, 20) ==
                        squad_instance::SettlementLedger::ApplyError::AlreadyApplied,
                    "member B replay refused across restart");
        TEST_ASSERT(exp_of(table, kLeader) == 0, "replay credits nothing");
        TEST_ASSERT(exp_of(table, kMemberB) == 0, "replay credits nothing (B)");

        // Uncredited members are filled in normally - the retry path misses nothing
        TEST_ASSERT(service.credit_settlement(1, kMemberC, 30) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "member C credited");
        TEST_ASSERT(exp_of(table, kMemberC) == 30, "C reward lands once");

        // Recovery flags were written back to the credential at launch (another crash in generation two does not lose credited state)
        {
            std::ifstream in(std::filesystem::path(dir) / "settlement_1.cred");
            TEST_ASSERT(in.good(), "credential re-persisted at restore");
            std::stringstream buf;
            buf << in.rdbuf();
            const auto text = buf.str();
            TEST_ASSERT(text.find("100 40") != std::string::npos &&
                            text.find("101 20") != std::string::npos &&
                            text.find("102 30") != std::string::npos,
                        "restored + new marks all present");
        }

        // Terminal teardown: credential reclaimed (settlement generation closed out)
        TEST_ASSERT(service.abort(1), "gen2 torn down");
        TEST_ASSERT(
            !std::filesystem::exists(std::filesystem::path(dir) / "settlement_1.cred"),
            "credential reclaimed at teardown");
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

// D13 settlement recovery record (retain the unique settlement and recovery record until durable confirmation): the unique intent record is keyed by a stable
// settlement ID on disk - pending as soon as the ledger opens, per-player confirmations written with each credit, deleted only after all required confirmations
// complete (done); failure cancellation sets cancelled (no success rewards, partial grants retained with the record
// for follow-up processing). Covers fault injection: lost replies/unconfirmed durability (record stays on disk pending
// retry/reconciliation), process restart (recovery scan sees pending), Base temporarily unreachable (retry backfills
// before done), timeout/dismiss (cancelled, no rewards).

bool test_settlement_record_store_lifecycle() {
    const auto dir = make_tmp_dir("rec");
    squad_instance::SettlementRecordStore store(dir);

    // Create the unique record (pending): intent (settlement ID/roster/terminal state) persisted
    TEST_ASSERT(store.open(5, 1, 7, 500, {kLeader, kMemberB, kMemberC}),
                "record opened");
    {
        std::ifstream in(std::filesystem::path(dir) / "settlement_5.rec");
        TEST_ASSERT(in.good(), "record file committed");
        std::stringstream buf;
        buf << in.rdbuf();
        const auto text = buf.str();
        TEST_ASSERT(text.find("lifecycle pending") != std::string::npos &&
                        text.find("party 1") != std::string::npos &&
                        text.find("instance 500") != std::string::npos,
                    "intent fields persisted");
    }

    // Per-player confirmation (idempotent)
    TEST_ASSERT(store.confirm(5, kLeader, 40), "leader confirmed");
    TEST_ASSERT(store.confirm(5, kLeader, 40), "confirm idempotent");
    {
        auto all = store.load_all();
        TEST_ASSERT(all.size() == 1 && all[0].settlement_id == 5 &&
                        all[0].lifecycle == squad_instance::SettlementLifecycle::Pending &&
                        all[0].members.size() == 3 && all[0].confirmed.size() == 1 &&
                        all[0].confirmed.at(kLeader) == 40,
                    "pending record with one confirmed");
    }

    // open is idempotent: re-entry after a restart load preserves confirmation bits/roster
    TEST_ASSERT(store.open(5, 1, 7, 500, {kOutsider}), "re-open idempotent");
    {
        auto all = store.load_all();
        TEST_ASSERT(all.size() == 1 && all[0].members.size() == 3,
                    "re-open preserves confirmed roster");
    }

    // Cancel (failure path): cancelled, partial grants retained with the record (follow-up processing state)
    TEST_ASSERT(store.cancel(5), "cancelled");
    {
        auto all = store.load_all();
        TEST_ASSERT(all.size() == 1 &&
                        all[0].lifecycle ==
                            squad_instance::SettlementLifecycle::Cancelled &&
                        all[0].confirmed.at(kLeader) == 40,
                    "cancelled keeps granted partial");
    }

    // done does not roll back a cancellation (cancellation is terminal)
    TEST_ASSERT(store.complete(5), "complete on cancelled is no-op");
    {
        auto all = store.load_all();
        TEST_ASSERT(all.size() == 1 &&
                        all[0].lifecycle ==
                            squad_instance::SettlementLifecycle::Cancelled,
                    "done never overrides cancelled");
    }

    // All confirmations -> done and delete the unique record (D13 §2.1: delete only when all required confirmations are in)
    TEST_ASSERT(store.open(6, 2, 7, 501, {kLeader, kMemberB}), "second opened");
    TEST_ASSERT(store.confirm(6, kLeader, 10), "second leader confirmed");
    TEST_ASSERT(store.confirm(6, kMemberB, 20), "second member confirmed");
    TEST_ASSERT(store.complete(6), "complete deletes record");
    TEST_ASSERT(!std::filesystem::exists(std::filesystem::path(dir) / "settlement_6.rec"),
                "record reclaimed when done");
    TEST_ASSERT(!store.confirm(6, kLeader, 10), "confirm without record fails");

    // Dirty lines/unknown keys/missing lifecycle headers are skipped; parseable lines are kept
    {
        std::ofstream garbage(std::filesystem::path(dir) / "settlement_9.rec",
                              std::ios::binary | std::ios::trunc);
        garbage << "lifecycle pending\nparty 9\nworld 7\ninstance 9\nmember 7\nconfirm 7 5\n";
        std::ofstream bad(std::filesystem::path(dir) / "settlement_10.rec",
                          std::ios::binary | std::ios::trunc);
        bad << "lifecycle pending\nblob xyz\n";  // Unknown key = dirty record
        std::ofstream headerless(std::filesystem::path(dir) / "settlement_11.rec",
                                 std::ios::binary | std::ios::trunc);
        headerless << "party 11\nmember 12\n";
    }
    {
        auto all = store.load_all();
        bool has9 = false;
        for (const auto& r : all) has9 = has9 || r.settlement_id == 9;
        TEST_ASSERT(all.size() == 2 && has9, "garbage skipped, parseable kept");
    }

    // Directory cannot be created (occupied by a regular file): false is reported truthfully
    const auto blocker = std::filesystem::path(dir) / "blocker2";
    {
        std::ofstream file(blocker, std::ios::binary | std::ios::trunc);
        file << "x";
    }
    squad_instance::SettlementRecordStore blocked((blocker / "settlements").string());
    TEST_ASSERT(!blocked.open(9, 1, 7, 9, {kLeader}),
                "uncommittable record reports false");
    TEST_ASSERT(blocked.load_all().empty(), "unreadable record store loads empty");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

bool test_squad_settlement_record_pending_kept_on_incomplete_teardown() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    const auto dir = make_tmp_dir("rec_pending");

    std::uint64_t instance_id = 0;
    // Generation one: only 1/3 credited - process dies mid-settlement (no teardown, record stays on disk)
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        auto table = make_business_table({kLeader, kMemberB, kMemberC});
        wire_business_sink(service, table);
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok,
                    "launched with record dir");
        instance_id = service.find_by_party(1)->instance_id;
        TEST_ASSERT(service.credit_settlement(1, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "leader credited");
        TEST_ASSERT(service.settlement_record_state(instance_id) ==
                        squad_instance::SettlementLifecycle::Pending,
            "pending record exists mid-settlement");
        // Scope exit = process death (no teardown)
    }

    // Generation two: recovery scan sees pending (no durable confirmations - unique record retained for retry/reconciliation)
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        auto table = make_business_table({kLeader, kMemberB, kMemberC});
        wire_business_sink(service, table);
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.ingest_restored_settlement_records() == 1,
                    "one pending record ingested");
        TEST_ASSERT(service.settlement_record_state(instance_id) ==
                        squad_instance::SettlementLifecycle::Pending,
            "pending record survives restart");
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

bool test_squad_settlement_record_complete_and_cancel_lifecycle() {
    PartyManager parties;
    World world;
    make_party(parties, 2);
    make_party(parties, 3);
    const auto dir = make_tmp_dir("rec_life");

    // Success path: all confirmations -> done -> unique record deleted (deleting first = permanently lost rewards with no way to trace)
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        auto table = make_business_table({kLeader, kMemberB, kMemberC});
        wire_business_sink(service, table);
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.launch(basic_request(2)).error == LaunchError::Ok,
                    "complete-line launched");
        const auto instance_id = service.find_by_party(2)->instance_id;
        TEST_ASSERT(service.credit_settlement(2, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "leader credited");
        TEST_ASSERT(service.settlement_record_state(instance_id) ==
                        squad_instance::SettlementLifecycle::Pending,
            "still pending until fully confirmed");
        TEST_ASSERT(service.credit_settlement(2, kMemberB, 20) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "member B credited");
        TEST_ASSERT(service.credit_settlement(2, kMemberC, 30) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
            "member C credited");
        TEST_ASSERT(!service.settlement_record_state(instance_id).has_value(),
            "record reclaimed when fully confirmed");
        TEST_ASSERT(!std::filesystem::exists(
                        std::filesystem::path(dir) /
                        ("settlement_" + std::to_string(instance_id) + ".rec")),
            "record file gone on done");
    }

    // Failure path (policy teardown): cancellation sets cancelled, no success rewards, partial grants retained
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        auto table = make_business_table({kLeader, kMemberB, kMemberC});
        wire_business_sink(service, table);
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.launch(basic_request(3)).error == LaunchError::Ok,
                    "cancel-line launched");
        const auto instance_id = service.find_by_party(3)->instance_id;
        TEST_ASSERT(service.credit_settlement(3, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
            "leader credited before cancel");
        TEST_ASSERT(service.abort(3), "cancelled at teardown");
        TEST_ASSERT(service.settlement_record_state(instance_id) ==
                        squad_instance::SettlementLifecycle::Cancelled,
            "cancelled record retained after failure line");
        {
            squad_instance::SettlementRecordStore probe(dir);
            for (const auto& r : probe.load_all()) {
                if (r.settlement_id == instance_id) {
                    TEST_ASSERT(r.lifecycle ==
                                    squad_instance::SettlementLifecycle::Cancelled &&
                                r.confirmed.count(kLeader) == 1,
                        "cancelled keeps granted partial for follow-up");
                }
            }
            TEST_ASSERT(probe.load_all().size() == 1,
                        "cancelled record is the only one on disk");
        }
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

bool test_squad_settlement_record_base_unreachable_retries() {
    PartyManager parties;
    World world;
    make_party(parties, 4);
    const auto dir = make_tmp_dir("rec_unreach");

    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);
    table.missing = {kMemberB, kMemberC};  // Base temporarily unreachable: members B/C credits pending
    service.set_settlement_record_dir(dir);

    TEST_ASSERT(service.launch(basic_request(4)).error == LaunchError::Ok,
                "base-unreachable launched");
    const auto instance_id = service.find_by_party(4)->instance_id;

    TEST_ASSERT(service.credit_settlement(4, kLeader, 40) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
        "leader reachable credited");
    TEST_ASSERT(service.credit_settlement(4, kMemberB, 20) ==
                    squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
        "member B held (Base unreachable)");
    TEST_ASSERT(service.settlement_record_state(instance_id) ==
                    squad_instance::SettlementLifecycle::Pending,
        "record stays pending while members held");

    // Base recovers: retry backfills -> all confirmations -> done (record deleted)
    table.missing.clear();
    TEST_ASSERT(service.retry_settlement(4) == 1, "one member re-credited");
    TEST_ASSERT(service.credit_settlement(4, kMemberC, 30) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
        "member C credited after recovery");
    TEST_ASSERT(!service.settlement_record_state(instance_id).has_value(),
        "record reclaimed after full re-drive");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

bool test_squad_settlement_record_redrive_after_restart() {
    PartyManager parties;
    World world;
    make_party(parties, 5);
    const auto dir = make_tmp_dir("rec_redrive");
    std::uint64_t instance_id = 0;
    // Base long-term state persists across service instances (a process restart restarts only the cell service, not Base) -
    // the same table spans both generations; redriving only fills unconfirmed members and does not resend to confirmed ones.
    auto table = make_business_table({kLeader, kMemberB, kMemberC});

    // Generation one: all three scores adjudicated (intent recorded), but B/C were not admitted on the business side (pending) -
    // the process dies before settlement closes out, leaving the record on disk (intent 3, confirmed 1).
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        wire_business_sink(service, table);
        table.missing = {kMemberB, kMemberC};
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.launch(basic_request(5)).error == LaunchError::Ok,
                    "launched");
        instance_id = service.find_by_party(5)->instance_id;
        TEST_ASSERT(service.credit_settlement(5, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "leader credited");
        TEST_ASSERT(service.credit_settlement(5, kMemberB, 20) ==
                        squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                    "member B held");
        TEST_ASSERT(service.credit_settlement(5, kMemberC, 30) ==
                        squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                    "member C held");
        // Intent recorded (scores fixed) but only one confirmation - unconfirmed members' intents are already in the record.
        {
            squad_instance::SettlementRecordStore probe(dir);
            for (const auto& r : probe.load_all()) {
                if (r.settlement_id == instance_id) {
                    TEST_ASSERT(r.intent.size() == 3 && r.confirmed.size() == 1,
                                "intent recorded for all, confirmed only leader");
                }
            }
        }
    }

    // Generation two (Base recovered): recovery scan redrives automatically - B/C scores are fixed (intent),
    // resend 958 with the same settlement ID -> confirmations filled -> all required confirmations complete -> unique record deleted.
    // leader already confirmed and is not resent (no double credit); B/C are admitted for the first time (redrive sends them their credits).
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        wire_business_sink(service, table);
        table.missing.clear();
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.ingest_restored_settlement_records() == 1,
                    "one pending re-driven");
        TEST_ASSERT(!service.settlement_record_state(instance_id).has_value(),
                    "record reclaimed after redrive");
        TEST_ASSERT(exp_of(table, kLeader) == 40 && exp_of(table, kMemberB) == 20 &&
                        exp_of(table, kMemberC) == 30,
                    "redrive credits all, no double");
        TEST_ASSERT(table.submits[kLeader] == 1 &&
                        table.submits[kMemberB] == 1 && table.submits[kMemberC] == 1,
                    "leader not re-submitted, B/C submitted once each");
        TEST_ASSERT(table.duplicates[kMemberB] == 0 && table.duplicates[kMemberC] == 0,
                    "redrive is first accept for held members");
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

bool test_squad_settlement_record_redrive_base_still_unreachable() {
    PartyManager parties;
    World world;
    make_party(parties, 6);
    const auto dir = make_tmp_dir("rec_redrive_down");
    std::uint64_t instance_id = 0;
    // Base long-term state persists across service instances (same table throughout).
    auto table = make_business_table({kLeader, kMemberB, kMemberC});

    // Generation one: leader confirmed, B/C scores fixed but not admitted on the business side (pending).
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        wire_business_sink(service, table);
        table.missing = {kMemberB, kMemberC};
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.launch(basic_request(6)).error == LaunchError::Ok,
                    "launched");
        instance_id = service.find_by_party(6)->instance_id;
        TEST_ASSERT(service.credit_settlement(6, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "leader credited");
        TEST_ASSERT(service.credit_settlement(6, kMemberB, 20) ==
                        squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                    "member B held");
        TEST_ASSERT(service.credit_settlement(6, kMemberC, 30) ==
                        squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                    "member C held");
    }

    // Generation two: Base still temporarily unreachable - redrive leaves credits pending (intent known, confirmation missing),
    // record stays pending and is not deleted (no lost rewards due to temporary unreachability); a later scan (Base recovered) fills and deletes it.
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        wire_business_sink(service, table);
        table.missing = {kMemberB, kMemberC};
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.ingest_restored_settlement_records() == 1,
                    "pending kept while base unreachable");
        TEST_ASSERT(service.settlement_record_state(instance_id) ==
                        squad_instance::SettlementLifecycle::Pending,
                    "record retained while base unreachable");
        {
            squad_instance::SettlementRecordStore probe(dir);
            for (const auto& r : probe.load_all()) {
                if (r.settlement_id == instance_id) {
                    TEST_ASSERT(r.confirmed.size() == 1,
                                "only leader confirmed while base down");
                }
            }
        }
        TEST_ASSERT(exp_of(table, kLeader) == 40 &&
                        exp_of(table, kMemberB) == 0 && exp_of(table, kMemberC) == 0,
                    "leader credit persists, held credits not delivered while down");

        // Base recovers -> another recovery scan backfills automatically -> all confirmations -> record deleted
        table.missing.clear();
        TEST_ASSERT(service.ingest_restored_settlement_records() == 1,
                    "second scan re-drives");
        TEST_ASSERT(!service.settlement_record_state(instance_id).has_value(),
                    "record reclaimed once base recovers");
        TEST_ASSERT(exp_of(table, kMemberB) == 20 && exp_of(table, kMemberC) == 30,
                    "held credits delivered after recovery");
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

// D13 #1 retry pacing (the **pacing** aspect of automatic pending redrive): Base is unreachable at the startup scan,
// so pending credits are filled according to pacing without relying on a restart - pacing gate (no rescan within the interval) plus Base link
// gate (no scan and no pacing advance while down, an immediate rescan on the first tick after recovery) plus off switch (interval 0 = startup scan
// only). The redrive itself (intent resend/no double credit) is covered by the previous two tests - this test only
// checks the gating semantics of maybe_redrive_pending.
bool test_squad_settlement_redrive_cadence() {
    PartyManager parties;
    World world;
    make_party(parties, 7);
    const auto dir = make_tmp_dir("rec_cadence");
    std::uint64_t instance_id = 0;
    // Base long-term state persists across service instances (same table throughout).
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    // Pacing baseline: take a real now (far from the epoch) and offset synthetic times to advance pacing.
    const auto t0 = std::chrono::steady_clock::now();

    // Generation one: leader confirmed, B/C scores fixed but not admitted on the business side (pending) - pending record.
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        wire_business_sink(service, table);
        table.missing = {kMemberB, kMemberC};
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.launch(basic_request(7)).error == LaunchError::Ok,
                    "launched");
        instance_id = service.find_by_party(7)->instance_id;
        TEST_ASSERT(service.credit_settlement(7, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "leader credited");
        TEST_ASSERT(service.credit_settlement(7, kMemberB, 20) ==
                        squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                    "member B held");
        TEST_ASSERT(service.credit_settlement(7, kMemberC, 30) ==
                        squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                    "member C held");
    }

    // Generation two (Base recovered, business seam in place): maybe_redrive_pending gating semantics.
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        wire_business_sink(service, table);
        table.missing.clear();
        service.set_settlement_record_dir(dir);

        // Link down: skip without advancing pacing (no tick drag) - credits stay pending, B/C not resent.
        TEST_ASSERT(service.maybe_redrive_pending(
                        std::chrono::seconds(30), t0, false) == 0,
                    "link down skips redrive");
        TEST_ASSERT(service.settlement_record_state(instance_id) ==
                        squad_instance::SettlementLifecycle::Pending,
                    "record retained while link down");
        TEST_ASSERT(table.submits[kLeader] == 1 && table.submits[kMemberB] == 0 &&
                        table.submits[kMemberC] == 0,
                    "no resubmit while link down");

        // Link recovers: last_redrive_ was not advanced (nullopt = first tick can scan) -> immediate rescan
        // redrive - B/C scores fixed, resend with the same settlement ID -> all confirmations -> record deleted.
        TEST_ASSERT(service.maybe_redrive_pending(
                        std::chrono::seconds(30), t0, true) == 1,
                    "link recovery redrives immediately");
        TEST_ASSERT(!service.settlement_record_state(instance_id).has_value(),
                    "record reclaimed after cadence redrive");
        TEST_ASSERT(exp_of(table, kLeader) == 40 && exp_of(table, kMemberB) == 20 &&
                        exp_of(table, kMemberC) == 30,
                    "cadence redrive credits all, no double");
        TEST_ASSERT(table.submits[kLeader] == 1 && table.submits[kMemberB] == 1 &&
                        table.submits[kMemberC] == 1,
                    "leader not re-submitted, B/C submitted once each");

        // Pacing gate: another call within the interval does not scan (returns 0 even when there is nothing to do).
        TEST_ASSERT(service.maybe_redrive_pending(
                        std::chrono::seconds(30), t0 + std::chrono::seconds(10),
                        true) == 0,
                    "within interval no rescan");
        // Off (interval 0): only one startup scan, no further redrives.
        TEST_ASSERT(service.maybe_redrive_pending(
                        std::chrono::milliseconds(0),
                        t0 + std::chrono::seconds(20), true) == 0,
                    "zero interval disables periodic redrive");
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

bool test_squad_settlement_credential_failure_holds_ledger() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    const auto dir = make_tmp_dir("blocked");
    // Credential surface sits under a regular file - the directory cannot be created = every commit fails
    const auto blocker = std::filesystem::path(dir) / "blocker";
    {
        std::ofstream file(blocker, std::ios::binary | std::ios::trunc);
        file << "x";
    }
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);
    service.set_credential_dir((blocker / "settlements").string());

    TEST_ASSERT(service.launch(basic_request(1)).error == LaunchError::Ok, "launched");

    // Credential not durably committed = no pending credit (never credit without a credential)
    TEST_ASSERT(service.credit_settlement(1, kLeader, 40) ==
                    squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                "uncommittable credential holds the credit");
    TEST_ASSERT(exp_of(table, kLeader) == 0, "no exp without committed credential");
    TEST_ASSERT(service.retry_settlement(1) == 0,
                "retry also held while credential face is down");

    auto snap = service.settlement(1);
    TEST_ASSERT(snap.has_value() && snap->pending == 1 && snap->applied == 0,
                "held entry visible as pending");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}


bool test_squad_hooks_close_on_release() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    int closing_calls = 0;
    std::uint64_t closing_instance = 0;
    service.set_instance_closing([&](std::uint64_t instance_id) {
        ++closing_calls;
        closing_instance = instance_id;
    });

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");
    for (const auto member : std::vector<std::uint64_t>{kLeader, kMemberB, kMemberC}) {
        TEST_ASSERT(service.enter(1, member) == SquadInstanceService::EnterError::Ok,
                    "roster enters");
    }
    TEST_ASSERT(service.start_gameplay(1, kLeader) == SquadInstanceService::EnterError::Ok,
                "gameplay started");
    TEST_ASSERT(closing_calls == 0, "no closing while running");

    auto* instance = world.find_instance(launch.instance_id);
    // Destruction allowed only after players leave (P2 reclamation constraint)
    for (const auto member : std::vector<std::uint64_t>{kLeader, kMemberB, kMemberC}) {
        TEST_ASSERT(instance->leave(apollo::game::core::PlayerId{member}), "member leaves");
    }
    TEST_ASSERT(instance->cancel() && instance->settle() && instance->drain() &&
                    instance->destroy(),
                "reaches terminal state");
    TEST_ASSERT(service.release(launch.instance_id), "released");
    TEST_ASSERT(closing_calls == 1 && closing_instance == launch.instance_id,
                "closing hook fired once before reclaim");
    return true;
}

// Multiple instances in one World isolated during gameplay (P2-8): two instances Running concurrently - monster ids never collide across the global sequence,
// kill progress/gameplay clocks do not bleed across scenes, one-sided settlement teardown release does not disturb the neighbor, and ledgers are isolated per instance.
bool test_squad_concurrent_instances_gameplay_isolation() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    make_party(parties, 2, 200, 201, 202);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);

    const auto a = service.launch(basic_request(1));
    const auto b = service.launch(basic_request(2, 200));
    TEST_ASSERT(a.error == LaunchError::Ok && b.error == LaunchError::Ok, "both launched");
    TEST_ASSERT(a.world_id == 1 && b.world_id == 1 && a.instance_id != b.instance_id,
                "two instances on one world");
    TEST_ASSERT(a.scene_id != b.scene_id, "distinct temp scenes");

    // Both instances advance to Running (entry sequences follow each party's own roster)
    const auto run_to_running = [&](std::uint64_t party_id, std::uint64_t leader,
                                    std::uint64_t m1, std::uint64_t m2) {
        for (const auto member : std::vector<std::uint64_t>{leader, m1, m2}) {
            if (service.enter(party_id, member) != SquadInstanceService::EnterError::Ok)
                return false;
        }
        return service.start_gameplay(party_id, leader) ==
               SquadInstanceService::EnterError::Ok;
    };
    TEST_ASSERT(run_to_running(1, kLeader, kMemberB, kMemberC), "party 1 Running");
    TEST_ASSERT(run_to_running(2, 200, 201, 202), "party 2 Running");

    squad_instance::GameplayGoal goal;
    goal.monsters_to_defeat = 2;
    TEST_ASSERT(service.set_goal(1, goal) == SquadInstanceService::GameplayError::Ok,
                "goal A set");
    TEST_ASSERT(service.set_goal(2, goal) == SquadInstanceService::GameplayError::Ok,
                "goal B set");
    TEST_ASSERT(service.spawn_wave(1, 2) == SquadInstanceService::GameplayError::Ok,
                "wave A");
    TEST_ASSERT(service.spawn_wave(2, 2) == SquadInstanceService::GameplayError::Ok,
                "wave B");

    // Monster ids come from a global sequence: live monster sets of the two instances are disjoint
    const auto progress_a = service.gameplay(1);
    const auto progress_b = service.gameplay(2);
    TEST_ASSERT(progress_a && progress_b && progress_a->monsters_alive.size() == 2 &&
                    progress_b->monsters_alive.size() == 2,
                "both waves live");
    const std::set<std::uint64_t> ids_a(progress_a->monsters_alive.begin(),
                                        progress_a->monsters_alive.end());
    const std::set<std::uint64_t> ids_b(progress_b->monsters_alive.begin(),
                                        progress_b->monsters_alive.end());
    TEST_ASSERT(ids_a.size() == 2 && ids_b.size() == 2, "no duplicate ids within a wave");
    for (const auto id : ids_a) {
        TEST_ASSERT(ids_b.count(id) == 0, "monster ids disjoint across instances");
    }

    // Interleaved reports: one kill in A, two in B - progress goes only to each own ledger
    const auto first_b = *ids_b.begin();
    const auto second_b = *std::next(ids_b.begin());
    TEST_ASSERT(service.report_monster_defeated(1, *ids_a.begin(), kLeader) ==
                    SquadInstanceService::GameplayError::Ok,
                "kill in A");
    TEST_ASSERT(service.report_monster_defeated(2, first_b, 200) ==
                    SquadInstanceService::GameplayError::Ok,
                "kill 1 in B");
    TEST_ASSERT(service.report_monster_defeated(2, second_b, 200) ==
                    SquadInstanceService::GameplayError::Ok,
                "kill 2 in B");
    auto now_a = service.gameplay(1);
    auto now_b = service.gameplay(2);
    TEST_ASSERT(now_a->monsters_defeated == 1 && now_a->monsters_alive.size() == 1,
                "A progress isolated");
    TEST_ASSERT(now_b->monsters_defeated == 2 && now_b->monsters_alive.empty(),
                "B progress isolated");

    // B meets its quota and settles on a tick and tears down; A is unaffected throughout
    TEST_ASSERT(service.advance_tick(2, 1) == SquadInstanceService::GameplayError::Ok,
                "B tick settles");
    const auto* binding_b = service.find_by_party(2);
    TEST_ASSERT(binding_b && world.find_instance(binding_b->instance_id)->state() ==
                                 apollo::game::world::Instance::State::Finishing,
                "B entering settlement");
    TEST_ASSERT(service.dismiss(2), "B dismissed");
    TEST_ASSERT(service.find_by_party(2) == nullptr, "B binding gone");
    TEST_ASSERT(!service.settlement(2).has_value(), "B ledger cleared");

    TEST_ASSERT(service.find_by_party(1) != nullptr, "A binding survives B teardown");
    now_a = service.gameplay(1);
    TEST_ASSERT(now_a && now_a->goal_set && now_a->monsters_defeated == 1 &&
                    now_a->monsters_alive.size() == 1,
                "A gameplay untouched");
    auto* scene_a = world.find_scene(service.find_by_party(1)->scene_id);
    TEST_ASSERT(scene_a != nullptr && scene_a->get_entity_count() == 1,
                "A monster still live in its scene");

    // A closes out: final kill settles on a tick and tears down, capacity and bindings fully returned
    TEST_ASSERT(service.report_monster_defeated(1, *now_a->monsters_alive.begin(),
                                                kLeader) ==
                    SquadInstanceService::GameplayError::Ok,
                "A final kill");
    TEST_ASSERT(service.advance_tick(1, 1) == SquadInstanceService::GameplayError::Ok,
                "A tick settles");
    TEST_ASSERT(service.dismiss(1), "A dismissed");
    TEST_ASSERT(service.active_count() == 0 && service.used_capacity(1) == 0,
                "both reclaimed, capacity returned");
    return true;
}

// Multi-World allocation routing (P2-8): when local is full and overflow goes remote, take the first free slot in ascending world_id order
//(independent of registration order); each World accounts for capacity separately, reclaimed slots can be reused; reject when all are full.
bool test_squad_multi_world_allocation_order() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    make_party(parties, 2, 200, 201, 202);
    make_party(parties, 3, 300, 301, 302);
    make_party(parties, 4, 400, 401, 402);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 1);
    service.register_world(3, 1);  // Register the higher-id world later
    service.register_world(2, 1);  // Register the lower-id world later - ascending adjudication is independent of registration order

    std::map<std::uint32_t, LaunchRequest> remote_calls;
    service.set_remote_spawner(
        [&remote_calls](std::uint32_t world_id, const LaunchRequest& request) {
            remote_calls[world_id] = request;
            return std::make_pair(9000 + world_id, 8000 + world_id);
        });

    const auto first = service.launch(basic_request(1));
    TEST_ASSERT(first.error == LaunchError::Ok && first.world_id == 1,
                "local capacity taken first");
    const auto second = service.launch(basic_request(2, 200));
    TEST_ASSERT(second.error == LaunchError::Ok && second.world_id == 2,
                "overflow picks lowest remote id");
    const auto third = service.launch(basic_request(3, 300));
    TEST_ASSERT(third.error == LaunchError::Ok && third.world_id == 3,
                "next overflow takes next world");
    TEST_ASSERT(remote_calls.size() == 2 && remote_calls.count(2) && remote_calls.count(3),
                "remote spawner invoked once per remote pick");
    TEST_ASSERT(second.instance_id == 9002 && third.scene_id == 8003,
                "remote ids propagated per world");
    TEST_ASSERT(service.used_capacity(1) == 1 && service.used_capacity(2) == 1 &&
                    service.used_capacity(3) == 1,
                "capacity accounted per world");

    const auto exhausted = service.launch(basic_request(4, 400));
    TEST_ASSERT(exhausted.error == LaunchError::NoWorldCapacity, "all full refused");

    // Reclaimed local slot is reused on the recycle path: local-first adjudication does not drift (the remote binding reclamation surface follows
    // cross-process entries; abort/dismiss only serve the local World)
    TEST_ASSERT(service.abort(1), "party 1 aborted");
    TEST_ASSERT(service.used_capacity(1) == 0, "local slot returned");
    const auto re_picked = service.launch(basic_request(4, 400));
    TEST_ASSERT(re_picked.error == LaunchError::Ok && re_picked.world_id == 1,
                "local slot reused ahead of remotes");
    return true;
}

// D03 "one Instance has only one settlement committer": a remote World holds the instance binding but has no local
// instance; all three write surfaces (explicit reward, backfill, recovery backfill) must reject (NotLocal guard), while the owning
// World credits via the same paths normally; the settlement snapshot is unchanged after any non-owning write attempt (a second committer
// cannot create double credits through the shared party ledger).
bool test_squad_settlement_single_owner_world() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    // This process = World 2; the instance is hosted by World 1 (remote spawner supplies instance/scene
    // ids) - binding.world_id = 1, so this process has a ledger but no local instance.
    SquadInstanceService service(parties, &world, /*local_world_id=*/2);
    // Only remote World 1 is registered: local World 2 has no capacity registration, so pick_world does not take the local-first path.
    service.register_world(1, 4);
    service.set_remote_spawner([](std::uint32_t, const LaunchRequest&) {
        return std::make_pair(9100, 8100);
    });
    auto table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(service, table);

    const auto result = service.launch(basic_request(1));
    TEST_ASSERT(result.error == LaunchError::Ok && result.world_id == 1,
                "remote-owned instance launched");
    const auto* binding = service.find_by_party(1);
    TEST_ASSERT(binding != nullptr && binding->world_id == 1,
                "binding records owning world 1");

    // Remote World holds the binding but this process has no local settlement ledger - no write attempt may change it.
    TEST_ASSERT(!service.settlement(1).has_value(), "no settlement opened at launch");

    TEST_ASSERT(service.credit_settlement(1, kLeader, 40) ==
                    squad_instance::SettlementLedger::ApplyError::UnknownPlayer,
                "non-owner world credit rejected");
    TEST_ASSERT(service.retry_settlement(1) == 0,
                "non-owner world retry rejected");
    service.restore_settlement(1, {kLeader});
    TEST_ASSERT(table.credited[kLeader] == 0,
                "non-owner world wrote nothing to business sink");
    TEST_ASSERT(!service.settlement(1).has_value(),
                "non-owner world did not open/settle a ledger");

    // The owning side accepts the same paths normally (standalone host: binding.world_id=1 with the local instance present)
    PartyManager owner_parties;
    World owner_world;
    make_party(owner_parties, 1);
    SquadInstanceService owner(owner_parties, &owner_world, /*local_world_id=*/1);
    owner.register_world(1, 4);
    auto owner_table = make_business_table({kLeader, kMemberB, kMemberC});
    wire_business_sink(owner, owner_table);
    TEST_ASSERT(owner.launch(basic_request(1)).error == LaunchError::Ok,
                "owner launched locally");
    TEST_ASSERT(owner.credit_settlement(1, kLeader, 40) ==
                    squad_instance::SettlementLedger::ApplyError::Ok,
                "owner world credit path still works");
    TEST_ASSERT(exp_of(owner_table, kLeader) == 40, "owner credit landed once");
    TEST_ASSERT(owner.retry_settlement(1) == 0,
                "owner retry has nothing pending after settled credit");
    return true;
}

//------------------------------------------------------------------------------
// D11 entry admission credentials (expiring, single-use; four negative cases: expired/wrong instance/reuse/eligibility change)
//------------------------------------------------------------------------------

// Roster digest is stable and order-independent: the same set is equivalent, any roster change changes the digest (eligibility-change criterion).
bool test_admission_roster_hash_stability() {
    using squad_instance::roster_hash_of;
    TEST_ASSERT(roster_hash_of({100, 101, 102}) == roster_hash_of({102, 100, 101}),
                "hash order independent");
    TEST_ASSERT(roster_hash_of({100, 101, 102}) != roster_hash_of({100, 101, 103}),
                "roster change changes hash");
    TEST_ASSERT(roster_hash_of({}) != roster_hash_of({1}), "empty vs one differs");
    return true;
}

// Credential single-use semantics: verify does not consume, a replay after consume is a reuse; identity binding rejects the wrong player.
bool test_admission_face_issue_verify_consume() {
    using squad_instance::AdmissionCredentialFace;
    using squad_instance::AdmissionReject;
    using squad_instance::AdmissionCredential;
    AdmissionCredentialFace face;
    face.set_issuer("cell:7", 0);
    const auto ids = face.issue_for(/*squad_id=*/1, /*instance_id=*/9001,
                                    /*cell_id=*/7, {100, 101, 102});
    TEST_ASSERT(ids.size() == 3, "one credential per member");
    TEST_ASSERT(face.size() == 3, "table size");
    const auto* first = face.find(ids[0]);
    TEST_ASSERT(first != nullptr && first->player_id == 100 && first->squad_id == 1 &&
                    first->target_instance == 9001 && first->target_cell == 7 &&
                    first->issuer == "cell:7" && !first->consumed,
                "credential fields bound at issue");

    const auto roster = std::vector<std::uint64_t>{100, 101, 102};
    const auto [ok, matched] = face.verify(1, 9001, 100, roster);
    TEST_ASSERT(ok == AdmissionReject::Ok && matched == ids[0], "verify passes");
    face.consume(matched);
    // Reuse: any reused credential is rejected after consumption (auto and explicit presentation behave the same)
    const auto [dup, dup_id] = face.verify(1, 9001, 100, roster);
    TEST_ASSERT(dup == AdmissionReject::AlreadyConsumed && dup_id == matched,
                "consumed credential replay rejected");
    const auto [auto_dup, _] = face.verify(1, 9001, 100, roster);
    TEST_ASSERT(auto_dup == AdmissionReject::AlreadyConsumed,
                "auto path sees consumed too");
    // Identity binding: explicit presentation of someone else's unconsumed credential is a target mismatch (ids[0] is already consumed and would first be judged
    // as reuse, so ids[1] is used)
    const auto [wrong_player, _2] = face.verify(1, 9001, 999, roster, ids[1]);
    TEST_ASSERT(wrong_player == AdmissionReject::NotTarget, "foreign player rejected");
    // Unknown credential id
    const auto [unknown, _3] = face.verify(1, 9001, 100, roster, 4242);
    TEST_ASSERT(unknown == AdmissionReject::NoCredential, "unknown credential rejected");
    return true;
}

// Expiry and wrong instance: expired credentials are rejected without burning them; a wrong target instance is rejected (tested via direct explicit presentation).
bool test_admission_face_expiry_and_not_target() {
    using squad_instance::AdmissionCredentialFace;
    using squad_instance::AdmissionReject;
    using squad_instance::AdmissionCredential;
    AdmissionCredentialFace face;
    face.set_issuer("cell:7", /*ttl_ms=*/1000);
    std::uint64_t now = 1000;
    face.set_clock([&now] { return now; });
    const auto ids = face.issue_for(1, 9001, 7, {100, 101});
    const auto roster = std::vector<std::uint64_t>{100, 101};
    const auto [fresh, _] = face.verify(1, 9001, 100, roster);
    TEST_ASSERT(fresh == AdmissionReject::Ok, "fresh credential accepted");
    // Expired: entry is rejected (not consumed - expiry does not spend the single-use right)
    now = 2500;
    const auto [expired, expired_id] = face.verify(1, 9001, 100, roster);
    TEST_ASSERT(expired == AdmissionReject::Expired && expired_id == ids[0],
                "expired credential rejected");
    // Wrong instance: explicitly present a credential from another instance (target mismatch)
    const auto [not_target, _2] = face.verify(1, 9001, 100, roster, /*presented=*/99999);
    TEST_ASSERT(not_target == AdmissionReject::NoCredential,
                "unknown presented id treated as missing");
    const auto other_ids = face.issue_for(1, 9002, 7, {100, 101});
    const auto [wrong_instance, _3] = face.verify(1, 9001, 100, roster, other_ids[0]);
    TEST_ASSERT(wrong_instance == AdmissionReject::NotTarget, "wrong instance rejected");
    return true;
}

// Credentials reclaimed with the instance terminal state: drop_instance clears all credentials for that instance, other instances unaffected.
bool test_admission_face_drop_instance() {
    using squad_instance::AdmissionCredentialFace;
    AdmissionCredentialFace face;
    face.set_issuer("cell:7", 0);
    (void)face.issue_for(1, 9001, 7, {100, 101});
    (void)face.issue_for(2, 9002, 7, {102});
    TEST_ASSERT(face.size() == 3, "two instances issued");
    TEST_ASSERT(face.drop_instance(9001) == 2, "dropped by instance");
    TEST_ASSERT(face.size() == 1, "only other instance remains");
    face.clear();
    TEST_ASSERT(face.size() == 0, "clear empties table");
    return true;
}

// Service-level happy path: admission issues a credential -> credential consumed for entry -> all members in and gameplay starts; re-entry counts as reuse.
bool test_admission_service_positive_flow() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.enable_admission_credentials("cell:1", 0);  // No expiry
    TEST_ASSERT(service.admission_face() != nullptr, "face assembled");
    TEST_ASSERT(service.admission_face()->size() == 0, "no credentials before launch");

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");
    TEST_ASSERT(service.admission_face()->size() == 3,
                "three members issued at acceptance");

    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::Ok,
                "leader enters under credential");
    // Reuse: after consumption, re-entry is rejected by the credential surface ahead of the instance Duplicate check
    TEST_ASSERT(service.enter(1, kLeader) ==
                    SquadInstanceService::EnterError::CredentialConsumed,
                "replay of consumed credential rejected");
    TEST_ASSERT(service.enter(1, kMemberB) == SquadInstanceService::EnterError::Ok,
                "member B enters under own credential");
    TEST_ASSERT(service.enter(1, kMemberC) == SquadInstanceService::EnterError::Ok,
                "member C enters under own credential");
    TEST_ASSERT(service.start_gameplay(1, kLeader) ==
                    SquadInstanceService::EnterError::Ok,
                "all entered, gameplay starts");
    TEST_ASSERT(service.start_gameplay(1, kLeader) ==
                    SquadInstanceService::EnterError::StateRejected,
                "second start rejected");
    return true;
}

// Service-level expiry: entry after the deadline is rejected (expiry semantics).
bool test_admission_service_expired_reject() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.enable_admission_credentials("cell:1", /*ttl_ms=*/1000);
    std::uint64_t now = 1000;
    service.admission_face()->set_clock([&now] { return now; });

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");
    now = 9999;  // Past the validity period
    TEST_ASSERT(service.enter(1, kLeader) ==
                    SquadInstanceService::EnterError::CredentialExpired,
                "expired credential rejected at admission");
    return true;
}

// Service-level eligibility change: roster changes after admission make member entry fail the roster check; a newcomer is still not a snapshot member.
bool test_admission_service_roster_changed_reject() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.enable_admission_credentials("cell:1", 0);

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");

    // Join the party after the admission snapshot: eligibility change (roster snapshot no longer matches admission time)
    auto* party = parties.find(1);
    TEST_ASSERT(party != nullptr, "party exists");
    TEST_ASSERT(party->add_member(kOutsider), "outsider joins after launch");
    TEST_ASSERT(service.enter(1, kLeader) ==
                    SquadInstanceService::EnterError::CredentialRosterChanged,
                "member entry rejected on roster change");
    // Newcomer: not an admission snapshot member, rejected by the roster check at the entry gate
    TEST_ASSERT(service.enter(1, kOutsider) ==
                    SquadInstanceService::EnterError::NotRoster,
                "joiner never in snapshot");
    return true;
}

// Service-level departure re-arming: leave restores the member's single-use right for that instance credential (credential surface).
// At the instance layer, the re-entry window has a separate battle participant latch (leaving during Waiting and re-entering is judged
// Duplicate) - that gap is unrelated to the credential surface and is handled in the instance-layer re-entry batch; this pins down
// the current two-layer split so nobody later misattributes instance-layer behavior to the credential surface.
bool test_admission_service_leave_rearms_reentry() {
    using squad_instance::AdmissionReject;
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.enable_admission_credentials("cell:1", 0);

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::Ok,
                "first entry consumed credential");
    const std::vector<std::uint64_t> roster{kLeader, kMemberB, kMemberC};
    auto* face = service.admission_face();
    const auto [inside, _] =
        face->verify(1, launch.instance_id, kLeader, roster);
    TEST_ASSERT(inside == AdmissionReject::AlreadyConsumed,
                "credential consumed while inside");
    TEST_ASSERT(service.leave(1, kLeader) ==
                    squad_instance::SquadInstanceService::LeaveError::Ok,
                "left");
    const auto [rearmed, _2] =
        face->verify(1, launch.instance_id, kLeader, roster);
    TEST_ASSERT(rearmed == AdmissionReject::Ok,
                "leave rearms the single-use admission right");
    // Current instance-layer behavior: leaving during Waiting and re-entering is judged Duplicate by the battle participant latch.
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::Duplicate,
                "instance-layer re-entry latch unchanged");
    return true;
}

// Service-level default off: no credential surface wired = legacy contract (zero regression; test-stub compatibility surface).
bool test_admission_service_default_off() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    TEST_ASSERT(service.admission_face() == nullptr, "face absent by default");
    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched without credential face");
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::Ok,
                "entry carries no credential check");
    return true;
}

// Service-level terminal reclamation: credentials are reclaimed with the binding once the instance reaches a terminal state (settlement-generation contract).
bool test_admission_service_drop_on_release() {
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.enable_admission_credentials("cell:1", 0);

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched");
    TEST_ASSERT(service.admission_face()->size() == 3, "issued");
    TEST_ASSERT(service.abort(1), "aborted");
    TEST_ASSERT(service.admission_face()->size() == 0, "credentials dropped on teardown");
    return true;
}


// D13 manual repair surface (members with unadjudicated scores): admitted members in a pending record whose scores are unset (no intent) are not
// driven automatically (rewards cannot be guessed) and are not observable - this test covers the closed loop of "name and expose the members awaiting
// adjudication -> manually adjudicate and fill scores -> existing automatic redrive takes over resending", and pins the adjudication boundaries (terminal
// records cannot be adjudicated, non-roster players rejected, confirmed players not overwritten, no record rejected).
bool test_squad_settlement_manual_repair_surface() {
    PartyManager parties;
    World world;
    make_party(parties, 7);
    const auto dir = make_tmp_dir("rec_repair");
    std::uint64_t instance_id = 0;
    auto table = make_business_table({kLeader, kMemberB, kMemberC});

    // Generation one: leader score adjudicated and confirmed; B/C scores **unadjudicated** (reward rules undecided/
    // process died before adjudication) - the record stays on disk but B/C have no intent.
    {
        SquadInstanceService service(parties, &world, 1);
        service.register_world(1, 4);
        wire_business_sink(service, table);
        service.set_settlement_record_dir(dir);

        TEST_ASSERT(service.launch(basic_request(7)).error == LaunchError::Ok,
                    "launched");
        instance_id = service.find_by_party(7)->instance_id;
        TEST_ASSERT(service.credit_settlement(7, kLeader, 40) ==
                        squad_instance::SettlementLedger::ApplyError::Ok,
                    "leader credited");
        // B/C scores unadjudicated: automatic surface does not drive them (no intent) - they cannot be exposed before the repair surface.
        TEST_ASSERT(service.settlement_record_state(instance_id) ==
                        squad_instance::SettlementLifecycle::Pending,
                    "record pending");

        // Manual repair surface **observation**: names the members awaiting adjudication (B/C) and the confirmation progress.
        const auto entries = service.settlement_repair_entries();
        TEST_ASSERT(entries.size() == 1 &&
                        entries[0].settlement_id == instance_id,
                    "repair entry names the pending record");
        TEST_ASSERT(entries[0].confirmed_count == 1,
                    "repair entry reports confirmed progress");
        TEST_ASSERT(entries[0].awaiting.size() == 2 &&
                        entries[0].awaiting[0] == kMemberB &&
                        entries[0].awaiting[1] == kMemberC,
                    "repair entry lists members awaiting adjudication");

        // Manual adjudication: set scores for B/C (what should be granted) - terminal/non-roster/already-confirmed/no-record cases are rejected.
        TEST_ASSERT(service.adjudicate_settlement_score(instance_id, kMemberB, 20),
                    "adjudicate member B");
        TEST_ASSERT(service.adjudicate_settlement_score(instance_id, kMemberC, 30),
                    "adjudicate member C");
        TEST_ASSERT(!service.adjudicate_settlement_score(instance_id, kLeader, 999),
                    "adjudicate refuses confirmed member (no clobber)");
        TEST_ASSERT(!service.adjudicate_settlement_score(instance_id, 999, 1),
                    "adjudicate refuses out-of-roster player");
        TEST_ASSERT(!service.adjudicate_settlement_score(0xDEAD, kMemberB, 1),
                    "adjudicate refuses missing record");
        // After adjudication the repair surface has no pending items (intents complete, handed back to the automatic surface).
        TEST_ASSERT(service.settlement_repair_entries().empty(),
                    "repair queue empty after adjudication");

        // After adjudication, the **existing** automatic redrive takes over resending (repair does not bypass the automatic surface):
        // resend with the same settlement ID, Base dedup ring backstops double credits; all confirmed -> record deleted.
        TEST_ASSERT(service.ingest_restored_settlement_records() == 1,
                    "redrive picks up adjudicated scores");
        TEST_ASSERT(!service.settlement_record_state(instance_id).has_value(),
                    "record reclaimed after redrive");
        TEST_ASSERT(exp_of(table, kLeader) == 40 &&
                        exp_of(table, kMemberB) == 20 && exp_of(table, kMemberC) == 30,
                    "all members credited, no double");
        TEST_ASSERT(table.duplicates[kMemberB] == 0 && table.duplicates[kMemberC] == 0,
                    "adjudicated members credited once");
    }

    // No adjudication on terminal records: cancelled partial grants go to follow-up processing, adjudication would resurrect
    // rewards from a failure cancellation (the store surface pins this boundary directly).
    {
        const auto dir2 = make_tmp_dir("rec_repair_cancel");
        squad_instance::SettlementRecordStore store(dir2);
        TEST_ASSERT(store.open(50, 7, 1, 500, {kLeader, kMemberB}),
                    "cancelled-case record opened");
        TEST_ASSERT(store.confirm(50, kLeader, 40), "partial confirmation granted");
        TEST_ASSERT(store.cancel(50), "cancelled on failure line");
        TEST_ASSERT(!store.adjudicate(50, kMemberB, 20),
                    "adjudicate refuses cancelled record");
        TEST_ASSERT(!store.adjudicate(50, kLeader, 999),
                    "adjudicate refuses confirmed member at store face");
        TEST_ASSERT(store.pending_repair_entries().empty(),
                    "cancelled record not offered for repair");
        TEST_ASSERT(store.complete(50), "done never overrides cancelled");
        std::error_code ec;
        std::filesystem::remove_all(dir2, ec);
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}


// D13 reconciliation surface (cancelled partial grants): failure cancellation grants no success rewards, but grants durably confirmed before cancellation are facts
// that already happened - the record is retained for follow-up processing. This test pins the "reconciliation observation surface":
// name, for each cancelled record, the members and scores granted before cancellation (who received how much before the failure cancellation,
// as input for operations reconciliation/compensation decisions); pending/done are not listed, terminal states are not reclaimed (complete does not override
// cancelled). The compensation policy is ruled separately - this surface only reconciles, it does not change the ledger.
bool test_squad_settlement_cancelled_partial_surface() {
    const auto dir = make_tmp_dir("rec_partial");
    squad_instance::SettlementRecordStore store(dir);

    // pending: leader granted 40 (confirmation bit), B not granted - failure path cancellation.
    TEST_ASSERT(store.open(60, 7, 1, 600, {kLeader, kMemberB}), "record opened");
    TEST_ASSERT(store.confirm(60, kLeader, 40), "leader granted before cancel");
    // Before cancellation the record is still pending with no intents for anyone (only confirmations, no adjudication) - the repair surface
    // names it (cross-surface consistency: a confirmation bit is not an adjudication).
    {
        const auto repair = store.pending_repair_entries();
        TEST_ASSERT(repair.size() == 1 && repair[0].settlement_id == 60 &&
                        repair[0].awaiting.size() == 2 &&
                        repair[0].confirmed_count == 1,
                    "pending with unadjudicated members offered for repair");
        const bool has_leader = std::find(repair[0].awaiting.begin(),
                                          repair[0].awaiting.end(),
                                          kLeader) != repair[0].awaiting.end();
        const bool has_b = std::find(repair[0].awaiting.begin(),
                                     repair[0].awaiting.end(),
                                     kMemberB) != repair[0].awaiting.end();
        TEST_ASSERT(has_leader && has_b,
                    "awaiting lists roster members regardless of confirmation");
    }
    TEST_ASSERT(store.cancel(60), "cancelled on failure line");
    TEST_ASSERT(store.pending_repair_entries().empty(),
                "cancelled record no longer offered for repair");

    // Reconciliation surface: the cancelled record names the granted part (leader 40; B, who was not granted, is not listed).
    {
        const auto partials = store.cancelled_partials();
        TEST_ASSERT(partials.size() == 1, "one cancelled record listed");
        TEST_ASSERT(partials[0].settlement_id == 60 && partials[0].party_id == 7 &&
                        partials[0].world_id == 1 && partials[0].instance_id == 600,
                    "partial carries record identity");
        TEST_ASSERT(partials[0].granted.size() == 1 &&
                        partials[0].granted.at(kLeader) == 40,
                    "granted partial names leader only");
    }
    // Terminal state: complete does not override cancelled (done does not roll back a cancellation), the granted part remains
    // reconcilable; a cancelled record with no pre-cancellation confirmations has an empty granted list.
    TEST_ASSERT(store.complete(60), "done never overrides cancelled");
    TEST_ASSERT(store.cancelled_partials().size() == 1,
                "cancelled partial still observable after complete no-op");
    TEST_ASSERT(store.open(61, 8, 1, 601, {kMemberB, kMemberC}), "second opened");
    TEST_ASSERT(store.cancel(61), "second cancelled with nothing granted");
    {
        const auto partials = store.cancelled_partials();
        TEST_ASSERT(partials.size() == 2, "both cancelled records listed");
        const auto it = std::find_if(partials.begin(), partials.end(),
                                     [](const auto& p) {
                                         return p.settlement_id == 61;
                                     });
        TEST_ASSERT(it != partials.end() && it->granted.empty(),
                    "cancelled without grants lists empty partial");
    }
    // pending/done are not listed.
    TEST_ASSERT(store.open(62, 9, 1, 602, {kLeader}), "pending opened");
    TEST_ASSERT(store.open(63, 10, 1, 603, {kLeader}), "third opened");
    TEST_ASSERT(store.confirm(63, kLeader, 5) && store.complete(63),
                "third completed and reclaimed");
    TEST_ASSERT(store.cancelled_partials().size() == 2,
                "pending and done not listed");

    // Service-level forwarding: wiring the same directory yields the same reconciliation list; no recovery record surface wired = empty list.
    {
        PartyManager parties;
        World world;
        SquadInstanceService service(parties, &world, 1);
        TEST_ASSERT(service.cancelled_settlement_partials().empty(),
                    "no record face yields empty list");
        service.set_settlement_record_dir(dir);
        const auto via_service = service.cancelled_settlement_partials();
        const auto via_it = std::find_if(via_service.begin(), via_service.end(),
                                         [](const auto& p) {
                                             return p.settlement_id == 60;
                                         });
        TEST_ASSERT(via_service.size() == 2 && via_it != via_service.end() &&
                        via_it->granted.at(kLeader) == 40,
                    "service forwards cancelled partials");
    }

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return true;
}

// Wire credential intake (acceptance-reroute batch): ingest stores the wire
// credential verbatim (id 0 / duplicate id = refusal); the admission gates
// judge an ingested credential exactly like a self-issued one — single-use
// consume semantics included. Expiry source becomes the wire's expires_at
// field (0 = no limit), not the issuer ttl.
bool test_admission_face_wire_ingest() {
    using squad_instance::AdmissionCredentialFace;
    using squad_instance::AdmissionReject;
    using squad_instance::AdmissionCredential;
    using squad_instance::roster_hash_of;
    AdmissionCredentialFace face;
    face.set_issuer("cell:7", 0);  // issuer face stays configured but unused

    AdmissionCredential credential;
    credential.credential_id = 11;
    credential.player_id = 100;
    credential.squad_id = 1;
    credential.target_instance = 9001;
    credential.target_cell = 7;
    credential.roster_hash = roster_hash_of({100, 101});
    credential.issued_at = 1000;
    credential.expires_at = 0;
    credential.issuer = "base:1";
    TEST_ASSERT(face.ingest(credential), "wire credential ingested");
    TEST_ASSERT(face.size() == 1, "ingest grows table");
    TEST_ASSERT(!face.ingest(credential), "duplicate id refused");
    {
        AdmissionCredential zero = credential;
        zero.credential_id = 0;
        TEST_ASSERT(!face.ingest(zero), "id 0 refused");
    }
    TEST_ASSERT(face.size() == 1, "refusals leave table untouched");

    const auto roster = std::vector<std::uint64_t>{100, 101};
    const auto [ok, matched] = face.verify(1, 9001, 100, roster);
    TEST_ASSERT(ok == AdmissionReject::Ok && matched == 11,
                "ingested credential verifies");
    face.consume(matched);
    const auto [dup, dup_id] = face.verify(1, 9001, 100, roster);
    TEST_ASSERT(dup == AdmissionReject::AlreadyConsumed && dup_id == 11,
                "ingested credential single-use like issued");

    // Wire expiry: the expires_at field gates entry under an injected clock;
    // expiry does not spend the single-use right (still Expired afterwards).
    AdmissionCredentialFace timed;
    timed.set_issuer("cell:7", 0);
    std::uint64_t now = 1000;
    timed.set_clock([&now] { return now; });
    AdmissionCredential shortlived = credential;
    shortlived.credential_id = 12;
    shortlived.expires_at = 1500;
    TEST_ASSERT(timed.ingest(shortlived), "short-lived credential ingested");
    const auto [fresh, _] = timed.verify(1, 9001, 100, roster);
    TEST_ASSERT(fresh == AdmissionReject::Ok, "before the wire deadline accepted");
    now = 2000;
    const auto [expired, expired_id] = timed.verify(1, 9001, 100, roster);
    TEST_ASSERT(expired == AdmissionReject::Expired && expired_id == 12,
                "wire expires_at gates entry");
    const auto [still, _2] = timed.verify(1, 9001, 100, roster);
    TEST_ASSERT(still == AdmissionReject::Expired, "expired stays expired");
    return true;
}

// Wire-issued service mode (acceptance-reroute batch): launch under the
// wire-issued switch issues nothing locally; entry stays CredentialMissing
// until the wire credential lands; the ingested credential then enters and
// consumes exactly like a self-issued one.
bool test_admission_service_wire_issued_mode() {
    using squad_instance::AdmissionCredential;
    using squad_instance::roster_hash_of;
    PartyManager parties;
    World world;
    make_party(parties, 1);
    SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.enable_admission_credentials("cell:1", 0);
    service.set_wire_issued_credentials(true);

    const auto launch = service.launch(basic_request(1));
    TEST_ASSERT(launch.error == LaunchError::Ok, "launched under wire mode");
    TEST_ASSERT(launch.instance_id != 0, "instance bound at acceptance");
    TEST_ASSERT(service.admission_face()->size() == 0,
                "wire mode issues nothing at acceptance");
    TEST_ASSERT(service.enter(1, kLeader) ==
                    SquadInstanceService::EnterError::CredentialMissing,
                "entry before the wire credential is missing-credential");

    const auto roster = std::vector<std::uint64_t>{kLeader, kMemberB, kMemberC};
    const auto hash = roster_hash_of(roster);
    const auto wire_credential = [&](std::uint64_t id, std::uint64_t player) {
        AdmissionCredential credential;
        credential.credential_id = id;
        credential.player_id = player;
        credential.squad_id = 1;
        credential.target_instance = launch.instance_id;
        credential.roster_hash = hash;
        credential.issued_at = 1000;
        credential.issuer = "base:1";
        return credential;
    };
    // Base-assigned ids/timestamps land verbatim; the cell never mints its
    // own credentials in this mode.
    TEST_ASSERT(service.admission_face()->ingest(wire_credential(1, kLeader)),
                "leader credential ingested");
    TEST_ASSERT(service.enter(1, kLeader) == SquadInstanceService::EnterError::Ok,
                "leader enters under wire credential");
    TEST_ASSERT(service.enter(1, kLeader) ==
                    SquadInstanceService::EnterError::CredentialConsumed,
                "wire credential single-use on entry");
    TEST_ASSERT(service.admission_face()->ingest(wire_credential(2, kMemberB)),
                "member B credential ingested");
    TEST_ASSERT(service.admission_face()->ingest(wire_credential(3, kMemberC)),
                "member C credential ingested");
    TEST_ASSERT(service.enter(1, kMemberB) == SquadInstanceService::EnterError::Ok,
                "member B enters under wire credential");
    TEST_ASSERT(service.enter(1, kMemberC) == SquadInstanceService::EnterError::Ok,
                "member C enters under wire credential");
    TEST_ASSERT(service.start_gameplay(1, kLeader) ==
                    SquadInstanceService::EnterError::Ok,
                "all entered, gameplay starts");
    return true;
}


} // namespace

int main() {
    const std::vector<Case> cases = {
        {"squad_launch_happy_path", test_squad_launch_happy_path},
        {"squad_launch_rejections", test_squad_launch_rejections},
        {"squad_drain_gate", test_squad_drain_gate},
        {"squad_launch_busy_member", test_squad_launch_busy_member},
        {"squad_launch_capacity_and_recycle", test_squad_launch_capacity_and_recycle},
        {"squad_launch_selects_world_with_capacity", test_squad_launch_selects_world_with_capacity},
        {"squad_launch_temp_scene_fresh_per_instance", test_squad_launch_temp_scene_fresh_per_instance},
        {"squad_enter_and_start_gameplay", test_squad_enter_and_start_gameplay},
        {"squad_instance_isolation_between_instances", test_squad_instance_isolation_between_instances},
        {"squad_gameplay_goal_completion_drives_settlement",
         test_squad_gameplay_goal_completion_drives_settlement},
        {"squad_gameplay_timeout_drives_failure_settlement",
         test_squad_gameplay_timeout_drives_failure_settlement},
        {"squad_gameplay_guards_and_quotas", test_squad_gameplay_guards_and_quotas},
        {"squad_settlement_idempotent_credit_and_retry",
         test_squad_settlement_idempotent_credit_and_retry},
        {"squad_settlement_lost_reply_retry_same_settlement_id",
         test_squad_settlement_lost_reply_retry_same_settlement_id},
        {"settlement_id_salt_and_compose_faces", test_settlement_id_salt_and_compose_faces},
        {"squad_settlement_id_generation_distinct", test_squad_settlement_id_generation_distinct},
        {"squad_settlement_id_salted_lost_reply_retry_same_id",
         test_squad_settlement_id_salted_lost_reply_retry_same_id},
        {"squad_settlement_battle_settles_on_goal_completion",
         test_squad_settlement_battle_settles_on_goal_completion},
        {"departure keeps long term state",
         test_squad_departure_keeps_long_term_state},
        {"squad_kill_scores_flow_through_battle", test_squad_kill_scores_flow_through_battle},
        {"squad_settlement_recovery_and_failure_line",
         test_squad_settlement_recovery_and_failure_line},
        {"squad_dismiss_evicts_players_and_reclaims",
         test_squad_dismiss_evicts_players_and_reclaims},
        {"squad_dismiss_on_failure_line_and_guards",
         test_squad_dismiss_on_failure_line_and_guards},
        {"squad_late_input_refused_after_settlement",
         test_squad_late_input_refused_after_settlement},
        {"squad_nobody_entered_abort_policy", test_squad_nobody_entered_abort_policy},
        {"squad_all_exit_drives_failure_line", test_squad_all_exit_drives_failure_line},
        {"squad_party_disband_aborts_instance", test_squad_party_disband_aborts_instance},
        {"squad_process_recovery_policy", test_squad_process_recovery_policy},
        {"settlement_credential_store_roundtrip", test_settlement_credential_store_roundtrip},
        {"settlement_record_store_lifecycle", test_settlement_record_store_lifecycle},
        {"squad_settlement_record_pending_kept_on_incomplete_teardown",
         test_squad_settlement_record_pending_kept_on_incomplete_teardown},
        {"squad_settlement_record_complete_and_cancel_lifecycle",
         test_squad_settlement_record_complete_and_cancel_lifecycle},
        {"squad_settlement_record_base_unreachable_retries",
         test_squad_settlement_record_base_unreachable_retries},
        {"squad_settlement_record_redrive_after_restart",
         test_squad_settlement_record_redrive_after_restart},
        {"squad_settlement_record_redrive_base_still_unreachable",
         test_squad_settlement_record_redrive_base_still_unreachable},
        {"squad_settlement_redrive_cadence",
         test_squad_settlement_redrive_cadence},
        {"squad_settlement_manual_repair_surface",
         test_squad_settlement_manual_repair_surface},
        {"squad_settlement_cancelled_partial_surface",
         test_squad_settlement_cancelled_partial_surface},
        {"squad_settlement_credential_replay_dedup_across_restart",
         test_squad_settlement_credential_replay_dedup_across_restart},
        {"squad_settlement_credential_failure_holds_ledger",
         test_squad_settlement_credential_failure_holds_ledger},
        {"squad_hooks_close_on_release", test_squad_hooks_close_on_release},
        {"squad_concurrent_instances_gameplay_isolation",
         test_squad_concurrent_instances_gameplay_isolation},
        {"squad_multi_world_allocation_order", test_squad_multi_world_allocation_order},
        {"squad_settlement_single_owner_world", test_squad_settlement_single_owner_world},
        {"admission_roster_hash_stability", test_admission_roster_hash_stability},
        {"admission_face_issue_verify_consume", test_admission_face_issue_verify_consume},
        {"admission_face_expiry_and_not_target", test_admission_face_expiry_and_not_target},
        {"admission_face_drop_instance", test_admission_face_drop_instance},
        {"admission_service_positive_flow", test_admission_service_positive_flow},
        {"admission_service_expired_reject", test_admission_service_expired_reject},
        {"admission_service_roster_changed_reject", test_admission_service_roster_changed_reject},
        {"admission_service_leave_rearms_reentry", test_admission_service_leave_rearms_reentry},
        {"admission_service_default_off", test_admission_service_default_off},
        {"admission_service_drop_on_release", test_admission_service_drop_on_release},
        {"admission_face_wire_ingest", test_admission_face_wire_ingest},
        {"admission_service_wire_issued_mode", test_admission_service_wire_issued_mode},
    };

    int passed = 0;
    int failed = 0;
    for (const auto& c : cases) {
        std::cout << "[ RUN  ] " << c.name << std::endl;
        if (c.fn()) {
            std::cout << "[  OK  ] " << c.name << std::endl;
            ++passed;
        } else {
            std::cout << "[ FAIL ] " << c.name << std::endl;
            ++failed;
        }
    }

    std::cout << "SquadInstanceTests: " << passed << " passed, " << failed << " failed"
              << std::endl;
    return failed == 0 ? 0 : 1;
}
