// Cell execution-kernel standalone host test (L98 first slice: execution vs
// management split — the execution kernel CellApp can be constructed standalone
// and ticked standalone, with no transport and no management plane).
//
// Direct-compile source convention (same as world_app_acceptance_tests): compile
// only cell_app.cpp + protocol sources, no dependency on WorldApp / M1LinkServer
// — the seams (IM1Egress + pre/post tick hooks) are the assertion surface.
// Coverage:
//   1. Maintenance gate: submitIntent rejected before start / after stop;
//      onIntent rejection immediately answers 2001; acceptance success sends no
//      reply (the deferred ack rides the tick boundary and is sent back keyed
//      by request_id after consumption);
//   2. Tick-boundary execution (single-writer discipline): right after submit
//      the session is unbound with no ack; after tick the binding materializes
//      + deferred ack code 0 + move broadcasts re-addressed per session through
//      the downlink egress;
//   3. At-cap rejection (ADR-016): a 4x-cap burst is guaranteed partially
//      rejected, the queue never exceeds cap, and the stop tail scan drains it;
//   4. Shutdown G-3 tail scan: residual intents finish executing before stop()
//      joins (deterministic result);
//   5. Multi execution-kernel isolation in one process (L100 direction): two
//      CellApps keep their world/sessions/downlink independent;
//   6. Explicit Space <-> Scene mapping (L99 first slice): multi-space routing,
//      cross-space AOI isolation, cross-space transfer through the spaceToScene_
//      route table, and unknown spaces falling back to the default scene.
//   7. Declared Space x squad instance coexisting in one process (L102 follow-up
//      slice): the config.spaces declaration reuses the full existing instance
//      flow; the instance temp Scene is self-built and self-destroyed without
//      occupying a Space route; the declared Space's route/scene/spectators are
//      never disturbed.

#include "world_app/cell_app.hpp"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#define TEST_ASSERT(cond, msg)                                                           \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")" \
                      << std::endl;                                                      \
            return false;                                                                \
        }                                                                                \
    } while (0)

namespace {

namespace protocol = apollo::protocol;

// Test-side M1 egress seam: actually capture downlink frames and deferred acks
// (the assertion source of truth, not just logs).
struct FakeEgress final : public world_app::IM1Egress {
    mutable std::mutex mutex;
    std::vector<std::pair<std::uint64_t, std::int32_t>> acks;   // (request_id, code)
    std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>> frames;  // (session, frame)

    void sendClientDeliver(std::uint64_t session_id, std::uint32_t gateway_id,
                           const std::vector<std::uint8_t>& payload) override {
        (void)gateway_id;
        std::lock_guard<std::mutex> lock(mutex);
        frames.emplace_back(session_id, payload);
    }
    void sendIntentAck(std::uint64_t request_id, std::int32_t code,
                       const std::string& message) override {
        (void)message;
        std::lock_guard<std::mutex> lock(mutex);
        acks.emplace_back(request_id, code);
    }
};

// Bounded polling (green on Linux does not guarantee green on macOS: sleep
// >= 2ms per tick — macos-ci-yield-polls).
bool wait_until(const std::function<bool()>& cond, std::chrono::milliseconds timeout,
                std::chrono::milliseconds tick = std::chrono::milliseconds(2)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!cond()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(tick);
    }
    return true;
}

std::vector<uint8_t> make_create_frame(std::uint64_t entity_id, protocol::SessionID session_id,
                                       protocol::EntityType entity_type) {
    protocol::CellCreateEntity msg;
    msg.entityId = entity_id;
    msg.entityType = entity_type;
    msg.spaceId = 1;
    msg.position.x = 1.0f;
    msg.position.y = 2.0f;
    msg.position.z = 3.0f;
    return protocol::MessageCodec::encode(msg, session_id);
}

world_app::IntentEnvelope make_create_player_intent(std::uint64_t entity_id,
                                                    protocol::SessionID session_id,
                                                    std::uint64_t request_id = 0) {
    world_app::IntentEnvelope intent;
    intent.type = protocol::MessageType::CELL_CREATE_ENTITY;
    intent.frame = make_create_frame(entity_id, session_id, protocol::EntityType::PLAYER);
    intent.session_id = session_id;
    intent.request_id = request_id;
    return intent;
}

world_app::IntentEnvelope make_move_intent(std::uint64_t entity_id,
                                           protocol::SessionID session_id) {
    protocol::CellEntityMove msg;
    msg.entityId = entity_id;
    msg.newPos.x = 4.0f;
    msg.newPos.y = 5.0f;
    msg.newPos.z = 6.0f;
    world_app::IntentEnvelope intent;
    intent.type = protocol::MessageType::CELL_ENTITY_MOVE;
    intent.frame = protocol::MessageCodec::encode(msg, session_id);
    intent.session_id = session_id;
    return intent;
}

// L99 mapping face: create frame with an explicit space (the default
// make_create_frame pins spaceId=1)
std::vector<uint8_t> make_create_frame_in_space(std::uint64_t entity_id,
                                                protocol::SessionID session_id,
                                                protocol::EntityType entity_type,
                                                std::uint64_t space_id) {
    protocol::CellCreateEntity msg;
    msg.entityId = entity_id;
    msg.entityType = entity_type;
    msg.spaceId = static_cast<protocol::SpaceID>(space_id);
    msg.position.x = 1.0f;
    msg.position.y = 2.0f;
    msg.position.z = 3.0f;
    return protocol::MessageCodec::encode(msg, session_id);
}

world_app::IntentEnvelope make_create_player_intent_in_space(
    std::uint64_t entity_id, protocol::SessionID session_id, std::uint64_t space_id,
    std::uint64_t request_id = 0) {
    world_app::IntentEnvelope intent;
    intent.type = protocol::MessageType::CELL_CREATE_ENTITY;
    intent.frame = make_create_frame_in_space(entity_id, session_id,
                                              protocol::EntityType::PLAYER, space_id);
    intent.session_id = session_id;
    intent.request_id = request_id;
    return intent;
}

world_app::IntentEnvelope make_xborder_intent(std::uint64_t entity_id,
                                              protocol::SessionID session_id,
                                              std::uint64_t to_space,
                                              std::uint64_t from_space = 1) {
    protocol::CellCrossBorder msg;
    msg.entityId = entity_id;
    msg.fromSpace = static_cast<protocol::SpaceID>(from_space);
    msg.toSpace = static_cast<protocol::SpaceID>(to_space);
    msg.position.x = 5.0f;
    msg.position.y = 5.0f;
    msg.position.z = 5.0f;
    world_app::IntentEnvelope intent;
    intent.type = protocol::MessageType::CELL_CROSS_BORDER;
    intent.frame = protocol::MessageCodec::encode(msg, session_id);
    intent.session_id = session_id;
    return intent;
}

bool ack_seen(const FakeEgress& e, std::uint64_t request_id, std::int32_t code) {
    std::lock_guard<std::mutex> lock(e.mutex);
    for (const auto& a : e.acks) {
        if (a.first == request_id && a.second == code) {
            return true;
        }
    }
    return false;
}

std::size_t ack_count(const FakeEgress& e) {
    std::lock_guard<std::mutex> lock(e.mutex);
    return e.acks.size();
}

// Number of move broadcast frames received by a session (observation surface
// for cross-space visibility-set isolation: AOI does not cross scenes)
std::size_t move_frame_count(const FakeEgress& e, std::uint64_t session_id) {
    std::lock_guard<std::mutex> lock(e.mutex);
    std::size_t count = 0;
    for (const auto& f : e.frames) {
        if (f.first != session_id || f.second.size() < sizeof(protocol::MessageHeader)) {
            continue;
        }
        const auto h = protocol::MessageCodec::parseHeader(f.second);
        if (h.sessionId == session_id &&
            h.type == static_cast<std::uint16_t>(protocol::MessageType::CELL_ENTITY_MOVE)) {
            ++count;
        }
    }
    return count;
}

// Descriptor used to explicitly register the second space (same size contract
// as the default space; map_id is independent)
apollo::game::world::SceneDescriptor second_space_descriptor() {
    apollo::game::world::SceneDescriptor descriptor;
    descriptor.map_id = 2;
    descriptor.map_name = "space-7";
    descriptor.width = 1000.0f;
    descriptor.height = 1000.0f;
    descriptor.grid_size = 100.0f;
    descriptor.view_radius = 200.0f;
    return descriptor;
}

// ---- Squad flow driver surface (L102 coexistence slice): direct intent
// injection + downlink frame parsing ----

// Downlink frame unpacking (session + type + body without header): the
// source-of-truth parsing surface for instance-family acks, ported from the
// ClientFace contract in test_world_drain onto FakeEgress.
struct DeliveredFrame {
    std::uint64_t session_id;
    std::uint16_t type;
    std::vector<std::uint8_t> body;
};

std::vector<DeliveredFrame> take_frames(const FakeEgress& e, std::uint16_t type) {
    std::lock_guard<std::mutex> lock(e.mutex);
    std::vector<DeliveredFrame> out;
    for (const auto& f : e.frames) {
        if (f.second.size() < sizeof(protocol::MessageHeader)) continue;
        const auto h = protocol::MessageCodec::parseHeader(f.second);
        if (h.type != type) continue;
        out.push_back({f.first, h.type,
                       std::vector<std::uint8_t>(f.second.begin() +
                                                     sizeof(protocol::MessageHeader),
                                                 f.second.end())});
    }
    return out;
}

// Generic frame wait: any received frame of type Msg satisfies pred (frames
// are append-only and never consumed; repeated scans are idempotent)
template <typename Msg, typename Pred>
bool wait_frame(const FakeEgress& e, Pred&& pred, std::chrono::milliseconds timeout) {
    return wait_until(
        [&] {
            for (const auto& f :
                 take_frames(e, static_cast<std::uint16_t>(Msg::TYPE))) {
                if (pred(protocol::MessageCodec::decodeBody<Msg>(f.body),
                         f.session_id)) {
                    return true;
                }
            }
            return false;
        },
        timeout);
}

world_app::IntentEnvelope make_squad_intent(protocol::MessageType type,
                                            const std::vector<std::uint8_t>& frame,
                                            std::uint64_t session_id) {
    world_app::IntentEnvelope intent;
    intent.type = type;
    intent.frame = frame;
    intent.session_id = session_id;
    return intent;
}

// Maintenance gate + tick-boundary execution + deferred ack + downlink
// re-headering (kernel-level full chain).
bool test_cell_kernel_gate_and_tick_execution() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);

    // Before start: maintenance gate closed -> rejected; onIntent rejection
    // immediately replies 2001
    TEST_ASSERT(!cell.submitIntent(make_create_player_intent(1, 77)), "pre-start gated");
    world_app::IntentEnvelope gated = make_create_player_intent(1, 77, 2001);
    cell.onIntent(std::move(gated));
    TEST_ASSERT(ack_seen(egress, 2001, 2001), "maintenance gate immediate ack");

    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));  // first-tick settle

    // Acceptance success queues no ack (ADR-017: the deferred ack rides
    // execution); the intent is enqueued without waiting for a tick
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(42, 77, 3001)),
                "create accepted");
    TEST_ASSERT(cell.pendingIntentCount() == 1, "intent queued, not applied");
    TEST_ASSERT(cell.resolveIntentPlayer(77) == 0, "no session before tick (single writer)");
    TEST_ASSERT(ack_count(egress) == 1, "no deferred ack before tick");

    // Tick-boundary execution: session binding materializes + deferred ack
    // code 0
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(77) == 42; },
                           std::chrono::seconds(3)),
                "session bound at tick boundary");
    TEST_ASSERT(cell.pendingIntentCount() == 0, "queue drained");
    // The session table materializes before the ack (create_session precedes
    // sendAck) — assert the ack with bounded polling (same wait_until
    // discipline), not a single sample (a single sample is guaranteed to
    // produce a false red under high load)
    TEST_ASSERT(wait_until([&] { return ack_seen(egress, 3001, 0); },
                           std::chrono::seconds(3)),
                "deferred ack code 0 after consumption");

    // Move broadcast re-headered per session through the downlink egress (the
    // mover receives its own echo)
    TEST_ASSERT(cell.submitIntent(make_move_intent(42, 77)), "move accepted");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(egress.mutex);
                    for (const auto& f : egress.frames) {
                        if (f.first != 77 || f.second.size() < sizeof(protocol::MessageHeader)) {
                            continue;
                        }
                        const auto h = protocol::MessageCodec::parseHeader(f.second);
                        if (h.sessionId == 77 &&
                            h.type == static_cast<std::uint16_t>(
                                          protocol::MessageType::CELL_ENTITY_MOVE)) {
                            return true;
                        }
                    }
                    return false;
                },
                std::chrono::seconds(3)),
            "move broadcast re-addressed to own session");

    cell.stop();
    // After stop: maintenance gate closed
    TEST_ASSERT(!cell.submitIntent(make_create_player_intent(43, 77)), "post-stop gated");
    return true;
}

// At-cap rejection (ADR-016): a 4x-cap burst is guaranteed partially rejected,
// the queue never exceeds cap, and the stop tail scan drains it.
bool test_cell_kernel_overload_backpressure() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 1000;  // kernel drains at most once inside the burst window
    world_app::CellApp cell(config);
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    constexpr std::size_t kCap = world_app::AcceptanceQueue::kDefaultCap;
    constexpr std::size_t kBurst = 4 * kCap;
    std::size_t accepted = 0;
    std::size_t rejected = 0;
    for (std::size_t i = 0; i < kBurst; ++i) {
        if (cell.submitIntent(make_create_player_intent(1000 + i, 77))) {
            ++accepted;
        } else {
            ++rejected;
        }
    }
    TEST_ASSERT(accepted + rejected == kBurst, "every intent classified");
    TEST_ASSERT(accepted >= kCap, "at least a full queue accepted");
    TEST_ASSERT(rejected > 0, "overflow rejected");
    TEST_ASSERT(cell.pendingIntentCount() <= kCap, "queue bounded at cap");

    // G-3: stop closes the gate -> tail-scan drain -> queue emptied
    cell.stop();
    TEST_ASSERT(cell.pendingIntentCount() == 0, "queue drained on stop tail scan");
    return true;
}

// Shutdown G-3 tail scan: residual intents finish executing before stop()
// joins (deterministic — tick or tail scan, the final state is the same).
bool test_cell_kernel_shutdown_tail_scan() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 1000;  // narrow tick window so the tail scan does the execution
    world_app::CellApp cell(config);
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    TEST_ASSERT(cell.submitIntent(make_create_player_intent(55, 90)), "queued");
    cell.stop();  // stop immediately: tick most likely has not fired; tail scan executes
    TEST_ASSERT(cell.pendingIntentCount() == 0, "tail scan drained");
    TEST_ASSERT(cell.resolveIntentPlayer(90) == 55, "residual intent executed on stop");
    return true;
}

// Multiple execution kernels isolated in one process (L100 direction): two
// CellApps keep their world/sessions/downlink independent.
bool test_cell_kernel_two_instances_isolated() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp a(config);
    world_app::CellApp b(config);
    FakeEgress ea;
    FakeEgress eb;
    a.set_egress(&ea);
    b.set_egress(&eb);
    a.start();
    b.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    TEST_ASSERT(a.submitIntent(make_create_player_intent(42, 77)), "A create accepted");
    TEST_ASSERT(wait_until([&] { return a.resolveIntentPlayer(77) == 42; },
                           std::chrono::seconds(3)),
                "A session bound");
    TEST_ASSERT(a.submitIntent(make_move_intent(42, 77)), "A move accepted");
    TEST_ASSERT(wait_until([&] {
                    std::lock_guard<std::mutex> lock(ea.mutex);
                    return !ea.frames.empty();
                },
                std::chrono::seconds(3)),
                "A downlink delivered");
    TEST_ASSERT(b.resolveIntentPlayer(77) == 0, "B session untouched");
    {
        std::lock_guard<std::mutex> lock(eb.mutex);
        TEST_ASSERT(eb.frames.empty(), "B downlink empty");
    }
    a.stop();
    b.stop();
    return true;
}

// ---- L99 first slice: explicit Space <-> Scene mapping + three ID domains ----
//
// Contract (docs bigworld-apollo-mapping §2/§6): Space maps to the spatial
// semantics of the existing Scene (not a synonym container stacked on top);
// space_id is the kernel routing key (spaceToScene_), scene_id is allocated by
// world incrementally — the two domains are numerically independent and the
// mapping is a real table, not an identity alias. The partition ID today
// degrades to scene_id (one full-space Cell per Space) and the executor process
// identity = this process; the cross-process split lands with the L101/L102
// registration batches, untouched here.

// Multi-space routing and cross-space visibility-set isolation: space 1 and
// space 7 each land in their own scene; AOI broadcast does not cross spaces.
bool test_cell_kernel_multi_space_routing_and_isolation() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);

    // Register the second space explicitly before start (single-threaded
    // registration window, legal with the same timing as ctor)
    const auto space7_scene = cell.add_space(7, second_space_descriptor());
    TEST_ASSERT(space7_scene != 0, "second space scene created");
    TEST_ASSERT(space7_scene != 7, "scene id independent of space id (not identity alias)");

    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    TEST_ASSERT(cell.space_count() == 2, "two space routes registered");
    TEST_ASSERT(cell.scene_id_of_space(7) == space7_scene, "route table holds created scene");
    TEST_ASSERT(cell.scene_id_of_space(1) != cell.scene_id_of_space(7),
                "default and second space map to distinct scenes");
    // Route-existence query ("actually holds" criterion for the revocation
    // surface): a hit in this table is true, an unknown space is false — no
    // fallback to default (the unknown-fallback semantics of scene_id_of_space
    // do not work as a holds test).
    TEST_ASSERT(cell.hosts_space(7), "hosts the declared second space");
    TEST_ASSERT(cell.hosts_space(1), "hosts the default space");
    TEST_ASSERT(!cell.hosts_space(999), "never-hosted space not present");

    // One player per space: A lands in default space 1, B lands in space 7
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(42, 77)), "A create accepted");
    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(900, 88, 7)),
                "B create accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(77) == 42; },
                           std::chrono::seconds(3)),
                "A bound in default space");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(88) == 900; },
                           std::chrono::seconds(3)),
                "B bound in second space");

    // B moves: only B itself receives it (A is in another space's scene; AOI
    // does not cross spaces)
    TEST_ASSERT(cell.submitIntent(make_move_intent(900, 88)), "B move accepted");
    TEST_ASSERT(wait_until([&] { return move_frame_count(egress, 88) >= 1; },
                           std::chrono::seconds(3)),
                "B receives own move");
    TEST_ASSERT(move_frame_count(egress, 77) == 0, "A sees nothing across spaces");

    // Symmetric: A's move cannot reach B either
    TEST_ASSERT(cell.submitIntent(make_move_intent(42, 77)), "A move accepted");
    TEST_ASSERT(wait_until([&] { return move_frame_count(egress, 77) >= 1; },
                           std::chrono::seconds(3)),
                "A receives own move");
    TEST_ASSERT(move_frame_count(egress, 88) == 1, "B still sees nothing across spaces");

    cell.stop();
    return true;
}

// Cross-space transfer through the spaceToScene_ route table: a cross-border
// toSpace=7 lands in the second space's scene; after transfer A and B are in
// the same space and mutually visible.
bool test_cell_kernel_cross_space_transfer() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);
    const auto space7_scene = cell.add_space(7, second_space_descriptor());
    TEST_ASSERT(space7_scene != 0, "second space scene created");

    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    // A lands in the default space, B lands in space 7
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(42, 77)), "A create accepted");
    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(900, 88, 7)),
                "B create accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(77) == 42; },
                           std::chrono::seconds(3)),
                "A bound");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(88) == 900; },
                           std::chrono::seconds(3)),
                "B bound");

    // Before transfer: B's move cannot reach A (cross-space)
    TEST_ASSERT(move_frame_count(egress, 77) == 0, "A blind to B before transfer");

    // A crosses the border to space 7: the route table resolves the target
    // scene and scene_transfer completes
    TEST_ASSERT(cell.submitIntent(make_xborder_intent(42, 77, 7)), "cross-border accepted");
    // Observation surface for transfer completion: after A and B share a
    // space, B's move reaches A
    TEST_ASSERT(cell.submitIntent(make_move_intent(900, 88)), "B move accepted");
    TEST_ASSERT(wait_until([&] { return move_frame_count(egress, 77) >= 1; },
                           std::chrono::seconds(3)),
                "A sees B after cross-space transfer");

    cell.stop();
    return true;
}

// Unknown space falls back to the default scene (equivalent preservation of
// the old "space-agnostic, all land in the global table" behavior; no route
// registered)
bool test_cell_kernel_unknown_space_falls_back_to_default() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(42, 77, 999)),
                "unknown-space create accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(77) == 42; },
                           std::chrono::seconds(3)),
                "session bound via fallback");
    TEST_ASSERT(cell.space_count() == 1, "unknown space not registered as route");

    // Fallback = landing in the default scene: move broadcast works normally
    // (the avatar is genuinely inside the default space's scene)
    TEST_ASSERT(cell.submitIntent(make_move_intent(42, 77)), "move accepted");
    TEST_ASSERT(wait_until([&] { return move_frame_count(egress, 77) >= 1; },
                           std::chrono::seconds(3)),
                "avatar live in default scene");

    cell.stop();
    return true;
}

// L100 multi-Space default wiring: the config.spaces declaration surface —
// the start assembly window registers each entry (same idempotent semantics as
// add_space) and the default Space is untouched; declared Spaces are
// Instance-less (batch-21 contract: instances build themselves along the
// gameplay instance flow). The CLI entry separately rejects duplicate/illegal
// ids at assembly; this config API layer only tests kernel idempotency.
bool test_config_declared_spaces() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    config.spaces = {{7, "aux"}, {8, "lobby"}};
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));

    // Declaration-surface assembly: three routes (default + 7 + 8); the
    // scene id domain is independent and all ids distinct
    TEST_ASSERT(cell.space_count() == 3, "default plus two declared spaces");
    const auto s1 = cell.scene_id_of_space(1);
    const auto s7 = cell.scene_id_of_space(7);
    const auto s8 = cell.scene_id_of_space(8);
    TEST_ASSERT(s1 != 0 && s7 != 0 && s8 != 0, "all declared routes resolved");
    TEST_ASSERT(s1 != s7 && s7 != s8 && s1 != s8, "scene ids distinct across spaces");

    // Proof of session placement (thread-safe observation surfaces only —
    // egress visibility + transfer chain; reading scene directly is not a
    // cross-thread observation surface): A lands in space 7, B lands in space
    // 8, mutually blind across declared spaces; A's 7->8 transfer succeeding
    // proves A was genuinely in the space 7 scene (config-declared Spaces have
    // exactly the same authority as manual add_space on the route/placement
    // surface)
    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(51, 81, 7, 4001)),
                "create in declared space 7 accepted");
    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(52, 82, 8, 4002)),
                "create in declared space 8 accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(81) == 51; },
                           std::chrono::seconds(3)),
                "A bound in declared space 7");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(82) == 52; },
                           std::chrono::seconds(3)),
                "B bound in declared space 8");
    TEST_ASSERT(cell.submitIntent(make_move_intent(51, 81)), "A move accepted");
    std::this_thread::sleep_for(std::chrono::milliseconds(60));  // let the move land first
    TEST_ASSERT(move_frame_count(egress, 82) == 0, "B blind to A across declared spaces");
    TEST_ASSERT(cell.submitIntent(make_xborder_intent(51, 81, 8)),
                "A transfer 7 to 8 accepted");
    TEST_ASSERT(cell.submitIntent(make_move_intent(52, 82)), "B move accepted");
    TEST_ASSERT(wait_until([&] { return move_frame_count(egress, 81) >= 1; },
                           std::chrono::seconds(3)),
                "A sees B after declared-space transfer");

    cell.stop();

    // Duplicate declaration is idempotent (config API follows the add_space
    // contract: duplicate registration does not rebuild the scene)
    world_app::WorldAppConfig dup;
    dup.tickRateMs = 20;
    dup.spaces = {{7, "first"}, {7, "second"}};
    world_app::CellApp cell2(dup);
    cell2.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    TEST_ASSERT(cell2.space_count() == 2, "duplicate declaration idempotent");
    TEST_ASSERT(cell2.scene_id_of_space(7) != 0, "duplicate route exists");
    cell2.stop();
    return true;
}

// L101 lost-link strategy slice: kernel freeze surface — freeze = stop
// simulation advancement at the tick boundary (intent consumption paused,
// accepted intents held in order) + close the acceptance gate (new input
// rejected); unfreeze restores the gate and lets held intents execute at the
// tick boundary with deferred acks. The pump/hooks continuing to run (waiting
// for World to re-check and unfreeze) is covered by the production-client case
// in cell_register_tests; this case pins the kernel semantics.
bool test_cell_kernel_freeze_face() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));  // first-tick settle

    // Freeze closes the gate: new input rejected (the IO layer closes new
    // acceptance — §4 lost-link strategy)
    cell.set_frozen(true);
    TEST_ASSERT(cell.frozen(), "frozen flag visible");
    TEST_ASSERT(!cell.submitIntent(make_create_player_intent(9, 70, 5001)),
                "gate closed while frozen");

    // Accepted intents are held without execution: frozen ticks do not consume
    // the queue (simulation advancement paused), no deferred ack
    cell.set_frozen(false);
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(55, 90, 5002)),
                "intent accepted before freeze");
    cell.set_frozen(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));  // > 5 ticks (20ms tick)
    TEST_ASSERT(cell.resolveIntentPlayer(90) == 0, "held intent not executed while frozen");
    TEST_ASSERT(cell.pendingIntentCount() == 1, "intent held in queue, in order");
    TEST_ASSERT(ack_count(egress) == 0, "no deferred ack while frozen");

    // Unfreeze: the gate reopens with running, held intents execute at the
    // tick boundary and deferred acks are sent
    cell.set_frozen(false);
    TEST_ASSERT(!cell.frozen(), "unfrozen");
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(8, 71, 5003)),
                "gate reopened on unfreeze");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(90) == 55; },
                           std::chrono::seconds(3)),
                "held intent executed after unfreeze");
    TEST_ASSERT(wait_until([&] { return ack_seen(egress, 5002, 0); },
                           std::chrono::seconds(3)),
                "held intent acked after unfreeze");
    TEST_ASSERT(wait_until([&] { return ack_seen(egress, 5003, 0); },
                           std::chrono::seconds(3)),
                "post-unfreeze intent acked");

    cell.stop();
    return true;
}

// D13 retry-cadence wiring (gameLoop -> driveSettlementRedrive -> service
// maybe_redrive_pending): when enabled (settlementRedriveMs > 0), the kernel
// thread fires the hook each tick (call count increments); frozen ticks do not
// fire it (the hook sits in the !frozen_ section); disabled (= 0) does not fire.
// The gating semantics of the cadence gate + Base chain gate are covered in the
// service unit test (squad_instance_tests squad_settlement_redrive_cadence) —
// this case only pins "hook wired into gameLoop" and "stop when frozen or
// disabled".
bool test_cell_settlement_redrive_hook() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 5;
    config.settlementRedriveMs = 1;  // per-tick cadence (fast window asserts the hook fires repeatedly)
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);
    cell.start();

    // Enabled + not frozen: the hook fires with game ticks
    TEST_ASSERT(wait_until([&] { return cell.settlementRedriveCalls() >= 2; },
                           std::chrono::seconds(3)),
                "redrive hook fires each tick while enabled");
    const auto before_freeze = cell.settlementRedriveCalls();
    // Frozen ticks do not fire (simulation advancement paused: gameplay tick
    // and redrive stop together)
    cell.set_frozen(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // > tick window
    TEST_ASSERT(cell.settlementRedriveCalls() == before_freeze,
                "redrive hook stops while frozen");
    // Unfreeze resumes firing
    cell.set_frozen(false);
    TEST_ASSERT(wait_until(
                    [&] { return cell.settlementRedriveCalls() > before_freeze; },
                    std::chrono::seconds(3)),
                "redrive hook resumes after unfreeze");

    cell.stop();

    // Disabled (settlementRedriveMs = 0 = scan once on startup only): the hook
    // does not fire
    world_app::WorldAppConfig disabled;
    disabled.tickRateMs = 5;
    disabled.settlementRedriveMs = 0;
    world_app::CellApp cell_off(disabled);
    FakeEgress egress_off;
    cell_off.set_egress(&egress_off);
    cell_off.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    TEST_ASSERT(cell_off.settlementRedriveCalls() == 0,
                "redrive hook idle while disabled");
    cell_off.stop();
    return true;
}

// L108 recycle first slice: kernel revocation surface remove_space — the
// default Space refuses revocation, unknown spaces are idempotent 0, an
// occupied scene (with avatars) refuses revocation and keeps the route, and
// revoking after the space is vacated = remove the route + destroy the empty
// scene. In production the revocation surface is invoked by the 962 listener
// in the pre-tick pump context (kernel thread); this case drives it in the
// same context via the post-tick hook (same discipline — the test thread never
// touches kernel state).
bool test_cell_kernel_remove_space() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);

    // Registration window before start: register space 7 + the revocation
    // surface semantics for default/unknown spaces
    const auto space7_scene = cell.add_space(7, second_space_descriptor());
    TEST_ASSERT(space7_scene != 0, "space 7 scene created");
    TEST_ASSERT(cell.remove_space(1) == 0, "default space refuses revoke");
    TEST_ASSERT(cell.remove_space(999) == 0, "unknown space idempotent no-op");
    TEST_ASSERT(
        cell.space_count() == 1 && cell.scene_id_of_space(7) == space7_scene,
        "routes intact (default route registers lazily at start)");

    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // Occupied refuses revocation: player in space 7 (post-tick tries the
    // revocation surface every tick, records the first result)
    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(51, 91, 7, 6001)),
                "create in space 7 accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(91) == 51; },
                           std::chrono::seconds(3)),
                "player bound in space 7");
    std::atomic<int> revoke_seen{0};  // 0 = revoke refused (occupied), non-zero = revoked scene id
    cell.set_post_tick([&](double) {
        const auto r = cell.remove_space(7);
        int expected = 0;
        revoke_seen.compare_exchange_strong(expected, static_cast<int>(r));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(120));  // > 5 ticks
    TEST_ASSERT(revoke_seen.load() == 0, "occupied space refuses revoke");
    TEST_ASSERT(cell.space_count() == 2, "route kept while occupied");

    // Vacate (cross-border back to the default space) -> revoke succeeds:
    // remove the route + destroy the empty scene (idempotent 0)
    TEST_ASSERT(cell.submitIntent(make_xborder_intent(51, 91, 1, 7)),
                "player vacates space 7 via border");
    TEST_ASSERT(wait_until([&] { return revoke_seen.load() != 0; },
                           std::chrono::seconds(3)),
                "revoke succeeds after vacate");
    TEST_ASSERT(revoke_seen.load() == static_cast<int>(space7_scene),
                "revoked scene id matches");
    TEST_ASSERT(cell.space_count() == 1, "route removed");
    TEST_ASSERT(cell.find_scene(space7_scene) == nullptr, "scene destroyed");

    cell.stop();
    return true;
}

// Pending-revoke retry surface (L108 occupancy-linkage slice):
// request_space_revoke only enqueues on the cross-thread surface; the gameLoop
// tick boundary retries — a revoke refused while occupied automatically
// succeeds once the player vacates across the border, with no second explicit
// call. The observation surface reads space_count via the post_tick hook
// (kernel thread); the test thread never touches kernel state (same discipline
// as the remove_space case).
bool test_cell_kernel_pending_revoke_retry() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);

    const auto space7_scene = cell.add_space(7, second_space_descriptor());
    TEST_ASSERT(space7_scene != 0, "space 7 scene created");
    TEST_ASSERT(!cell.request_space_revoke(1), "default space revoke refused");
    // Unknown space is accepted and enqueued (the cross-thread surface does
    // not read kernel state); consumption at the tick boundary drops it from
    // the table as "no route" — zeroed within the first tick after start
    TEST_ASSERT(cell.request_space_revoke(999), "unknown space id accepted");
    TEST_ASSERT(cell.pending_revoke_count() == 1, "pending holds unknown id");

    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    TEST_ASSERT(cell.pending_revoke_count() == 0, "unknown id discarded by drain");
    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(61, 71, 7, 7001)),
                "create in space 7 accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(71) == 61; },
                           std::chrono::seconds(3)),
                "player bound in space 7");

    TEST_ASSERT(cell.request_space_revoke(7), "occupied space revoke accepted");
    TEST_ASSERT(!cell.request_space_revoke(7), "duplicate revoke idempotent");
    TEST_ASSERT(cell.pending_revoke_count() == 1, "one pending revoke");

    std::atomic<int> route_count{-1};
    cell.set_post_tick([&](double) {
        route_count.store(static_cast<int>(cell.space_count()));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // > 5 ticks
    TEST_ASSERT(route_count.load() == 2, "occupied keeps route under retry");
    TEST_ASSERT(cell.pending_revoke_count() == 1, "still pending while occupied");

    TEST_ASSERT(cell.submitIntent(make_xborder_intent(61, 71, 1, 7)),
                "player vacates space 7 via border");
    TEST_ASSERT(wait_until([&] { return route_count.load() == 1; },
                           std::chrono::seconds(3)),
                "pending retry removes route after vacate");
    TEST_ASSERT(cell.pending_revoke_count() == 0, "pending cleared on success");

    cell.stop();
    return true;
}

// Cancel-pending-revoke surface: World re-claim (962 ready=1 pushback) takes
// priority over a stale revocation — once a pending revoke on an occupied
// space is cancelled, vacating no longer triggers revocation and the route
// stays.
bool test_cell_kernel_cancel_space_revoke() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);

    TEST_ASSERT(cell.add_space(7, second_space_descriptor()) != 0, "space 7 created");
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(62, 72, 7, 7002)),
                "create in space 7 accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(72) == 62; },
                           std::chrono::seconds(3)),
                "player bound in space 7");

    TEST_ASSERT(cell.request_space_revoke(7), "revoke pending");
    TEST_ASSERT(cell.pending_revoke_count() == 1, "one pending before cancel");
    cell.cancel_space_revoke(7);
    TEST_ASSERT(cell.pending_revoke_count() == 0, "cancel clears pending");
    cell.cancel_space_revoke(7);  // repeated cancel = no-op, no crash, no rollback

    std::atomic<int> route_count{-1};
    cell.set_post_tick([&](double) {
        route_count.store(static_cast<int>(cell.space_count()));
    });
    TEST_ASSERT(cell.submitIntent(make_xborder_intent(62, 72, 1, 7)),
                "player vacates space 7 via border");
    std::this_thread::sleep_for(std::chrono::milliseconds(120));  // > 5 ticks
    TEST_ASSERT(route_count.load() == 2, "cancelled revoke keeps route after vacate");

    cell.stop();
    return true;
}

// L102 follow-up slice: declared Space x squad instance coexisting in one
// process. On the config.spaces declaration surface the full instance flow runs
// (create party -> join -> launch -> enter x3 -> start -> all kills -> settle
// and destroy): the instance temp Scene and the two Space scenes are distinct
// across three ID domains, the temp Scene does not occupy a Space route during
// its lifetime, and teardown only reclaims the temp Scene — the declared
// Space's route/scene/present spectators are untouched throughout. Kernel state
// (route count / instance binding / scene presence) is snapshotted in the
// kernel thread via the post_tick hook (same discipline as the remove_space
// case); protocol-surface assertions use FakeEgress downlink frames (source of
// truth).
bool test_declared_space_squad_flow_isolation() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    config.spaces = {{7, "aux"}};
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);

    // Kernel-thread observation surface: route count / instance-bound scene
    // (sticky) / scene presence
    std::atomic<std::uint64_t> party_hint{0};  // backfilled by the test thread from PARTY_RESULT
    std::atomic<std::size_t> route_count{0};
    std::atomic<std::uint64_t> instance_scene{0};  // most recently seen instance scene id
    std::atomic<bool> binding_alive{false};
    std::atomic<bool> instance_scene_present{false};
    cell.set_post_tick([&](double) {
        route_count.store(cell.space_count());
        const auto pid = party_hint.load(std::memory_order_acquire);
        const auto* binding = pid != 0
                                  ? cell.squadInstanceService()->find_by_party(pid)
                                  : nullptr;
        binding_alive.store(binding != nullptr, std::memory_order_release);
        if (binding != nullptr) {
            instance_scene.store(binding->scene_id, std::memory_order_release);
        }
        const auto scene = instance_scene.load(std::memory_order_acquire);
        instance_scene_present.store(scene != 0 && cell.find_scene(scene) != nullptr,
                                     std::memory_order_release);
    });

    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    TEST_ASSERT(route_count.load() == 2, "default plus declared space 7");
    const auto default_scene = cell.scene_id_of_space(1);
    const auto aux_scene = cell.scene_id_of_space(7);
    TEST_ASSERT(default_scene != 0 && aux_scene != 0 && default_scene != aux_scene,
                "declared route resolved");

    // Roster: three-player squad in the default space (77/78/79) + a
    // spectator in space 7 (88)
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(101, 77)), "leader spawn");
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(102, 78)), "member spawn");
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(103, 79)), "member spawn");
    TEST_ASSERT(cell.submitIntent(make_create_player_intent_in_space(900, 88, 7)),
                "observer spawn in declared space");
    TEST_ASSERT(wait_until([&] {
                    return cell.resolveIntentPlayer(77) == 101 &&
                           cell.resolveIntentPlayer(78) == 102 &&
                           cell.resolveIntentPlayer(79) == 103 &&
                           cell.resolveIntentPlayer(88) == 900;
                },
                           std::chrono::seconds(3)),
                "roster and observer bound");

    // Create party (leader 77): the server assigns party_id (contract 23
    // semantics)
    TEST_ASSERT(cell.submitIntent(make_squad_intent(
                    protocol::MessageType::PARTY_CREATE_REQUEST,
                    protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, 77),
                    77)),
                "party create accepted");
    TEST_ASSERT(wait_frame<protocol::PartyResult>(
                    egress,
                    [](const protocol::PartyResult& r, std::uint64_t s) {
                        return s == 77 &&
                               r.op == static_cast<std::int32_t>(
                                           protocol::SquadOp::PARTY_CREATE) &&
                               r.code == 0 && r.partyId != 0;
                    },
                    std::chrono::seconds(3)),
                "party created with server id");
    std::uint64_t party_id = 0;
    for (const auto& f : take_frames(egress, static_cast<std::uint16_t>(
                                                protocol::MessageType::PARTY_RESULT))) {
        const auto r = protocol::MessageCodec::decodeBody<protocol::PartyResult>(f.body);
        if (f.session_id == 77 &&
            r.op == static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
            r.code == 0) {
            party_id = r.partyId;
        }
    }
    TEST_ASSERT(party_id != 0, "party id parsed from downlink");
    party_hint.store(party_id, std::memory_order_release);

    // Join x2: members 78/79
    for (const auto session : {std::uint64_t{78}, std::uint64_t{79}}) {
        protocol::PartyJoinRequest join;
        join.partyId = party_id;
        TEST_ASSERT(cell.submitIntent(make_squad_intent(
                        protocol::MessageType::PARTY_JOIN_REQUEST,
                        protocol::MessageCodec::encode(join, session), session)),
                    "party join accepted");
        TEST_ASSERT(wait_frame<protocol::PartyResult>(
                        egress,
                        [&](const protocol::PartyResult& r, std::uint64_t s) {
                            return s == session &&
                                   r.op == static_cast<std::int32_t>(
                                               protocol::SquadOp::PARTY_JOIN) &&
                                   r.code == 0;
                        },
                        std::chrono::seconds(3)),
                    "party join acked");
    }

    // launch (mapId 0 = server default asset): the instance temp Scene is
    // self-built
    protocol::SquadLaunch launch;
    launch.partyId = party_id;
    TEST_ASSERT(cell.submitIntent(make_squad_intent(
                    protocol::MessageType::SQUAD_LAUNCH,
                    protocol::MessageCodec::encode(launch, 77), 77)),
                "squad launch accepted");
    TEST_ASSERT(wait_frame<protocol::SquadResult>(
                    egress,
                    [](const protocol::SquadResult& r, std::uint64_t s) {
                        return s == 77 &&
                               r.op == static_cast<std::int32_t>(
                                           protocol::SquadOp::SQUAD_LAUNCH) &&
                               r.code == 0;
                    },
                    std::chrono::seconds(3)),
                "squad launched");
    std::uint64_t launch_scene = 0;
    for (const auto& f : take_frames(egress, static_cast<std::uint16_t>(
                                                protocol::MessageType::SQUAD_RESULT))) {
        const auto r = protocol::MessageCodec::decodeBody<protocol::SquadResult>(f.body);
        if (f.session_id == 77 &&
            r.op == static_cast<std::int32_t>(protocol::SquadOp::SQUAD_LAUNCH) &&
            r.code == 0) {
            launch_scene = r.sceneId;
        }
    }
    TEST_ASSERT(wait_until([&] { return binding_alive.load(); },
                           std::chrono::seconds(3)),
                "instance binding visible to kernel-thread hook");
    const auto temp_scene = instance_scene.load();
    TEST_ASSERT(temp_scene != 0, "instance temp scene allocated");
    TEST_ASSERT(temp_scene != default_scene && temp_scene != aux_scene,
                "temp scene distinct from both space scenes (three id domains)");
    TEST_ASSERT(launch_scene == temp_scene, "wire scene id matches binding");
    TEST_ASSERT(route_count.load() == 2, "instance adds no space route");

    // enter x3 -> start -> Running (phase 3) with the first monster wave
    for (const auto session :
         {std::uint64_t{77}, std::uint64_t{78}, std::uint64_t{79}}) {
        protocol::SquadEnter enter;
        enter.partyId = party_id;
        TEST_ASSERT(cell.submitIntent(make_squad_intent(
                        protocol::MessageType::SQUAD_ENTER,
                        protocol::MessageCodec::encode(enter, session), session)),
                    "squad enter accepted");
        TEST_ASSERT(wait_frame<protocol::SquadResult>(
                        egress,
                        [&](const protocol::SquadResult& r, std::uint64_t s) {
                            return s == session &&
                                   r.op == static_cast<std::int32_t>(
                                               protocol::SquadOp::SQUAD_ENTER) &&
                                   r.code == 0;
                        },
                        std::chrono::seconds(3)),
                    "squad enter acked");
    }
    protocol::SquadStart start;
    start.partyId = party_id;
    TEST_ASSERT(cell.submitIntent(make_squad_intent(
                    protocol::MessageType::SQUAD_START,
                    protocol::MessageCodec::encode(start, 77), 77)),
                "squad start accepted");
    TEST_ASSERT(wait_frame<protocol::SquadResult>(
                    egress,
                    [](const protocol::SquadResult& r, std::uint64_t s) {
                        return s == 77 &&
                               r.op == static_cast<std::int32_t>(
                                           protocol::SquadOp::SQUAD_START) &&
                               r.code == 0;
                    },
                    std::chrono::seconds(3)),
                "squad start acked");
    std::set<std::uint64_t> monster_ids;  // frames are append-only: dedupe by id to collect the full wave
    TEST_ASSERT(wait_until(
                    [&] {
                        for (const auto& f :
                             take_frames(egress, static_cast<std::uint16_t>(
                                                      protocol::MessageType::SQUAD_STATE))) {
                            const auto st =
                                protocol::MessageCodec::decodeBody<protocol::SquadState>(
                                    f.body);
                            if (st.partyId == party_id && st.phase == 3) {
                                monster_ids.insert(st.monsters.begin(),
                                                   st.monsters.end());
                            }
                        }
                        return monster_ids.size() >= 3;
                    },
                    std::chrono::seconds(3)),
                "instance running with host wave");
    TEST_ASSERT(monster_ids.size() == 3, "host goal wave spawned");

    // Isolation surface during coexistence: routes unchanged, temp Scene
    // alive, the spectator served as usual yet receiving no instance traffic
    TEST_ASSERT(route_count.load() == 2, "routes intact while instance live");
    TEST_ASSERT(instance_scene_present.load(), "temp scene alive while running");
    TEST_ASSERT(cell.submitIntent(make_move_intent(900, 88)), "observer move accepted");
    TEST_ASSERT(wait_until([&] { return move_frame_count(egress, 88) >= 1; },
                           std::chrono::seconds(3)),
                "observer in declared space still served");
    {
        std::size_t squad_frames_on_observer = 0;
        std::lock_guard<std::mutex> lock(egress.mutex);
        for (const auto& f : egress.frames) {
            if (f.first != 88 || f.second.size() < sizeof(protocol::MessageHeader)) {
                continue;
            }
            const auto h = protocol::MessageCodec::parseHeader(f.second);
            const auto t = static_cast<protocol::MessageType>(h.type);
            if (t == protocol::MessageType::PARTY_RESULT ||
                t == protocol::MessageType::SQUAD_RESULT ||
                t == protocol::MessageType::SQUAD_STATE) {
                ++squad_frames_on_observer;
            }
        }
        TEST_ASSERT(squad_frames_on_observer == 0,
                    "instance traffic never reaches space 7 observer");
    }

    // All kills (three monsters) -> goal reached -> settle -> Destroyed final
    // state broadcast + binding released
    for (const auto monster : monster_ids) {
        protocol::SquadKill kill;
        kill.partyId = party_id;
        kill.monsterEntityId = monster;
        TEST_ASSERT(cell.submitIntent(make_squad_intent(
                        protocol::MessageType::SQUAD_KILL,
                        protocol::MessageCodec::encode(kill, 77), 77)),
                    "squad kill accepted");
        TEST_ASSERT(wait_frame<protocol::SquadResult>(
                        egress,
                        [&](const protocol::SquadResult& r, std::uint64_t s) {
                            return s == 77 &&
                                   r.op == static_cast<std::int32_t>(
                                               protocol::SquadOp::SQUAD_KILL) &&
                                   r.code == 0 && r.partyId == party_id;
                        },
                        std::chrono::seconds(3)),
                    "kill acked");
    }
    TEST_ASSERT(wait_frame<protocol::SquadState>(
                    egress,
                    [&](const protocol::SquadState& st, std::uint64_t) {
                        return st.partyId == party_id && st.phase == 7;
                    },
                    std::chrono::seconds(5)),
                "destroyed final state broadcast to party");
    TEST_ASSERT(wait_until([&] { return !binding_alive.load(); },
                           std::chrono::seconds(3)),
                "binding released after goal settle");
    TEST_ASSERT(wait_until([&] { return !instance_scene_present.load(); },
                           std::chrono::seconds(3)),
                "temp scene destroyed after settle (reclaimed)");

    // Recycle boundary: only the temp Scene is reclaimed — the declared
    // Space's route/scene/spectator stay as-is
    TEST_ASSERT(route_count.load() == 2, "declared space route untouched by teardown");
    TEST_ASSERT(cell.find_scene(aux_scene) != nullptr, "space 7 scene survives");
    TEST_ASSERT(cell.resolveIntentPlayer(88) == 900, "observer session intact");
    const auto observer_moves = move_frame_count(egress, 88);
    TEST_ASSERT(cell.submitIntent(make_move_intent(900, 88)),
                "observer move after settle accepted");
    TEST_ASSERT(wait_until([&] { return move_frame_count(egress, 88) > observer_moves; },
                           std::chrono::seconds(3)),
                "observer still live after instance teardown");

    cell.stop();
    return true;
}

// L100 follow-up slice, later wiring (batch-25 closing half): declared-name
// lookup + assignment (962) application-surface assembly — a declared Space
// keeps its declared name through the drop-route -> re-claim rebuild, never
// silently falling back to the space-<id> default name. Declared-name
// lookup/assembly is a pure config domain (no kernel state); the route drop
// and rebuild happen in post_tick (kernel-thread context) and read the scene
// name there — the test thread never touches kernel state.
bool test_declared_space_reassignment_keeps_name() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    config.spaces = {{7, "aux"}};
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);

    // Declared-name lookup surface: declared ids hit; default/unknown return
    // empty (the caller falls back to the default name)
    TEST_ASSERT(world_app::declared_space_name(config, 7) == "aux",
                "declared name resolved");
    TEST_ASSERT(world_app::declared_space_name(config, 1).empty(),
                "default space undeclared");
    TEST_ASSERT(world_app::declared_space_name(config, 99).empty(),
                "unknown space undeclared");

    // Assignment (962) application-surface assembly: the declared name is
    // kept; undeclared ids take the space-<id> default
    const auto desc7 =
        world_app::space_descriptor_for(
            config, 7, world_app::declared_space_name(config, 7));
    TEST_ASSERT(desc7.map_name == "aux", "assignment descriptor carries declared name");
    const auto desc99 =
        world_app::space_descriptor_for(
            config, 99, world_app::declared_space_name(config, 99));
    TEST_ASSERT(desc99.map_name == "space-99", "assignment descriptor default fallback");

    // Drop route -> re-claim (same shape as the 962 rebuild path): the rebuilt
    // scene's name is still the declared name (not the space-7 default).
    // Engine: revoke once, then rebuild from desc7 on the next tick.
    std::mutex rebuilt_mutex;
    std::string rebuilt_name;
    std::atomic<int> step{0};  // 0=pending revoke 1=revoked, awaiting rebuild 2=rebuilt
    cell.set_post_tick([&](double) {
        const int s = step.load();
        if (s == 0) {
            if (cell.scene_id_of_space(7) != cell.default_scene_id()) {
                const auto removed = cell.remove_space(7);
                if (removed != 0) {
                    step.store(1);
                }
                return;
            }
            return;  // unknown/backoff must read the default scene — the declared route has not materialized yet, wait for the tick
        }
        if (s == 1) {
            // Route removed (after remove, scene_id_of_space falls back to
            // the default scene); rebuild directly from the descriptor
            // assembled with the declared name (same shape as the 962
            // application surface).
            const auto sid = cell.add_space(7, desc7);
            auto* scene = cell.find_scene(sid);
            std::lock_guard<std::mutex> lock(rebuilt_mutex);
            rebuilt_name = scene ? scene->get_name() : "";
            step.store(2);
            return;
        }
        // s == 2: rebuilt, later ticks do nothing
    });
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    TEST_ASSERT(step.load() >= 1, "declared space revoked (empty scene)");
    TEST_ASSERT(wait_until([&] { return step.load() == 2; },
                           std::chrono::seconds(3)),
                "declared space re-added after revoke");
    {
        std::lock_guard<std::mutex> lock(rebuilt_mutex);
        TEST_ASSERT(rebuilt_name == "aux", "rebuilt scene keeps declared name");
    }

    cell.stop();
    return true;
}

// ---- L108 ID domain split: Space / Cell partition / executor process ----
//
// Assertions: Space ID is the route key (7), scene ID belongs to the world
// incremental domain (!= 7), and the executor process identity comes from
// config.cellId (42 here). The partition ID currently degrades to the scene id
// (one full-space Cell per Space), but is neither the Space ID nor the
// executor process ID. The registration window before start is legal
// (add_space can create a route first); however default_scene_id() /
// partition_id_of_space() are kernel-thread-context accessors (single-writer
// discipline) and after startup must be read inside the kernel thread via
// pre/post tick hooks — the unknown-space-falls-back-to-default-scene
// assertion must also be evaluated in kernel-thread context.
bool test_id_domains_are_separate() {
    world_app::WorldAppConfig config;
    config.cellId = 42;
    world_app::CellApp cell(config);

    // After startup, collect the facts needed for the fallback assertions in
    // kernel-thread context: the default scene is non-zero + unknown space 999
    // falls back to the default partition. Read them in the kernel thread via
    // the post_tick hook (single-writer discipline), avoiding a cross-thread
    // read of defaultSceneId_/spaceToScene_ by the test thread. The hook only
    // records facts without asserting (an assert failure cannot propagate out
    // of a void lambda); the test thread waits and judges uniformly.
    std::atomic<bool> fallback_seen{false};
    std::atomic<std::uint64_t> fallback_default{0};
    std::atomic<std::uint64_t> fallback_partition{0};
    cell.set_post_tick([&](double) {
        if (fallback_seen.load()) {
            return;
        }
        const auto default_id = cell.default_scene_id();
        if (default_id == 0) {
            return;  // default scene not materialized yet, wait for the next tick
        }
        fallback_default.store(default_id);
        fallback_partition.store(cell.partition_id_of_space(999));
        fallback_seen.store(true);
    });

    const auto space7_scene = cell.add_space(7, second_space_descriptor());
    TEST_ASSERT(space7_scene != 0, "space 7 route created");
    TEST_ASSERT(space7_scene != 7, "scene id independent of space id");

    TEST_ASSERT(cell.executor_id() == 42, "executor id from config.cellId");
    TEST_ASSERT(cell.partition_id_of_space(7) == space7_scene,
                "partition id follows scene (single full-space Cell today)");
    TEST_ASSERT(cell.partition_id_of_space(7) != 7,
                "partition id independent of space id");
    TEST_ASSERT(cell.partition_id_of_space(7) != cell.executor_id(),
                "partition id independent of executor id");
    cell.start();
    // Fallback assertions are collected in the post_tick kernel-thread context
    // (ensureDefaultScene materializes synchronously inside start(), so it is
    // evaluated on the first tick; wait_until replaces a fixed sleep — wait
    // only as long as the assertion needs).
    TEST_ASSERT(wait_until([&] { return fallback_seen.load(); },
                           std::chrono::seconds(3)),
                "unknown-space fallback observed in kernel thread");
    TEST_ASSERT(fallback_default.load() != 0,
                "default scene materialized after start");
    TEST_ASSERT(fallback_partition.load() == fallback_default.load(),
                "unknown space falls back to default partition");
    TEST_ASSERT(fallback_partition.load() != 0,
                "fallback partition is a real scene id");
    cell.stop();
    return true;
}

// Malformed intents (truncated frame header / valid header + truncated body)
// must not blow up the kernel tick — drain consumes intent by intent and drops
// the bad ones (already dequeued, not blocking the queue); good intents in the
// same and later ticks execute normally. A bad intent gets no deferred ack
// (acceptance already succeeded; the execution surface drops it): the
// requester converges by the timeout contract.
bool test_cell_kernel_malformed_intent_drained() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 1000;
    world_app::CellApp cell(config);
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // first-tick settle

    // Bad one: whole-frame garbage (parseHeader rejects immediately)
    world_app::IntentEnvelope garbage_frame;
    garbage_frame.type = protocol::MessageType::CELL_CREATE_ENTITY;
    garbage_frame.frame = {'n', 'o', 't', ' ', 'j', 's', 'o', 'n'};
    garbage_frame.session_id = 88;
    TEST_ASSERT(cell.submitIntent(std::move(garbage_frame)), "garbage frame queued");

    // Bad two: valid header + corrupted body (blows up only in decodeBody)
    auto corrupted = make_create_player_intent(999, 88);
    for (std::size_t i = sizeof(protocol::MessageHeader); i < corrupted.frame.size(); ++i) {
        corrupted.frame[i] = 0x7a;
    }
    TEST_ASSERT(cell.submitIntent(std::move(corrupted)), "corrupt body queued");

    // Good: a later player intent in the same tick must still take effect
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(43, 89)), "good queued");
    TEST_ASSERT(cell.pendingIntentCount() == 3, "three intents queued");

    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(89) == 43; },
                           std::chrono::seconds(5)),
                "good intent executed despite bad ones");
    TEST_ASSERT(cell.pendingIntentCount() == 0, "bad intents consumed, not stuck");

    // Acceptance surface not polluted: later good intents still execute
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(44, 90)),
                "accepts again after malformed batch");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(90) == 44; },
                           std::chrono::seconds(5)),
                "later intent executed");
    cell.stop();
    return true;
}

// Session takeover (D10 case 4, the single authoritative data writer): when
// the same player re-logs and takes over, the old session is revoked —
// simulation input/settlement on the old session id no longer resolve to the
// player (only the new session may write). The old session id resolves to 0
// via resolveIntentPlayer (the intent-consumption surface drops old-session
// input); the new session id resolves normally.
bool test_cell_relogin_supersedes_old_session() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));  // first-tick settle

    // First login: session 77 bound to player 42 (Avatar enters the default
    // scene)
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(42, 77)), "first login accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(77) == 42; },
                           std::chrono::seconds(3)),
                "first session bound");

    // Takeover: same player 42 with new session 88 (old gateway still alive,
    // old session not detached) — after takeover old session 77 is revoked:
    // new session 88 lands in the table and resolves, the old session id
    // resolves to 0
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(42, 88)), "relogin accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(88) == 42; },
                           std::chrono::seconds(3)),
                "new session bound at tick");
    TEST_ASSERT(cell.resolveIntentPlayer(77) == 0,
                "superseded session no longer resolves (old writes blocked)");

    // Takeover is idempotent: the same player takes over once more (session
    // 99) — the now-old session 88 is revoked too; the single-active-session
    // invariant holds
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(42, 99)), "re-relogin accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(99) == 42; },
                           std::chrono::seconds(3)),
                "third session bound");
    TEST_ASSERT(cell.resolveIntentPlayer(88) == 0 && cell.resolveIntentPlayer(77) == 0,
                "all superseded sessions unresolvable");

    cell.stop();
    return true;
}

bool test_cell_session_id_reuse_cross_player() {
    world_app::WorldAppConfig config;
    config.tickRateMs = 20;
    world_app::CellApp cell(config);
    FakeEgress egress;
    cell.set_egress(&egress);
    cell.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));  // first-tick settle

    // First login: session 77 bound to player 42 (Avatar enters the default
    // scene)
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(42, 77)), "first login accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(77) == 42; },
                           std::chrono::seconds(3)),
                "first session bound");

    // Session id reuse (gateway restart resets to base and re-sends old ids):
    // player 43 takes the same id 77 — the old owner 42's session row is
    // revoked (create_session id collision), and the old owner's Avatar leaves
    // the scene (after the row removal, find_by_player can no longer find 42
    // and cannot take the existing takeover-dequeue path, so it must leave in
    // place, otherwise 42's re-login deadlocks on repeated Scene::enter
    // rejections).
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(43, 77)), "reuse accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(77) == 43; },
                           std::chrono::seconds(3)),
                "reused id now resolves to new player");
    auto* scene = cell.find_scene(cell.default_scene_id());
    TEST_ASSERT(scene != nullptr &&
                    scene->get_avatar(apollo::game::core::PlayerId(42)) == nullptr,
                "evicted player's avatar left the scene (not orphaned)");

    // The revoked player 42 re-logs with a fresh id: no longer deadlocked by
    // the stale Avatar, the new Avatar can enter the scene
    TEST_ASSERT(cell.submitIntent(make_create_player_intent(42, 55)), "re-login accepted");
    TEST_ASSERT(wait_until([&] { return cell.resolveIntentPlayer(55) == 42; },
                           std::chrono::seconds(3)),
                "evicted player re-establishes session");
    scene = cell.find_scene(cell.default_scene_id());
    TEST_ASSERT(scene != nullptr &&
                    scene->get_avatar(apollo::game::core::PlayerId(42)) != nullptr,
                "re-login avatar enters the scene");

    cell.stop();
    return true;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);  // on abort, block buffering swallows lines and misleads fault localization (orders_tests pitfall ledger)
    int passed = 0;
    int failed = 0;

    struct Case {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"cell_kernel_gate_and_tick_execution", test_cell_kernel_gate_and_tick_execution},
        {"cell_kernel_overload_backpressure", test_cell_kernel_overload_backpressure},
        {"cell_kernel_shutdown_tail_scan", test_cell_kernel_shutdown_tail_scan},
        {"cell_kernel_malformed_intent_drained", test_cell_kernel_malformed_intent_drained},
        {"cell_kernel_two_instances_isolated", test_cell_kernel_two_instances_isolated},
        {"cell_kernel_multi_space_routing_and_isolation",
         test_cell_kernel_multi_space_routing_and_isolation},
        {"cell_kernel_cross_space_transfer", test_cell_kernel_cross_space_transfer},
        {"cell_kernel_unknown_space_falls_back_to_default",
         test_cell_kernel_unknown_space_falls_back_to_default},
        {"config_declared_spaces", test_config_declared_spaces},
        {"cell_kernel_freeze_face", test_cell_kernel_freeze_face},
        {"cell_settlement_redrive_hook", test_cell_settlement_redrive_hook},
        {"cell_kernel_remove_space", test_cell_kernel_remove_space},
        {"cell_kernel_pending_revoke_retry", test_cell_kernel_pending_revoke_retry},
        {"cell_kernel_cancel_space_revoke", test_cell_kernel_cancel_space_revoke},
        {"declared_space_squad_flow_isolation", test_declared_space_squad_flow_isolation},
        {"declared_space_reassignment_keeps_name",
         test_declared_space_reassignment_keeps_name},
        {"id_domains_are_separate", test_id_domains_are_separate},
        {"cell_relogin_supersedes_old_session", test_cell_relogin_supersedes_old_session},
        {"cell_session_id_reuse_cross_player", test_cell_session_id_reuse_cross_player},
    };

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

    std::cout << "CellAppTests: " << passed << " passed, " << failed << " failed" << std::endl;
    return failed == 0 ? 0 : 1;
}
