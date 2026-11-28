// Scene × AttrSyncManager AOI event-wiring tests (attribute-sync §4.1, 2026-10-14 batch).
//
// Coverage:
//   - registration surface for existing entities/avatars after attach (spawn before attach /
//     spawn + enter after attach)
//   - AOI Enter/Sync first sight → ViewerState creation + snapshot frame (deltas filled with
//     all current values, batch 8)
//   - AOI Leave → ViewerState recycling
//   - in-view movement (Sync) does not re-trigger; leaving and re-entering view → rebuild +
//     fresh first sight
//   - after detach, AOI events no longer drive the manager
//   - set_attribute after first sight → a delta frame from collect (end-to-end path)
//
// Spatial layout: default SceneAoi(0,0,1,20) = 1x1 grid + radius 20;
//   A(1,1,0) and B(2,1,0) see each other; A moves to (100,1,0) and leaves the view.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/game/attrsync/attr_domain.hpp"
#include "apollo/game/attrsync/attr_sync_manager.hpp"
#include "apollo/game/core/entity.hpp"
#include "apollo/game/cell/avatar.hpp"
#include "apollo/game/world/scene.hpp"

using namespace apollo::game::attrsync;
using apollo::game::core::EntityId;
using apollo::game::core::PlayerId;
using apollo::game::cell::Avatar;
using apollo::game::cell::AvatarPtr;
using apollo::game::world::Scene;

namespace {

constexpr std::uint64_t kEntityA = 7001;
constexpr std::uint64_t kEntityB = 7002;

AvatarPtr make_avatar(std::uint64_t player, std::uint64_t entity) {
    return std::make_shared<Avatar>(PlayerId(player), EntityId(entity),
                                    "p" + std::to_string(player));
}

std::shared_ptr<apollo::game::core::Entity> make_entity(std::uint64_t id) {
    return std::make_shared<apollo::game::core::Entity>(EntityId(id), "NPC");
}

}  // namespace

// ── registration surface ──────────────────────────────────────────────────

TEST(SceneAttrSyncWiring, AttachRegistersExistingEntities) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.spawn_entity(make_entity(9001));
    scene.spawn_entity(make_entity(9002));

    scene.attach_attrsync(mgr);

    EXPECT_TRUE(scene.attrsync_attached());
    EXPECT_TRUE(mgr.has_entity(9001));
    EXPECT_TRUE(mgr.has_entity(9002));
}

TEST(SceneAttrSyncWiring, SpawnAfterAttachRegisters) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);

    scene.spawn_entity(make_entity(9003));

    EXPECT_TRUE(mgr.has_entity(9003));
}

// ── first sight and mutual visibility ─────────────────────────────────────

TEST(SceneAttrSyncWiring, AvatarEnterBuildsMutualViewerStates) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);

    // A enters first: no existing entities, no events.
    EXPECT_TRUE(scene.enter(make_avatar(1, kEntityA), {1.0f, 1.0f, 0.0f}));
    // B enters within A's radius: Sync(B,A) + Enter(A,B) = first sight on both sides.
    EXPECT_TRUE(scene.enter(make_avatar(2, kEntityB), {2.0f, 1.0f, 0.0f}));

    EXPECT_TRUE(mgr.has_viewer(kEntityA, kEntityB));  // A can see B
    EXPECT_TRUE(mgr.has_viewer(kEntityB, kEntityA));  // B can see A

    // One frame per direction (an entity with no attributes yields an empty first-sight frame;
    // the snapshot marker surface is covered by the next case).
    auto frames = scene.drain_attrsync_frames();
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_NE(frames[0].entity_id, frames[1].entity_id);
    EXPECT_TRUE(scene.drain_attrsync_frames().empty());
}

TEST(SceneAttrSyncWiring, FirstSightFramesCarrySubjectIds) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);

    EXPECT_TRUE(scene.enter(make_avatar(1, kEntityA), {1.0f, 1.0f, 0.0f}));
    mgr.set_attribute(kEntityA, 1, 100);  // A's attribute (registration is automatic on enter)
    EXPECT_TRUE(scene.enter(make_avatar(2, kEntityB), {2.0f, 1.0f, 0.0f}));

    auto frames = scene.drain_attrsync_frames();
    // Event order: Sync(B,A) → frame(entity=A); Enter(A,B) → frame(entity=B).
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[0].entity_id, kEntityA);
    // A has an attribute → first-sight snapshot frame: payload carries all current values
    // (landed by the §3.3 assembly batch).
    EXPECT_TRUE(frames[0].is_snapshot);
    ASSERT_EQ(frames[0].deltas.size(), 1u);
    EXPECT_EQ(frames[0].deltas[0].attr_id, 1u);
    EXPECT_EQ(frames[0].deltas[0].value, 100);
    EXPECT_EQ(frames[1].entity_id, kEntityB);  // B had no attributes on entry → empty frame
    EXPECT_FALSE(frames[1].is_snapshot);
}

// ── Leave recycling ────────────────────────────────────────────────────────

TEST(SceneAttrSyncWiring, LeaveSceneRecyclesViewerStates) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);
    scene.enter(make_avatar(1, kEntityA), {1.0f, 1.0f, 0.0f});
    scene.enter(make_avatar(2, kEntityB), {2.0f, 1.0f, 0.0f});
    static_cast<void>(scene.drain_attrsync_frames());
    ASSERT_TRUE(mgr.has_viewer(kEntityA, kEntityB));

    EXPECT_TRUE(scene.leave(PlayerId(2)));

    EXPECT_FALSE(mgr.has_viewer(kEntityA, kEntityB));
    EXPECT_FALSE(mgr.has_viewer(kEntityB, kEntityA));
    // Leaving emits no new frame (the destroy-message sending surface is left at P3-2).
    EXPECT_TRUE(scene.drain_attrsync_frames().empty());
}

// ── in-view movement does not trigger protocol ────────────────────────────

TEST(SceneAttrSyncWiring, MoveWithinViewDoesNotResnapshot) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);
    scene.enter(make_avatar(1, kEntityA), {1.0f, 1.0f, 0.0f});
    scene.enter(make_avatar(2, kEntityB), {2.0f, 1.0f, 0.0f});
    static_cast<void>(scene.drain_attrsync_frames());

    scene.aoi().move(EntityId(kEntityA), {3.0f, 2.0f, 0.0f});

    EXPECT_TRUE(mgr.has_viewer(kEntityA, kEntityB));  // still mutually visible
    EXPECT_TRUE(scene.drain_attrsync_frames().empty());  // Sync does not trigger
}

// ── out-of-view recycling + rebuild on re-entry ───────────────────────────

TEST(SceneAttrSyncWiring, MoveOutOfViewThenBackResnapshots) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);
    scene.enter(make_avatar(1, kEntityA), {1.0f, 1.0f, 0.0f});
    scene.enter(make_avatar(2, kEntityB), {2.0f, 1.0f, 0.0f});
    static_cast<void>(scene.drain_attrsync_frames());

    scene.aoi().move(EntityId(kEntityA), {100.0f, 1.0f, 0.0f});  // beyond radius 20
    EXPECT_FALSE(mgr.has_viewer(kEntityA, kEntityB));
    EXPECT_FALSE(mgr.has_viewer(kEntityB, kEntityA));
    EXPECT_TRUE(scene.drain_attrsync_frames().empty());

    scene.aoi().move(EntityId(kEntityA), {1.5f, 1.0f, 0.0f});  // back within B's radius
    EXPECT_TRUE(mgr.has_viewer(kEntityA, kEntityB));
    EXPECT_TRUE(mgr.has_viewer(kEntityB, kEntityA));
    EXPECT_EQ(scene.drain_attrsync_frames().size(), 2u);  // mutual fresh first sight
}

// ── detach stops the wiring ───────────────────────────────────────────────

TEST(SceneAttrSyncWiring, DetachStopsWiring) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);
    scene.enter(make_avatar(1, kEntityA), {1.0f, 1.0f, 0.0f});
    scene.detach_attrsync();

    EXPECT_FALSE(scene.attrsync_attached());
    EXPECT_TRUE(scene.enter(make_avatar(2, kEntityB), {2.0f, 1.0f, 0.0f}));
    EXPECT_FALSE(mgr.has_viewer(kEntityA, kEntityB));
    EXPECT_FALSE(mgr.has_viewer(kEntityB, kEntityA));
}

// ── delta end-to-end after first sight ────────────────────────────────────

TEST(SceneAttrSyncWiring, DeltaFlowsAfterFirstSight) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);
    scene.enter(make_avatar(1, kEntityA), {1.0f, 1.0f, 0.0f});
    mgr.set_attribute(kEntityA, 1, 100);  // A already has an attribute before first sight
    scene.enter(make_avatar(2, kEntityB), {2.0f, 1.0f, 0.0f});
    // First sight: snapshot-marker frame + acked advanced to world_seq=1.
    static_cast<void>(scene.drain_attrsync_frames());

    mgr.set_attribute(kEntityA, 2, 200);  // new change after first sight → delta

    auto frames = mgr.collect(kEntityB, kEntityA);  // A's attribute delta from B's viewpoint
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_FALSE(frames[0].is_snapshot);
    ASSERT_EQ(frames[0].deltas.size(), 1u);
    EXPECT_EQ(frames[0].deltas[0].attr_id, 2u);
    EXPECT_EQ(frames[0].deltas[0].value, 200);
}

// ── domain projection end-to-end (§2.2) ───────────────────────────────────

TEST(SceneAttrSyncWiring, FirstSightHidesSelfDomainFromOther) {
    AttrSyncManager mgr;
    Scene scene(1u, "s");
    scene.attach_attrsync(mgr);

    EXPECT_TRUE(scene.enter(make_avatar(1, kEntityA), {1.0f, 1.0f, 0.0f}));
    mgr.set_attribute(kEntityA, 9, 777);
    mgr.set_attr_domain(kEntityA, 9, AttrDomain::kSelf);
    EXPECT_TRUE(scene.enter(make_avatar(2, kEntityB), {2.0f, 1.0f, 0.0f}));

    auto frames = scene.drain_attrsync_frames();
    // Event order: Sync(B,A) → frame(entity=A); B cannot see A's SELF-domain attribute.
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[0].entity_id, kEntityA);
    EXPECT_TRUE(frames[0].is_snapshot);
    EXPECT_TRUE(frames[0].deltas.empty());  // snapshot payload pruned by domain
    EXPECT_EQ(frames[1].entity_id, kEntityB);
}
