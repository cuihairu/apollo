// World execution position-projection publishing face e2e (L115 position-projection first slice; contract 968):
//   registry watermark adjudication (pure table, no network): first projection accepted (version advances) -> duplicate projection
//   idempotently ignored (version == watermark) -> out-of-order old projection rejected (version < watermark) -> new projection replaces (re-
//   claim) -> release tombstone matching watermark erases (idempotent -- repeated tombstone does nothing) -> out-of-order tombstone rejected
//   (does not erase new ownership) -> tombstone without claim rejected -> invalid frame rejected (world/space absent, claim version
//   0, ready/cell_id mismatched) -> multiple Worlds with same Space independent by composite key;
//   e2e (real link): login registration face (968 acceptance assembled with the face) + World publishing client (pumped on this
//   thread) -- claim projection lands in directory -> new version replaces -> tombstone erases -> client disconnect/restart
//   (kUp transition full mirror replay) directory recovers idempotently at same version.
// Assertion source of truth: PositionProjectionRegistry state + adjudication counters (logs don't count).
// Directly compiles the real seam factory implementation (login_service_register_tests convention); server self-pumps
// (M1ServiceRegisterServer has a built-in 10ms pump thread), this thread pumps the publisher.
// On Windows the link TCP foundation is not in this batch, so the test body is a no-op.
#include "login/m1_service_register_server.hpp"
#include "login/position_projection_registry.hpp"
#include "login/service_registry.hpp"
#include "world_app/m1_projection_client.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#ifndef APOLLO_TEST_ROUTE_JSON
#define APOLLO_TEST_ROUTE_JSON ""
#endif

namespace {

using login::PositionProjectionRegistry;
using login::ProjectionVerdict;
using login::SpacePositionProjection;
using world_app::M1PositionProjectionClient;
using world_app::M1PositionProjectionConfig;
using world_app::makeM1PositionProjectionClient;

// Cross-platform: failure counters defined for both states (constant 0 on Windows no-op -- shared main exit).
int g_failures = 0;

#if !defined(_WIN32)

#define TEST_ASSERT(cond, msg)                                                     \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cout << "FAIL: " << (msg) << " (" << #cond << ") at "             \
                      << __LINE__ << std::endl;                                    \
            ++g_failures;                                                          \
            return false;                                                          \
        }                                                                          \
    } while (0)

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

//==============================================================================
// Part A: registry watermark adjudication (pure table, no network)
//==============================================================================

// First projection accepted (version advances, entry inserted + watermark recorded)
bool test_registry_first_claim_applied() {
    PositionProjectionRegistry r;
    SpacePositionProjection p;
    p.world_id = 1;
    p.space_id = 501;
    p.cell_id = 21;
    p.assignment_version = 1;
    p.topology_version = 1;
    p.management_epoch = 3;
    p.ready = true;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kApplied,
                "first claim applied");
    const auto* e = r.find_projection(1, 501);
    TEST_ASSERT(e != nullptr, "entry recorded");
    TEST_ASSERT(e->cell_id == 21 && e->assignment_version == 1
                    && e->management_epoch == 3 && e->ready,
                "claim fields recorded");
    TEST_ASSERT(e->topology_version == 1,
                "topology version carried (registry does not adjudicate it)");
    TEST_ASSERT(r.applied_total() == 1 && r.projection_count() == 1,
                "one applied one entry");
    return true;
}

// Duplicate projection (version == watermark) idempotently ignored -- entry unchanged
bool test_registry_repeat_idempotent() {
    PositionProjectionRegistry r;
    SpacePositionProjection p;
    p.world_id = 1;
    p.space_id = 501;
    p.cell_id = 21;
    p.assignment_version = 1;
    p.ready = true;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kApplied,
                "first claim applied");
    TEST_ASSERT(r.apply_projection(p, now_ms()) ==
                    ProjectionVerdict::kIdempotentIgnored,
                "repeat ignored");
    const auto* e = r.find_projection(1, 501);
    TEST_ASSERT(e != nullptr && e->cell_id == 21, "entry unchanged");
    TEST_ASSERT(r.idempotent_total() == 1 && r.applied_total() == 1,
                "counters split applied vs idempotent");
    return true;
}

// Out-of-order old projection (version < watermark) rejected -- does not overwrite new ownership
bool test_registry_stale_claim_rejected() {
    PositionProjectionRegistry r;
    SpacePositionProjection v1;
    v1.world_id = 1;
    v1.space_id = 501;
    v1.cell_id = 21;
    v1.assignment_version = 1;
    v1.ready = true;
    TEST_ASSERT(r.apply_projection(v1, now_ms()) == ProjectionVerdict::kApplied,
                "v1 applied");
    SpacePositionProjection v2 = v1;
    v2.cell_id = 22;
    v2.assignment_version = 2;
    TEST_ASSERT(r.apply_projection(v2, now_ms()) == ProjectionVerdict::kApplied,
                "v2 (re-claim) applied");
    TEST_ASSERT(r.apply_projection(v1, now_ms()) == ProjectionVerdict::kStaleRejected,
                "stale v1 rejected");
    const auto* e = r.find_projection(1, 501);
    TEST_ASSERT(e != nullptr && e->cell_id == 22 && e->assignment_version == 2,
                "v2 ownership kept");
    TEST_ASSERT(r.stale_total() == 1, "stale counted");
    return true;
}

// Release tombstone matching watermark erases; repeated tombstone idempotent; out-of-order tombstone does not erase new ownership
bool test_registry_tombstone_rules() {
    PositionProjectionRegistry r;
    SpacePositionProjection claim;
    claim.world_id = 1;
    claim.space_id = 501;
    claim.cell_id = 21;
    claim.assignment_version = 1;
    claim.ready = true;
    TEST_ASSERT(r.apply_projection(claim, now_ms()) == ProjectionVerdict::kApplied,
                "claim applied");
    SpacePositionProjection tomb = claim;
    tomb.cell_id = 0;
    tomb.ready = false;
    TEST_ASSERT(r.apply_projection(tomb, now_ms()) == ProjectionVerdict::kTombstoned,
                "tombstone at watermark erases");
    TEST_ASSERT(r.find_projection(1, 501) == nullptr, "entry erased");
    TEST_ASSERT(r.apply_projection(tomb, now_ms()) == ProjectionVerdict::kTombstoned,
                "duplicate tombstone idempotent");
    TEST_ASSERT(r.tombstoned_total() == 2, "both tombstones counted");
    // Out-of-order tombstone: after re-claim (v2), an old tombstone (v1) must not erase new ownership
    SpacePositionProjection reclaim = claim;
    reclaim.cell_id = 22;
    reclaim.assignment_version = 2;
    TEST_ASSERT(r.apply_projection(reclaim, now_ms()) == ProjectionVerdict::kApplied,
                "re-claim applied");
    TEST_ASSERT(r.apply_projection(tomb, now_ms()) == ProjectionVerdict::kStaleRejected,
                "stale tombstone rejected");
    const auto* e = r.find_projection(1, 501);
    TEST_ASSERT(e != nullptr && e->cell_id == 22, "new claim intact");
    // Tombstone without claim (watermark 0) rejected -- release with no claim seen = replay divergence, refuse to guess
    SpacePositionProjection ghost = claim;
    ghost.space_id = 999;
    ghost.cell_id = 0;
    ghost.ready = false;
    TEST_ASSERT(r.apply_projection(ghost, now_ms()) == ProjectionVerdict::kStaleRejected,
                "tombstone without claim rejected");
    TEST_ASSERT(r.find_projection(1, 999) == nullptr, "no ghost entry");
    return true;
}

// Invalid frame: world/space absent, claim version 0, ready/cell_id mismatched
bool test_registry_invalid_rejected() {
    PositionProjectionRegistry r;
    SpacePositionProjection p;
    p.world_id = 1;
    p.space_id = 501;
    p.cell_id = 21;
    p.assignment_version = 1;
    p.ready = true;
    p.world_id = 0;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kInvalidRejected,
                "world_id 0 rejected");
    p.world_id = 1;
    p.space_id = 0;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kInvalidRejected,
                "space_id 0 rejected");
    p.space_id = 501;
    p.assignment_version = 0;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kInvalidRejected,
                "claim version 0 rejected");
    p.assignment_version = 1;
    p.cell_id = 0;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kInvalidRejected,
                "cell 0 with ready 1 rejected");
    p.cell_id = 21;
    p.ready = false;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kInvalidRejected,
                "cell nonzero with ready 0 rejected");
    TEST_ASSERT(r.invalid_total() == 5 && r.projection_count() == 0,
                "nothing recorded");
    return true;
}

// Multiple Worlds with the same Space independent by composite key
bool test_registry_multi_world_keys() {
    PositionProjectionRegistry r;
    SpacePositionProjection a;
    a.world_id = 1;
    a.space_id = 501;
    a.cell_id = 21;
    a.assignment_version = 1;
    a.ready = true;
    TEST_ASSERT(r.apply_projection(a, now_ms()) == ProjectionVerdict::kApplied,
                "world 1 applied");
    SpacePositionProjection b = a;
    b.world_id = 2;
    b.cell_id = 22;
    TEST_ASSERT(r.apply_projection(b, now_ms()) == ProjectionVerdict::kApplied,
                "world 2 applied");
    TEST_ASSERT(r.projection_count() == 2, "two entries");
    const auto* ea = r.find_projection(1, 501);
    const auto* eb = r.find_projection(2, 501);
    TEST_ASSERT(ea && eb && ea->cell_id == 21 && eb->cell_id == 22,
                "keys independent");
    return true;
}

// Topology version is a carrier field (L120 topology producer wiring): doesn't participate in watermark adjudication -- a later
// claim with a lower topology version is still accepted (if topology were adjudicated it would be "old layout message rejected"; here it visibly isn't), 0 =
// undeclared is legitimately accepted (before the first change after first start/restart).
bool test_registry_topology_carried_not_adjudicated() {
    PositionProjectionRegistry r;
    SpacePositionProjection p;
    p.world_id = 1;
    p.space_id = 501;
    p.cell_id = 21;
    p.assignment_version = 1;
    p.topology_version = 0;  // undeclared
    p.ready = true;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kApplied,
                "undeclared topology (0) applied");
    const auto* e = r.find_projection(1, 501);
    TEST_ASSERT(e != nullptr && e->topology_version == 0,
                "undeclared topology recorded");
    // Re-claim with high topology (5) -> accepted with watermark advance, topology refreshed
    p.assignment_version = 2;
    p.topology_version = 5;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kApplied,
                "re-claim with topology applied");
    const auto* f = r.find_projection(1, 501);
    TEST_ASSERT(f != nullptr && f->assignment_version == 2
                    && f->topology_version == 5,
                "topology refreshed with advancing version");
    // Lower topology (1 < 5) + higher ownership version: carrier field doesn't adjudicate, doesn't trigger old-layout rejection
    p.assignment_version = 3;
    p.topology_version = 1;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kApplied,
                "lower topology not rejected (carried, not adjudicated)");
    const auto* g = r.find_projection(1, 501);
    TEST_ASSERT(g != nullptr && g->assignment_version == 3
                    && g->topology_version == 1,
                "lower topology carried (no old-layout rejection)");
    return true;
}

// cell endpoint (L122 gateway direct endpoint discovery face) is a carrier field: doesn't participate in watermark adjudication -- carried along
// with the ownership fact, claim refreshes the endpoint, re-claim swaps the endpoint, empty endpoint (cell did not declare listening) is accepted.
bool test_registry_endpoint_carried_not_adjudicated() {
    PositionProjectionRegistry r;
    SpacePositionProjection p;
    p.world_id = 1;
    p.space_id = 501;
    p.cell_id = 21;
    p.assignment_version = 1;
    p.cell_host = "10.0.0.5";
    p.cell_port = 9200;
    p.ready = true;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kApplied,
                "claim with endpoint applied");
    const auto* e = r.find_projection(1, 501);
    TEST_ASSERT(e != nullptr && e->cell_host == "10.0.0.5" && e->cell_port == 9200,
                "endpoint recorded with claim");
    // Re-claim with different cell -> endpoint refreshed
    p.assignment_version = 2;
    p.cell_id = 22;
    p.cell_host = "10.0.0.6";
    p.cell_port = 9201;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kApplied,
                "re-claim with new endpoint applied");
    const auto* f = r.find_projection(1, 501);
    TEST_ASSERT(f != nullptr && f->cell_host == "10.0.0.6" && f->cell_port == 9201,
                "endpoint refreshed on re-claim");
    // Re-claim with empty endpoint (cell did not declare listening) -> accepted, endpoint cleared (carrier field doesn't reject)
    p.assignment_version = 3;
    p.cell_id = 23;
    p.cell_host.clear();
    p.cell_port = 0;
    TEST_ASSERT(r.apply_projection(p, now_ms()) == ProjectionVerdict::kApplied,
                "re-claim with empty endpoint applied (carried, not adjudicated)");
    const auto* g = r.find_projection(1, 501);
    TEST_ASSERT(g != nullptr && g->cell_host.empty() && g->cell_port == 0,
                "empty endpoint carried (no endpoint adjudication)");
    return true;
}

//==============================================================================
// Part B: real-link e2e (login registration face 968 acceptance + World publishing client)
//==============================================================================

struct LoginEnd {
    login::ServiceRegistry registry;
    PositionProjectionRegistry projections;
    std::unique_ptr<login::M1ServiceRegisterServer> server;

    bool start() {
        login::M1ServiceRegisterConfig config;
        config.host = "127.0.0.1";
        config.port = 0;
        config.route_json = APOLLO_TEST_ROUTE_JSON;
        server = login::makeM1ServiceRegisterServer(std::move(config), &registry,
                                                    &projections);
        return server && server->start() && server->listenPort() != 0;
    }
};

std::unique_ptr<M1PositionProjectionClient> make_client(std::uint16_t port,
                                                        std::int32_t world_id) {
    M1PositionProjectionConfig config;
    config.login_host = "127.0.0.1";
    config.login_port = port;
    config.world_id = world_id;
    config.route_json = APOLLO_TEST_ROUTE_JSON;
    config.self_name = "world-proj-" + std::to_string(world_id);
    auto client = makeM1PositionProjectionClient(std::move(config));
    return client->start() ? std::move(client) : nullptr;
}

// Pump the publisher until the predicate holds (server self-pumps; this thread drives the publisher on a 2ms tick -- the 968 frame
// crosses the wire from the client pump, directory acceptance happens on a server pump tick).
template <typename Pred>
bool wait_for(M1PositionProjectionClient& client, Pred pred,
              int timeout_ms = 5000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        client.pump(now_ms());
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

// claim projection lands in directory -> new version replaces -> tombstone erases
bool test_e2e_projection_lifecycle() {
    LoginEnd login_end;
    TEST_ASSERT(login_end.start(), "login face starts");
    auto client = make_client(login_end.server->listenPort(), 1);
    TEST_ASSERT(client != nullptr, "publisher starts");
    TEST_ASSERT(wait_for(*client, [&] { return client->linkUp(); }),
                "publisher link up");

    // claim: journal row A in committed state pushed to directory (topology_version = layout generation carried with the frame,
    // L120 topology producer wiring; cell_host/cell_port = owning cell M1 endpoint carried with the frame,
    // L122 gateway direct endpoint discovery face)
    client->publish(501, 21, 1, 1, 3, "10.0.0.5", 9200, true);
    TEST_ASSERT(wait_for(*client, [&] {
                    const auto* e = login_end.projections.find_projection(1, 501);
                    return e != nullptr && e->cell_id == 21;
                }),
                "claim projected into directory");
    const auto* e = login_end.projections.find_projection(1, 501);
    TEST_ASSERT(e->assignment_version == 1 && e->management_epoch == 3 && e->ready,
                "claim fields land");
    TEST_ASSERT(e->topology_version == 1, "topology version carried (claim)");
    TEST_ASSERT(e->cell_host == "10.0.0.5" && e->cell_port == 9200,
                "cell endpoint carried (claim)");
    TEST_ASSERT(login_end.projections.applied_total() == 1, "one applied");

    // Re-claim: version advances and replaces (layout generation advances globally -- carries 2; endpoint refreshed with new ownership)
    client->publish(501, 22, 2, 2, 3, "10.0.0.6", 9201, true);
    TEST_ASSERT(wait_for(*client, [&] {
                    const auto* f = login_end.projections.find_projection(1, 501);
                    return f != nullptr && f->cell_id == 22;
                }),
                "re-claim replaces entry");
    const auto* f = login_end.projections.find_projection(1, 501);
    TEST_ASSERT(f->topology_version == 2, "topology version advances (re-claim)");
    TEST_ASSERT(f->cell_host == "10.0.0.6" && f->cell_port == 9201,
                "cell endpoint refreshed (re-claim)");

    // Release tombstone: directory erases (layout generation 3 carried with the tombstone frame; endpoint empty/0)
    client->publish(501, 0, 2, 3, 3, "", 0, false);
    TEST_ASSERT(wait_for(*client,
                         [&] { return login_end.projections.find_projection(1, 501) == nullptr; }),
                "tombstone erases directory entry");
    TEST_ASSERT(login_end.projections.tombstoned_total() == 1,
                "tombstone counted");
    client->stop();
    return true;
}

// Disconnect/restart: full mirror replay on kUp transition -- directory idempotently recovers the entry at the same version
bool test_e2e_reconnect_replays_mirror() {
    LoginEnd login_end;
    TEST_ASSERT(login_end.start(), "login face starts");
    auto client = make_client(login_end.server->listenPort(), 7);
    TEST_ASSERT(client != nullptr, "publisher starts");
    TEST_ASSERT(wait_for(*client, [&] { return client->linkUp(); }),
                "first link up");
    client->publish(502, 31, 1, 4, 5, "10.0.0.7", 9202, true);
    TEST_ASSERT(wait_for(*client, [&] {
                    const auto* e = login_end.projections.find_projection(7, 502);
                    return e != nullptr && e->cell_id == 31;
                }),
                "claim lands");
    const auto applied_before = login_end.projections.applied_total();

    // Client disconnect/restart (new LinkManager, mirror retained): kUp replays the full view -- directory
    // idempotently ignores at the same version (entry kept as-is, no double-accounting of applied).
    client->stop();
    TEST_ASSERT(client->start(), "publisher restarts");
    TEST_ASSERT(wait_for(*client, [&] { return client->linkUp(); }),
                "reconnect up");
    TEST_ASSERT(wait_for(*client, [&] { return client->state().replays >= 2; }),
                "mirror replayed on kUp");
    const auto* e = login_end.projections.find_projection(7, 502);
    TEST_ASSERT(e != nullptr && e->cell_id == 31 && e->assignment_version == 1,
                "entry survives replay");
    TEST_ASSERT(e != nullptr && e->cell_host == "10.0.0.7" && e->cell_port == 9202,
                "cell endpoint survives replay (mirror carries endpoint)");
    TEST_ASSERT(login_end.projections.applied_total() == applied_before,
                "replay idempotent (no double bookkeeping)");
    client->stop();
    return true;
}

#endif // !_WIN32

} // namespace

int main() {
    int passed = 0, total = 0;
    auto run = [&](const char* name, bool (*fn)()) {
        std::cout << "== " << name << " ==" << std::endl;
        ++total;
        if (fn()) { ++passed; std::cout << "  PASSED" << std::endl; }
    };
#ifndef _WIN32
    run("registry_first_claim_applied", test_registry_first_claim_applied);
    run("registry_repeat_idempotent", test_registry_repeat_idempotent);
    run("registry_stale_claim_rejected", test_registry_stale_claim_rejected);
    run("registry_tombstone_rules", test_registry_tombstone_rules);
    run("registry_invalid_rejected", test_registry_invalid_rejected);
    run("registry_multi_world_keys", test_registry_multi_world_keys);
    run("registry_topology_carried_not_adjudicated",
        test_registry_topology_carried_not_adjudicated);
    run("registry_endpoint_carried_not_adjudicated",
        test_registry_endpoint_carried_not_adjudicated);
    run("e2e_projection_lifecycle", test_e2e_projection_lifecycle);
    run("e2e_reconnect_replays_mirror", test_e2e_reconnect_replays_mirror);
#endif
    std::cout << "=== Results: " << passed << "/" << total << " passed ==="
              << std::endl;
    return g_failures == 0 ? 0 : 1;
}
