// Attribute-sync per-viewer delta pipeline tests.
// Covers ChangeHistory, ViewerAttrState, AttrDelta encoding, delta computation.
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "apollo/game/attrsync/attr_domain.hpp"
#include "apollo/game/attrsync/change_history.hpp"
#include "apollo/game/attrsync/viewer_attr_state.hpp"
#include "apollo/game/attrsync/attr_delta.hpp"
#include "apollo/game/attrsync/delta_builder.hpp"
#include "apollo/game/attrsync/entity_attrs.hpp"

using namespace apollo::game::attrsync;

// ── ChangeHistory ────────────────────────────────────────────────

TEST(ChangeHistory, AppendIncrementsSeq) {
    ChangeHistory hist(16);
    hist.append(1, 100);
    hist.append(2, 200);
    EXPECT_EQ(hist.world_seq(), 2u);
}

TEST(ChangeHistory, AppendStoresValue) {
    ChangeHistory hist(16);
    hist.append(1, 100);
    auto entries = hist.entries_since(0);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].attr_id, 1u);
    EXPECT_EQ(entries[0].value, 100);
    EXPECT_EQ(entries[0].seq, 1u);
}

TEST(ChangeHistory, RingOverwrite) {
    ChangeHistory hist(4);
    hist.append(1, 10);
    hist.append(2, 20);
    hist.append(3, 30);
    hist.append(4, 40);
    hist.append(5, 50);  // overwrites seq=1
    EXPECT_EQ(hist.world_seq(), 5u);
    // entries_since(0) should return all 5 (ring holds last 4 + current)
    auto entries = hist.entries_since(0);
    EXPECT_EQ(entries.size(), 4u);  // ring capacity = 4
}

TEST(ChangeHistory, EntriesSince) {
    ChangeHistory hist(16);
    hist.append(1, 100);  // seq=1
    hist.append(2, 200);  // seq=2
    hist.append(3, 300);  // seq=3
    auto entries = hist.entries_since(1);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].seq, 2u);
    EXPECT_EQ(entries[1].seq, 3u);
}

TEST(ChangeHistory, EntriesSinceEmpty) {
    ChangeHistory hist(16);
    hist.append(1, 100);
    auto entries = hist.entries_since(1);
    EXPECT_TRUE(entries.empty());
}

TEST(ChangeHistory, LastWriteWins) {
    ChangeHistory hist(16);
    hist.append(1, 100);  // seq=1
    hist.append(1, 200);  // seq=2 (same attr)
    auto entries = hist.entries_since(0);
    ASSERT_EQ(entries.size(), 2u);
    // Both entries present; delta builder handles last-write-wins
    EXPECT_EQ(entries[0].value, 100);
    EXPECT_EQ(entries[1].value, 200);
}

// ── ViewerAttrState ───────────────────────────────────────────────

TEST(ViewerAttrState, SetGetAckedSeq) {
    ViewerAttrState state;
    state.set_acked(42, 10);
    EXPECT_EQ(state.acked_seq(42), 10u);
}

TEST(ViewerAttrState, DefaultZero) {
    ViewerAttrState state;
    EXPECT_EQ(state.acked_seq(99), 0u);
}

TEST(ViewerAttrState, MultipleEntities) {
    ViewerAttrState state;
    state.set_acked(1, 100);
    state.set_acked(2, 200);
    EXPECT_EQ(state.acked_seq(1), 100u);
    EXPECT_EQ(state.acked_seq(2), 200u);
}

// ── AttrDelta encoding ────────────────────────────────────────────

TEST(AttrDelta, EncodeDecodeRoundtrip) {
    AttrDelta delta;
    delta.attr_id = 42;
    delta.value = 12345;
    delta.change_n = 3;

    auto encoded = delta.encode();
    auto decoded = AttrDelta::decode(encoded);

    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->attr_id, 42u);
    EXPECT_EQ(decoded->value, 12345);
    EXPECT_EQ(decoded->change_n, 3u);
}

TEST(AttrDelta, EncodeDecodeNegativeValue) {
    AttrDelta delta;
    delta.attr_id = 1;
    delta.value = -100;
    delta.change_n = 1;

    auto encoded = delta.encode();
    auto decoded = AttrDelta::decode(encoded);

    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->value, -100);
}

TEST(AttrDelta, EncodeDecodeZero) {
    AttrDelta delta;
    delta.attr_id = 0;
    delta.value = 0;
    delta.change_n = 0;

    auto encoded = delta.encode();
    auto decoded = AttrDelta::decode(encoded);

    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->attr_id, 0u);
    EXPECT_EQ(decoded->value, 0);
    EXPECT_EQ(decoded->change_n, 0u);
}

TEST(AttrDelta, DecodeEmptyFails) {
    auto decoded = AttrDelta::decode({});
    EXPECT_FALSE(decoded.has_value());
}

// ── DeltaBuilder ──────────────────────────────────────────────────

TEST(DeltaBuilder, BuildDeltaFromHistory) {
    EntityAttrs attrs(42);
    attrs.set(1, 100);  // seq=1
    attrs.set(2, 200);  // seq=2
    attrs.set(1, 150);  // seq=3 (overwrite attr 1)

    ViewerAttrState viewer;
    viewer.set_acked(42, 1);  // viewer has seen seq=1

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_EQ(frame.entity_id, 42u);
    EXPECT_EQ(frame.base_seq, 1u);
    // Should contain seq 2 and 3 (last-write-wins: attr 1 appears once with value 150)
    EXPECT_FALSE(frame.deltas.empty());
}

TEST(DeltaBuilder, EmptyDeltaWhenCaughtUp) {
    EntityAttrs attrs(42);
    attrs.set(1, 100);  // seq=1

    ViewerAttrState viewer;
    viewer.set_acked(42, 1);  // viewer caught up

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.deltas.empty());
}

TEST(DeltaBuilder, SnapshotWhenHistoryExhausted) {
    EntityAttrs attrs(42, /*history_capacity=*/3);
    attrs.set(1, 10);   // seq=1
    attrs.set(2, 20);   // seq=2
    attrs.set(3, 30);   // seq=3
    attrs.set(4, 40);   // seq=4 (overwrites seq=1)
    attrs.set(5, 50);   // seq=5 (overwrites seq=2)

    ViewerAttrState viewer;
    viewer.set_acked(42, 1);  // viewer stuck at seq=1, ring holds seq 3-5 only

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    // world_seq(5) - acked_seq(1) = 4 > capacity(3) → snapshot
    EXPECT_TRUE(frame.is_snapshot);
}

TEST(DeltaBuilder, SnapshotOnEnter) {
    EntityAttrs attrs(42);
    attrs.set(1, 100);
    attrs.set(2, 200);

    ViewerAttrState viewer;
    // viewer at seq=0 (never seen this entity)

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    // First view should be snapshot
    EXPECT_TRUE(frame.is_snapshot);
}

// ── DeltaBuilder snapshot payload assembly (§3.3) ──────────────────

TEST(DeltaBuilder, SnapshotCarriesAllValues) {
    EntityAttrs attrs(42);
    attrs.set(1, 100);
    attrs.set(2, 200);
    attrs.set(3, 300);

    ViewerAttrState viewer;
    // viewer has never seen it (acked=0, world_seq=3 > 0 → snapshot path)

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    // Snapshot payload = all current values (no domain clipping; domain projection is left to the contract batch)
    ASSERT_EQ(frame.deltas.size(), 3u);
    // verify one by one after sorting by attr_id
    std::sort(frame.deltas.begin(), frame.deltas.end(),
              [](const AttrDelta& a, const AttrDelta& b) {
                  return a.attr_id < b.attr_id;
              });
    EXPECT_EQ(frame.deltas[0].attr_id, 1u);
    EXPECT_EQ(frame.deltas[0].value, 100);
    EXPECT_EQ(frame.deltas[1].attr_id, 2u);
    EXPECT_EQ(frame.deltas[1].value, 200);
    EXPECT_EQ(frame.deltas[2].attr_id, 3u);
    EXPECT_EQ(frame.deltas[2].value, 300);
}

TEST(DeltaBuilder, SnapshotAfterHistoryExhaustionCarriesValues) {
    EntityAttrs attrs(42, /*history_capacity=*/3);
    attrs.set(1, 10);   // seq=1 (pushed out of the ring)
    attrs.set(2, 20);   // seq=2 (pushed out of the ring)
    attrs.set(3, 30);   // seq=3
    attrs.set(4, 40);   // seq=4
    attrs.set(5, 50);   // seq=5

    ViewerAttrState viewer;
    viewer.set_acked(42, 1);  // too far behind → history cannot cover it → snapshot

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    // Payload contains all current values (including the latest values of evicted attrs 1/2)
    ASSERT_EQ(frame.deltas.size(), 5u);
    std::sort(frame.deltas.begin(), frame.deltas.end(),
              [](const AttrDelta& a, const AttrDelta& b) {
                  return a.attr_id < b.attr_id;
              });
    EXPECT_EQ(frame.deltas[0].value, 10);  // attr 1 is still 10 (the last write)
    EXPECT_EQ(frame.deltas[1].value, 20);
    EXPECT_EQ(frame.deltas[2].value, 30);
    EXPECT_EQ(frame.deltas[3].value, 40);
    EXPECT_EQ(frame.deltas[4].value, 50);
}

TEST(DeltaBuilder, SnapshotLatestValueWins) {
    EntityAttrs attrs(42);
    attrs.set(1, 100);
    attrs.set(1, 250);  // repeated writes to the same attr → snapshot takes the final value

    ViewerAttrState viewer;

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    ASSERT_EQ(frame.deltas.size(), 1u);
    EXPECT_EQ(frame.deltas[0].attr_id, 1u);
    EXPECT_EQ(frame.deltas[0].value, 250);
}

TEST(DeltaBuilder, SnapshotThenDelta) {
    EntityAttrs attrs(42);
    attrs.set(1, 100);

    ViewerAttrState viewer;  // acked=0 → snapshot
    DeltaBuilder builder;
    auto snap = builder.build(42, 999, attrs, viewer);
    EXPECT_TRUE(snap.is_snapshot);
    ASSERT_EQ(snap.deltas.size(), 1u);

    // The snapshot itself advances progress (the peer is brought up to the current seq)
    viewer.set_acked(42, attrs.history().world_seq());
    attrs.clear_dirty();

    // Subsequent changes take the delta path
    attrs.set(2, 200);
    auto delta = builder.build(42, 999, attrs, viewer);
    EXPECT_FALSE(delta.is_snapshot);
    ASSERT_EQ(delta.deltas.size(), 1u);
    EXPECT_EQ(delta.deltas[0].attr_id, 2u);
    EXPECT_EQ(delta.deltas[0].value, 200);
}

// ── DeltaBuilder domain projection (§2.2) ─────────────────────────

TEST(DeltaBuilder, SelfDomainHiddenFromOtherViewer) {
    EntityAttrs attrs(42);
    attrs.set(9, 777);
    attrs.set_domain(9, AttrDomain::kSelf);  // visible only to the owner

    ViewerAttrState viewer;  // viewer 999 ≠ entity 42
    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    EXPECT_TRUE(frame.deltas.empty());  // all clipped by domain projection
    EXPECT_EQ(frame.base_seq, attrs.history().world_seq());  // progress still advances
}

TEST(DeltaBuilder, SelfDomainVisibleToOwner) {
    EntityAttrs attrs(42);
    attrs.set(9, 777);
    attrs.set_domain(9, AttrDomain::kSelf);

    ViewerAttrState viewer;
    DeltaBuilder builder;
    auto frame = builder.build(42, 42, attrs, viewer);  // owner sees its own attrs

    EXPECT_TRUE(frame.is_snapshot);
    ASSERT_EQ(frame.deltas.size(), 1u);
    EXPECT_EQ(frame.deltas[0].attr_id, 9u);
    EXPECT_EQ(frame.deltas[0].value, 777);
}

TEST(DeltaBuilder, PublicDomainVisibleByDefault) {
    // Undeclared domain = kPublic: visible to any tracked viewer
    EntityAttrs attrs(42);
    attrs.set(1, 100);

    ViewerAttrState viewer;
    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    ASSERT_EQ(frame.deltas.size(), 1u);
}

TEST(DeltaBuilder, WorldDomainVisibleLikePublic) {
    EntityAttrs attrs(42);
    attrs.set(3, 300);
    attrs.set_domain(3, AttrDomain::kWorld);

    ViewerAttrState viewer;
    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    ASSERT_EQ(frame.deltas.size(), 1u);
    EXPECT_EQ(frame.deltas[0].value, 300);
}

TEST(DeltaBuilder, TeamDomainHiddenWithoutGate) {
    EntityAttrs attrs(42);
    attrs.set(5, 500);
    attrs.set_domain(5, AttrDomain::kTeam);

    ViewerAttrState viewer;
    DeltaBuilder builder;  // no group gate → team/guild domains are invisible by default
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    EXPECT_TRUE(frame.deltas.empty());
}

TEST(DeltaBuilder, TeamDomainVisibleThroughGate) {
    EntityAttrs attrs(42);
    attrs.set(5, 500);
    attrs.set_domain(5, AttrDomain::kTeam);

    ViewerAttrState viewer;
    DeltaBuilder builder;
    builder.set_group_gate([](std::uint64_t /*viewer*/, std::uint64_t /*entity*/,
                              AttrDomain domain) {
        return domain == AttrDomain::kTeam;  // treat as teammate
    });
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    ASSERT_EQ(frame.deltas.size(), 1u);
    EXPECT_EQ(frame.deltas[0].attr_id, 5u);
    EXPECT_EQ(frame.deltas[0].value, 500);
}

TEST(DeltaBuilder, DeltaPathRespectsDomain) {
    EntityAttrs attrs(42);
    attrs.set(1, 100);

    ViewerAttrState viewer;  // viewer 999
    DeltaBuilder builder;
    auto snap = builder.build(42, 999, attrs, viewer);
    ASSERT_TRUE(snap.is_snapshot);
    viewer.set_acked(42, attrs.history().world_seq());

    attrs.set_domain(9, AttrDomain::kSelf);
    attrs.set(2, 200);  // public
    attrs.set(9, 777);  // self-only

    auto delta = builder.build(42, 999, attrs, viewer);
    EXPECT_FALSE(delta.is_snapshot);
    ASSERT_EQ(delta.deltas.size(), 1u);  // after domain clipping only attr 2 remains
    EXPECT_EQ(delta.deltas[0].attr_id, 2u);

    // From the owner's perspective the same batch of changes includes attr 9
    ViewerAttrState owner;
    owner.set_acked(42, snap.base_seq);
    auto owner_delta = builder.build(42, 42, attrs, owner);
    EXPECT_FALSE(owner_delta.is_snapshot);
    ASSERT_EQ(owner_delta.deltas.size(), 2u);
}

TEST(DeltaBuilder, ExhaustedHistorySnapshotAlsoFiltered) {
    EntityAttrs attrs(42, /*history_capacity=*/2);
    attrs.set(1, 10);
    attrs.set(9, 90);
    attrs.set(2, 20);
    attrs.set(3, 30);
    attrs.set_domain(9, AttrDomain::kSelf);

    ViewerAttrState viewer;  // acked=0 → snapshot (history cannot cover it either)
    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);

    EXPECT_TRUE(frame.is_snapshot);
    ASSERT_EQ(frame.deltas.size(), 3u);  // attrs 1/2/3, no self-domain attr 9
    std::sort(frame.deltas.begin(), frame.deltas.end(),
              [](const AttrDelta& a, const AttrDelta& b) {
                  return a.attr_id < b.attr_id;
              });
    EXPECT_EQ(frame.deltas[0].attr_id, 1u);
    EXPECT_EQ(frame.deltas[1].attr_id, 2u);
    EXPECT_EQ(frame.deltas[2].attr_id, 3u);
}

// ── slice composite type (attribute-sync §2.2 mechanism layer; §3.4 order-preserving exception) ──
// Composite id discipline: slot 0 = container length slot ((0<<16)|base = the base itself), data slots
// 1..max; the high 16 bits of wire attr_id hold the slot (§7.1). The declaration surface
// (slice_count/slice_type) belongs to the contract batch — this group anchors only the mechanism:
// granularity, validation, shrink end state, and the grow-before-write wire order.

TEST(SliceContainer, LenWriteReadAndHistoryEntry) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 16);
    ASSERT_TRUE(attrs.is_slice(7));
    EXPECT_EQ(attrs.slice_max_slots(7), 16u);
    EXPECT_EQ(attrs.slice_len(7), 0u);  // declared but no length set = 0

    attrs.set_slice_len(7, 3);
    EXPECT_EQ(attrs.slice_len(7), 3u);
    EXPECT_EQ(attrs.get(7), 3);  // the length slot is the base itself (naturally carried by snapshots/reads)

    // A length change is a sync op: entered into history (composite id = base, value = new length)
    auto entries = attrs.history().entries_since(0);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].attr_id, 7u);
    EXPECT_EQ(entries[0].value, 3);
}

TEST(SliceContainer, LenAboveMaxRejected) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 4);
    attrs.set_slice_len(7, 5);  // > max is rejected
    EXPECT_EQ(attrs.slice_len(7), 0u);
    EXPECT_TRUE(attrs.history().entries_since(0).empty());
}

TEST(SliceContainer, DirectBaseWriteRejected) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 4);
    attrs.set(7, 999);  // direct base write bypasses the shrink-coordination discipline → rejected
    EXPECT_EQ(attrs.get(7), 0);
    EXPECT_TRUE(attrs.history().entries_since(0).empty());
    EXPECT_EQ(attrs.dirty_count(), 0u);

    attrs.set_slice_len(7, 1);  // the front-door write still works
    EXPECT_EQ(attrs.get(7), 1);
}

TEST(SliceContainer, SlotGranularWriteAndDirty) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 8);
    attrs.set_slice_len(7, 2);
    attrs.clear_dirty();

    attrs.set_slot(7, 2, 42);
    EXPECT_EQ(attrs.get_slot(7, 2), 42);
    EXPECT_EQ(attrs.get_slot(7, 1), 0);  // other slots untouched (slot is the sync unit granularity)

    // Composite ids enter history: high 16 bits slot, low 16 bits base (§7.1 wire form).
    // set_slice_len itself also enters history (length = a synced attribute) — entries[0]
    // is the length slot (the base itself), entries[1] is the slot write.
    const std::uint32_t slot2 = EntityAttrs::slice_slot_id(7, 2);
    auto entries = attrs.history().entries_since(0);
    ASSERT_EQ(entries.size(), 2u);
    EXPECT_EQ(entries[0].attr_id, 7u);
    EXPECT_EQ(entries[0].value, 2);
    EXPECT_EQ(entries[1].attr_id, slot2);
    EXPECT_EQ(entries[1].value, 42);
    EXPECT_TRUE(attrs.is_dirty(slot2));
    EXPECT_FALSE(attrs.is_dirty(EntityAttrs::slice_slot_id(7, 1)));
}

TEST(SliceContainer, SlotWriteValidation) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 8);
    attrs.set_slice_len(7, 2);

    attrs.set_slot(7, 3, 99);   // out of range (slot > len) rejected
    attrs.set_slot(7, 0, 99);   // slot 0 = the length slot; the front door is set_slice_len
    attrs.set_slot(8, 1, 99);   // undeclared container rejected
    EXPECT_EQ(attrs.get_slot(7, 3), 0);
    EXPECT_EQ(attrs.get_slot(7, 0), 2);  // slot 0 reads through = the length slot (set_slice_len set 2)
    EXPECT_EQ(attrs.get_slot(8, 1), 0);
    EXPECT_EQ(attrs.history().entries_since(0).size(), 1u);  // only the set_slice_len entry
}

TEST(SliceContainer, ShrinkErasesDeadSlotValues) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 8);
    attrs.set_slice_len(7, 3);
    attrs.set_slot(7, 1, 11);
    attrs.set_slot(7, 2, 22);
    attrs.set_slot(7, 3, 33);

    attrs.set_slice_len(7, 1);  // shrink is final: out-of-range slot values are erased (snapshots carry no dead slots)
    EXPECT_EQ(attrs.get_slot(7, 2), 0);
    EXPECT_EQ(attrs.get_slot(7, 3), 0);
    EXPECT_EQ(attrs.values().count(EntityAttrs::slice_slot_id(7, 2)), 0u);
    EXPECT_EQ(attrs.values().count(EntityAttrs::slice_slot_id(7, 3)), 0u);
    EXPECT_EQ(attrs.values().count(EntityAttrs::slice_slot_id(7, 1)), 1u);
}

TEST(SliceContainer, CoordDecomposeAndDomainFallback) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 4);
    attrs.set_domain(7, AttrDomain::kSelf);

    const auto coord = attrs.slice_coord(EntityAttrs::slice_slot_id(7, 2));
    ASSERT_TRUE(coord.has_value());
    EXPECT_EQ(coord->base, 7u);
    EXPECT_EQ(coord->slot, 2u);

    // the length slot is the base itself (slot 0)
    const auto len_coord = attrs.slice_coord(7);
    ASSERT_TRUE(len_coord.has_value());
    EXPECT_EQ(len_coord->slot, 0u);

    EXPECT_FALSE(attrs.slice_coord(EntityAttrs::slice_slot_id(9, 2)).has_value());
    EXPECT_FALSE(attrs.slice_coord(9).has_value());

    // slot inherits the base's domain (§2.2 domains are declared per attribute, slots follow the base)
    EXPECT_EQ(attrs.domain(EntityAttrs::slice_slot_id(7, 2)), AttrDomain::kSelf);
    EXPECT_EQ(attrs.domain(EntityAttrs::slice_slot_id(7, 0)), AttrDomain::kSelf);
}

// ── DeltaBuilder × slice: grow-before-write wire order + shrink dead-slot filtering ──

TEST(DeltaBuilder, SliceDeltaLenBeforeSlots) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 8);
    attrs.set_slice_len(7, 3);   // seq1 the length
    attrs.set_slot(7, 1, 11);    // seq2
    attrs.set_slot(7, 2, 22);    // seq3

    ViewerAttrState viewer;      // acked=0 → the snapshot path
    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);
    ASSERT_TRUE(frame.is_snapshot);
    // Snapshot order = attr_id ascending = [length (base), slot1, slot2] (grow before writing slots)
    ASSERT_EQ(frame.deltas.size(), 3u);
    EXPECT_EQ(frame.deltas[0].attr_id, 7u);
    EXPECT_EQ(frame.deltas[0].value, 3);
    EXPECT_EQ(frame.deltas[1].attr_id, EntityAttrs::slice_slot_id(7, 1));
    EXPECT_EQ(frame.deltas[1].value, 11);
    EXPECT_EQ(frame.deltas[2].attr_id, EntityAttrs::slice_slot_id(7, 2));

    // the delta path follows the same order (slot 3 written on the next tick)
    attrs.set_slot(7, 3, 33);
    viewer.set_acked(42, attrs.history().world_seq());
    attrs.set_slice_len(7, 4);   // grow first
    attrs.set_slot(7, 3, 33);    // then the slot write
    auto delta = builder.build(42, 999, attrs, viewer);
    ASSERT_FALSE(delta.is_snapshot);
    ASSERT_EQ(delta.deltas.size(), 2u);
    EXPECT_EQ(delta.deltas[0].attr_id, 7u);                              // the length arrives first
    EXPECT_EQ(delta.deltas[0].value, 4);
    EXPECT_EQ(delta.deltas[1].attr_id, EntityAttrs::slice_slot_id(7, 3));
}

TEST(DeltaBuilder, SliceDeltaShrinkDropsDeadSlotEntries) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 8);
    attrs.set_slice_len(7, 3);
    attrs.set_slot(7, 1, 11);
    ViewerAttrState viewer;
    viewer.set_acked(42, attrs.history().world_seq());  // the prior state is confirmed

    // Same batch: slot 3 is written first (len=3 was legal at the time), then shrunk to 1 —
    // shrinking past = a dead slot; the downstream face drops dead-slot entries (otherwise
    // the client would receive length 1 followed by an out-of-range slot write).
    attrs.set_slot(7, 3, 33);
    attrs.set_slice_len(7, 1);

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);
    ASSERT_FALSE(frame.is_snapshot);
    ASSERT_EQ(frame.deltas.size(), 1u);
    EXPECT_EQ(frame.deltas[0].attr_id, 7u);   // only the final length value
    EXPECT_EQ(frame.deltas[0].value, 1);
}

TEST(DeltaBuilder, SliceDeltaPerSlotLastWriteWins) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 8);
    attrs.set_slice_len(7, 2);
    ViewerAttrState viewer;
    viewer.set_acked(42, attrs.history().world_seq());

    attrs.set_slot(7, 2, 10);
    attrs.set_slot(7, 2, 20);   // same-tick same-slot merge: last-write-wins + count

    DeltaBuilder builder;
    auto frame = builder.build(42, 999, attrs, viewer);
    ASSERT_FALSE(frame.is_snapshot);
    ASSERT_EQ(frame.deltas.size(), 1u);
    EXPECT_EQ(frame.deltas[0].attr_id, EntityAttrs::slice_slot_id(7, 2));
    EXPECT_EQ(frame.deltas[0].value, 20);
    EXPECT_EQ(frame.deltas[0].change_n, 2u);
}

TEST(DeltaBuilder, SliceDomainHiddenFromOtherViewer) {
    EntityAttrs attrs(42);
    attrs.declare_slice(7, 8);
    attrs.set_domain(7, AttrDomain::kSelf);  // slots inherit the base's domain
    attrs.set_slice_len(7, 2);
    attrs.set_slot(7, 1, 11);

    ViewerAttrState other;
    ViewerAttrState owner;
    owner.set_acked(42, 0);
    DeltaBuilder builder;

    auto for_other = builder.build(42, 999, attrs, other);
    ASSERT_TRUE(for_other.is_snapshot);
    EXPECT_TRUE(for_other.deltas.empty());  // length and slots are all hidden with the base domain

    auto for_owner = builder.build(42, 42, attrs, owner);
    ASSERT_TRUE(for_owner.is_snapshot);
    EXPECT_EQ(for_owner.deltas.size(), 2u);
}
