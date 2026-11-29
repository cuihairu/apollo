// C++ property sync tests (dispatch: port the Lua property_sync suite).
// Case-for-case port of modules/script/lua/property_sync/
// property_sync_tests.lua — the case names, write sequences, tick timing,
// and error-prefix assertions are the semantic spec; both implementations
// must stay green on the same matrix (semantic drift lock).
//
// Port note: Lua's `set("hp", nil)` misuse sub-assertion has no C++ analog
// — the typed Value API makes a nil property write unrepresentable at
// compile time (the tradeoff doc's "type safety moved forward" gain).
#include "apollo/property_sync/property_sync.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

using namespace apollo::property_sync;

namespace {

// ---- tiny assert helpers mirroring the Lua suite's fail-fast style ----

std::string& g_case_name() {
    static std::string name;
    return name;
}

std::int64_t iv(const Value& v) { return std::get<std::int64_t>(v); }
std::string sv(const Value& v) { return std::get<std::string>(v); }
const Rows& rows_of(const PropValue& v) { return std::get<Rows>(v); }
const Value& field(const Row& row, const std::string& name) {
    return row.at(name);
}

// ---- shared schema (identical to the Lua suite's SCHEMA_SPEC) ----

SchemaSpec schema_spec() {
    SchemaSpec spec;
    spec.buckets["fast"] = {2};
    spec.buckets["slow"] = {4};
    spec.props["hp"] = {"cell_public", "fast", true, false, {}};
    spec.props["pos"] = {"cell_public", "fast", false, false, {}};
    spec.props["gold"] = {"own_client", "normal", true, true, {}};
    spec.props["title"] = {"other_client", "slow", true, false, {}};
    spec.props["dbnote"] = {"base_public", "normal", true, true, {}};
    spec.props["secret"] = {"private", "normal", true, false, {}};
    spec.props["skills"] = {"cell_public", "slow", true, false,
                            {"id", "level"}};
    return spec;
}

// World with the three standard observers (alice own / bob other / base).
struct ObservedWorld {
    Sync sync;
    Entity& e1;

    ObservedWorld()
        : sync(define_schema(schema_spec())), e1(make_and_observe()) {}

    Entity& make_and_observe() {
        std::map<std::string, PropValue> init;
        init["hp"] = PropValue{Value{std::int64_t{100}}};
        init["pos"] = PropValue{Value{std::int64_t{0}}};
        init["gold"] = PropValue{Value{std::int64_t{10}}};
        init["title"] = PropValue{Value{std::string{"none"}}};
        init["dbnote"] = PropValue{Value{std::string{"seed"}}};
        init["secret"] = PropValue{Value{std::string{"key"}}};
        Rows skills = {Row{{"id", std::int64_t{1}}, {"level", std::int64_t{1}}},
                       Row{{"id", std::int64_t{2}}, {"level", std::int64_t{2}}}};
        init["skills"] = PropValue{skills};
        Entity& ent = sync.add_entity("e1", std::string{"alice"}, init);
        sync.observe("alice", "own_client", "e1");
        sync.observe("bob", "other_client", "e1");
        sync.observe("basesrv", "base", "e1");
        return ent;
    }

    // tick+deliver helper: everyone gets their mailbox applied
    std::map<std::string, DeliveryCounts> step() {
        sync.tick();
        std::map<std::string, DeliveryCounts> counts;
        for (const auto& [obs, box] : sync.mailboxes) {
            counts[obs] = sync.deliver(obs);
        }
        return counts;
    }

    bool has(const std::string& obs, const std::string& prop) const {
        return sync.replicas.at(obs).at("e1").count(prop) != 0;
    }
    const PropValue& at(const std::string& obs, const std::string& prop) const {
        return sync.replicas.at(obs).at("e1").at(prop);
    }
    std::int64_t ival(const std::string& obs, const std::string& prop) const {
        return std::get<std::int64_t>(std::get<Value>(at(obs, prop)));
    }
    std::string sval(const std::string& obs, const std::string& prop) const {
        return std::get<std::string>(std::get<Value>(at(obs, prop)));
    }
};

// Runs `fn`, expects PropertyError whose message starts with `prefix`.
template <typename Fn>
void expect_error(const std::string& prefix, Fn&& fn) {
    try {
        fn();
    } catch (const PropertyError& e) {
        if (std::string(e.what()).rfind(prefix, 0) != 0) {
            FAIL() << g_case_name() << ": wrong error: " << e.what();
        }
        return;
    }
    FAIL() << g_case_name() << ": expected an error, none raised";
}

// ============================================================================
// The 24 ported cases (names identical to the Lua suite).
// ============================================================================

TEST(CppPropertySync, schema_validation_rejects_bad_metadata) {
    g_case_name() = "schema_validation_rejects_bad_metadata";
    {
        SchemaSpec spec;
        spec.props["x"] = {"nope", "", false, false, {}};
        expect_error("property_sync:", [&] { define_schema(spec); });
    }
    {
        SchemaSpec spec;
        spec.buckets["fast"] = {2};
        spec.props["x"] = {"cell_public", "slow", false, false, {}};
        expect_error("property_sync:", [&] { define_schema(spec); });
    }
    // (Lua sub-assertion "layout = {}" is unrepresentable here: an empty
    // vector IS the scalar marker in the typed spec — documented port note.)
    {
        SchemaSpec spec;
        spec.props["x"] = {"cell_public", "", false, false, {"a", "a"}};
        expect_error("property_sync:", [&] { define_schema(spec); });
    }
    Sync sync(define_schema(schema_spec()));
    Entity& e1 = sync.add_entity("e1", std::nullopt, {});
    expect_error("property_sync:",
                 [&] { e1.set("nope", Value{std::int64_t{1}}); });
    expect_error("property_sync:", [&] { e1.get("nope"); });
}

TEST(CppPropertySync, schema_defaults_and_bucket_periods) {
    g_case_name() = "schema_defaults_and_bucket_periods";
    Schema schema = define_schema(schema_spec());
    EXPECT_TRUE(schema.props.at("gold").reliable);
    EXPECT_FALSE(schema.props.at("pos").reliable);
    EXPECT_FALSE(schema.props.at("hp").persistent);
    EXPECT_TRUE(schema.props.at("gold").persistent);
    EXPECT_EQ(schema.props.at("gold").period, 1u);
    EXPECT_EQ(schema.props.at("hp").period, 2u);
    EXPECT_EQ(schema.props.at("title").period, 4u);
    EXPECT_EQ(schema.props.at("skills").layout.size(), 2u);
}

TEST(CppPropertySync, write_api_misuse_is_rejected) {
    g_case_name() = "write_api_misuse_is_rejected";
    ObservedWorld w;
    expect_error("property_sync:",
                 [&] { w.e1.set("skills", Value{std::int64_t{0}}); });
    expect_error("property_sync:",
                 [&] { w.e1.set_leaf("hp", 1, "id", Value{std::int64_t{1}}); });
    // (Lua sub-assertion `set("hp", nil)` is unrepresentable in the typed
    // Value API — documented port note.)
    expect_error("property_sync:",
                 [&] {
                     w.e1.set_leaf("skills", 9, "id", Value{std::int64_t{1}});
                 });
    expect_error("property_sync:",
                 [&] {
                     w.e1.set_leaf("skills", 1, "nope", Value{std::int64_t{1}});
                 });
    // (Lua sub-assertion resize(-1) is unrepresentable: the slot/length
    // parameters are uint64 — negative values cannot be constructed.)
    expect_error("property_sync:", [&] { w.e1.resize("hp", 2); });
    w.sync.add_entity("e2", std::nullopt, {});
    expect_error("property_sync:", [&] { w.sync.add_entity("e2", std::nullopt, {}); });
}

TEST(CppPropertySync, observe_api_misuse_is_rejected) {
    g_case_name() = "observe_api_misuse_is_rejected";
    Sync sync(define_schema(schema_spec()));
    sync.add_entity("e1", std::string{"alice"}, {});
    expect_error("property_sync:",
                 [&] { sync.observe("mallory", "own_client", "e1"); });
    expect_error("property_sync:", [&] { sync.observe("bob", "ghost", "e1"); });
    expect_error("property_sync:",
                 [&] { sync.observe("bob", "other_client", "e99"); });
}

TEST(CppPropertySync, cell_public_reaches_own_and_other_not_base) {
    g_case_name() = "cell_public_reaches_own_and_other_not_base";
    ObservedWorld w;
    w.step();
    w.e1.set("hp", Value{std::int64_t{80}});
    w.step();
    EXPECT_EQ(w.ival("alice", "hp"), 80);
    EXPECT_EQ(w.ival("bob", "hp"), 80);
    EXPECT_FALSE(w.has("basesrv", "hp"));
}

TEST(CppPropertySync, own_client_exclusive_hidden_from_others) {
    g_case_name() = "own_client_exclusive_hidden_from_others";
    ObservedWorld w;
    w.step();
    w.e1.set("gold", Value{std::int64_t{500}});
    w.step();
    EXPECT_EQ(w.ival("alice", "gold"), 500);
    EXPECT_FALSE(w.has("bob", "gold"));
    EXPECT_FALSE(w.has("basesrv", "gold"));
}

TEST(CppPropertySync, other_client_exclusive_hidden_from_owner) {
    g_case_name() = "other_client_exclusive_hidden_from_owner";
    ObservedWorld w;
    w.step();
    w.e1.set("title", Value{std::string{"champion"}});  // slow bucket (4)
    w.step();
    w.step();
    w.step();  // tick 4: slow due
    EXPECT_EQ(w.sval("bob", "title"), "champion");
    EXPECT_FALSE(w.has("alice", "title"));
    EXPECT_FALSE(w.has("basesrv", "title"));
}

TEST(CppPropertySync, base_public_reaches_base_only) {
    g_case_name() = "base_public_reaches_base_only";
    ObservedWorld w;
    w.step();
    w.e1.set("dbnote", Value{std::string{"audit-42"}});
    w.step();
    EXPECT_EQ(w.sval("basesrv", "dbnote"), "audit-42");
    EXPECT_FALSE(w.has("alice", "dbnote"));
    EXPECT_FALSE(w.has("bob", "dbnote"));
}

TEST(CppPropertySync, private_stays_authoritative_only) {
    g_case_name() = "private_stays_authoritative_only";
    ObservedWorld w;
    w.step();
    w.e1.set("secret", Value{std::string{"rotated"}});
    w.step();
    for (const auto& [obs, per_entity] : w.sync.replicas) {
        (void)per_entity;
        EXPECT_FALSE(per_entity.at("e1").count("secret"))
            << "no observer may see private prop (" << obs << ")";
    }
    EXPECT_EQ(sv(std::get<Value>(w.e1.get("secret"))), "rotated");
}

TEST(CppPropertySync, midstream_attach_gets_full_snapshot) {
    g_case_name() = "midstream_attach_gets_full_snapshot";
    ObservedWorld w;
    w.step();
    for (int i = 1; i <= 4; ++i) {
        w.e1.set("hp", Value{std::int64_t{100 + i}});
        w.e1.set_leaf("skills", 1, "level", Value{std::int64_t{10 + i}});
        w.step();
    }
    // carol attaches midstream
    w.sync.observe("carol", "other_client", "e1");
    w.step();
    ReplicaView view =
        authoritative_view(w.sync.schema, w.e1, ObserverClass::Other);
    const ReplicaView& carol = w.sync.replicas.at("carol").at("e1");
    EXPECT_EQ(view, carol);
    EXPECT_EQ(w.ival("carol", "hp"), 104);
    EXPECT_EQ(iv(field(rows_of(w.at("carol", "skills")).at(0), "level")), 14);
    // and she tracks deltas afterwards (fast bucket: due on even ticks)
    w.e1.set("hp", Value{std::int64_t{200}});
    w.step();  // tick 7: not due
    w.step();  // tick 8: fast bucket due
    EXPECT_EQ(w.ival("carol", "hp"), 200);
}

TEST(CppPropertySync, snapshot_excludes_invisible_props) {
    g_case_name() = "snapshot_excludes_invisible_props";
    Sync sync(define_schema(schema_spec()));
    std::map<std::string, PropValue> init;
    init["hp"] = PropValue{Value{std::int64_t{1}}};
    init["gold"] = PropValue{Value{std::int64_t{2}}};
    init["title"] = PropValue{Value{std::string{"t"}}};
    init["dbnote"] = PropValue{Value{std::string{"d"}}};
    init["secret"] = PropValue{Value{std::string{"s"}}};
    init["pos"] = PropValue{Value{std::int64_t{0}}};
    init["skills"] = PropValue{Rows{}};
    sync.add_entity("e1", std::string{"alice"}, init);
    sync.observe("alice", "own_client", "e1");
    sync.observe("bob", "other_client", "e1");
    sync.observe("basesrv", "base", "e1");
    sync.tick();
    for (const auto& [obs, box] : sync.mailboxes) {
        (void)box;
        sync.deliver(obs);
    }
    const auto& a = sync.replicas.at("alice").at("e1");
    const auto& b = sync.replicas.at("bob").at("e1");
    const auto& s = sync.replicas.at("basesrv").at("e1");
    EXPECT_EQ(std::get<std::int64_t>(std::get<Value>(a.at("hp"))), 1);
    EXPECT_EQ(std::get<std::int64_t>(std::get<Value>(a.at("gold"))), 2);
    EXPECT_EQ(a.count("title"), 0u);
    EXPECT_EQ(a.count("dbnote"), 0u);
    EXPECT_EQ(a.count("secret"), 0u);
    EXPECT_EQ(std::get<std::int64_t>(std::get<Value>(b.at("hp"))), 1);
    EXPECT_EQ(std::get<std::string>(std::get<Value>(b.at("title"))), "t");
    EXPECT_EQ(b.count("gold"), 0u);
    EXPECT_EQ(b.count("dbnote"), 0u);
    EXPECT_EQ(b.count("secret"), 0u);
    EXPECT_EQ(std::get<std::string>(std::get<Value>(s.at("dbnote"))), "d");
    EXPECT_EQ(s.count("hp"), 0u);
    EXPECT_EQ(s.count("gold"), 0u);
    EXPECT_EQ(s.count("title"), 0u);
    EXPECT_EQ(s.count("secret"), 0u);
}

TEST(CppPropertySync, reliable_frames_apply_in_order) {
    g_case_name() = "reliable_frames_apply_in_order";
    ObservedWorld w;
    w.step();
    for (int i = 1; i <= 5; ++i) {
        w.e1.set("hp", Value{std::int64_t{i * 10}});
        w.e1.set_leaf("skills", 1, "level", Value{std::int64_t{i}});
        w.step();
    }
    // drain through tick 8 so the final leaf write is guaranteed flushed
    w.step();
    w.step();
    EXPECT_EQ(w.ival("bob", "hp"), 50);
    EXPECT_EQ(iv(field(rows_of(w.at("bob", "skills")).at(0), "level")), 5);
    EXPECT_GT(w.sync.replica_seq.at("bob"), 0u);
}

TEST(CppPropertySync, unreliable_coalesces_to_latest_only) {
    g_case_name() = "unreliable_coalesces_to_latest_only";
    ObservedWorld w;
    w.step();
    w.e1.set("pos", Value{std::int64_t{1}});
    w.e1.set("pos", Value{std::int64_t{2}});
    w.e1.set("pos", Value{std::int64_t{3}});
    auto counts = w.step();
    EXPECT_EQ(counts.at("bob").unreliable, 1u);
    EXPECT_EQ(w.ival("bob", "pos"), 3);
    w.e1.set("pos", Value{std::int64_t{4}});
    auto counts2 = w.step();  // fast bucket: due on even ticks
    if (counts2.at("bob").unreliable == 0) {
        counts2 = w.step();
    }
    EXPECT_EQ(w.ival("bob", "pos"), 4);
}

TEST(CppPropertySync, bucket_throttle_holds_until_due) {
    g_case_name() = "bucket_throttle_holds_until_due";
    ObservedWorld w;
    w.step();  // tick 1: snapshots
    w.e1.set("title", Value{std::string{"slow-prop"}});  // slow bucket
    w.e1.set("hp", Value{std::int64_t{77}});             // fast bucket
    w.step();  // tick 2: fast due, slow not
    EXPECT_EQ(w.ival("bob", "hp"), 77);
    EXPECT_EQ(w.sval("bob", "title"), "none");  // pre-write value persists
    w.step();  // tick 3
    EXPECT_EQ(w.sval("bob", "title"), "none");
    w.step();  // tick 4: slow due
    EXPECT_EQ(w.sval("bob", "title"), "slow-prop");
}

TEST(CppPropertySync, owned_direct_path_leads_broadcast) {
    g_case_name() = "owned_direct_path_leads_broadcast";
    ObservedWorld w;
    w.step();  // tick 1
    w.e1.set_leaf("skills", 2, "level", Value{std::int64_t{99}});  // slow
    w.step();  // tick 2: own (period 1) flushes now
    EXPECT_EQ(iv(field(rows_of(w.at("alice", "skills")).at(1), "level")), 99);
    EXPECT_EQ(iv(field(rows_of(w.at("bob", "skills")).at(1), "level")), 2);
    w.step();  // tick 3
    w.step();  // tick 4: slow due
    EXPECT_EQ(iv(field(rows_of(w.at("bob", "skills")).at(1), "level")), 99);
}

TEST(CppPropertySync, deep_leaf_write_produces_minimal_delta) {
    g_case_name() = "deep_leaf_write_produces_minimal_delta";
    ObservedWorld w;
    w.step();  // tick 1
    w.e1.set_leaf("skills", 2, "level", Value{std::int64_t{42}});
    w.step();  // tick 2
    w.step();  // tick 3
    w.sync.tick();  // tick 4: slow bucket due
    DeliveryCounts counts = w.sync.deliver("bob");
    EXPECT_EQ(counts.reliable, 1u);
    EXPECT_EQ(iv(field(rows_of(w.at("bob", "skills")).at(1), "level")), 42);
    EXPECT_EQ(iv(field(rows_of(w.at("bob", "skills")).at(1), "id")), 2);
    EXPECT_EQ(iv(field(rows_of(w.at("bob", "skills")).at(0), "level")), 1);
    EXPECT_EQ(w.ival("bob", "hp"), 100);
}

TEST(CppPropertySync, resize_travels_whole_and_replica_parity) {
    g_case_name() = "resize_travels_whole_and_replica_parity";
    ObservedWorld w;
    w.step();  // tick 1
    w.e1.resize("skills", 4);
    w.e1.set_leaf("skills", 4, "id", Value{std::int64_t{7}});
    for (int i = 0; i < 3; ++i) {
        w.step();  // ticks 2..4: slow due on tick 4
    }
    const Rows& bob = rows_of(w.at("bob", "skills"));
    ASSERT_EQ(bob.size(), 4u);
    EXPECT_EQ(iv(field(bob.at(3), "id")), 7);
    EXPECT_EQ(iv(field(bob.at(0), "id")), 1);
    w.e1.resize("skills", 1);
    for (int i = 0; i < 4; ++i) {
        w.step();  // ticks 5..8: slow due on tick 8
    }
    EXPECT_EQ(rows_of(w.at("bob", "skills")).size(), 1u);
    EXPECT_TRUE(rows_of(w.at("bob", "skills")) ==
                rows_of(w.e1.get("skills")));
}

TEST(CppPropertySync, persistence_channel_separated_from_sync) {
    g_case_name() = "persistence_channel_separated_from_sync";
    Sync sync(define_schema(schema_spec()));
    std::map<std::string, PropValue> init;
    init["hp"] = PropValue{Value{std::int64_t{1}}};
    init["gold"] = PropValue{Value{std::int64_t{1}}};
    init["dbnote"] = PropValue{Value{std::string{"d"}}};
    init["secret"] = PropValue{Value{std::string{"s"}}};
    init["skills"] =
        PropValue{Rows{Row{{"id", std::int64_t{1}}, {"level", std::int64_t{1}}}}};
    Entity& e1 = sync.add_entity("e1", std::nullopt, init);
    // no observers at all: persistence still journals persistent writes
    e1.set("hp", Value{std::int64_t{5}});                    // not persistent
    e1.set("gold", Value{std::int64_t{20}});                 // persistent
    e1.set_leaf("skills", 1, "id", Value{std::int64_t{9}});  // not persistent
    e1.resize("skills", 2);                                  // not persistent
    e1.set("dbnote", Value{std::string{"j1"}});              // persistent
    std::vector<JournalEntry> journal = sync.drain_persistence();
    ASSERT_EQ(journal.size(), 2u);
    EXPECT_EQ(journal[0].path[0], "gold");
    EXPECT_EQ(std::get<std::int64_t>(std::get<Value>(journal[0].value)), 20);
    EXPECT_EQ(journal[1].path[0], "dbnote");
    EXPECT_TRUE(sync.drain_persistence().empty());
    // leaf/whole persistent path shapes
    e1.set_leaf("skills", 1, "level", Value{std::int64_t{3}});
    EXPECT_TRUE(sync.drain_persistence().empty());
}

TEST(CppPropertySync, detach_stops_delivery_and_reattach_resnaps) {
    g_case_name() = "detach_stops_delivery_and_reattach_resnaps";
    ObservedWorld w;
    w.step();
    w.sync.drop("bob", "e1");
    w.e1.set("hp", Value{std::int64_t{55}});
    w.step();
    EXPECT_EQ(w.sync.replicas.at("bob").count("e1"), 0u);
    w.sync.observe("bob", "other_client", "e1");
    w.step();
    EXPECT_EQ(w.ival("bob", "hp"), 55);
    w.e1.set("hp", Value{std::int64_t{66}});
    w.step();
    EXPECT_EQ(w.ival("bob", "hp"), 66);
}

TEST(CppPropertySync, same_tick_writes_coalesce_to_final_value) {
    g_case_name() = "same_tick_writes_coalesce_to_final_value";
    ObservedWorld w;
    w.step();
    w.e1.set("hp", Value{std::int64_t{1}});
    w.e1.set("hp", Value{std::int64_t{2}});
    w.e1.set("hp", Value{std::int64_t{3}});
    w.sync.tick();
    DeliveryCounts counts = w.sync.deliver("bob");
    EXPECT_EQ(counts.reliable, 1u);
    EXPECT_EQ(w.ival("bob", "hp"), 3);
}

TEST(CppPropertySync, deliver_is_idempotent_after_drain) {
    g_case_name() = "deliver_is_idempotent_after_drain";
    ObservedWorld w;
    w.step();
    w.e1.set("hp", Value{std::int64_t{31}});
    w.sync.tick();
    DeliveryCounts first = w.sync.deliver("bob");
    EXPECT_EQ(first.reliable, 1u);
    EXPECT_EQ(w.ival("bob", "hp"), 31);
    DeliveryCounts second = w.sync.deliver("bob");
    EXPECT_EQ(second.reliable, 0u);
    EXPECT_EQ(second.unreliable, 0u);
    EXPECT_EQ(w.ival("bob", "hp"), 31);
}

TEST(CppPropertySync, converged_replicas_equal_authoritative_views) {
    g_case_name() = "converged_replicas_equal_authoritative_views";
    ObservedWorld w;
    w.step();
    // a deterministic burst across classes, channels and depths
    w.e1.set("hp", Value{std::int64_t{9}});
    w.e1.set("pos", Value{std::int64_t{8}});
    w.e1.set("gold", Value{std::int64_t{7}});
    w.e1.set("title", Value{std::string{"ace"}});
    w.e1.set("dbnote", Value{std::string{"n2"}});
    w.e1.set("secret", Value{std::string{"s2"}});
    w.e1.set_leaf("skills", 2, "level", Value{std::int64_t{6}});
    w.e1.resize("skills", 3);
    w.e1.set_leaf("skills", 3, "id", Value{std::int64_t{12}});
    for (int i = 0; i < 6; ++i) {
        w.step();
    }
    for (const std::string& obs : {"alice", "bob", "basesrv"}) {
        ObserverClass cls = w.sync.observations.at(obs).at("e1");
        ReplicaView view = authoritative_view(w.sync.schema, w.e1, cls);
        EXPECT_EQ(view, w.sync.replicas.at(obs).at("e1")) << obs;
    }
}

TEST(CppPropertySync, metatable_intercept_matches_explicit_api) {
    g_case_name() = "metatable_intercept_matches_explicit_api";
    ObservedWorld w;
    w.step();
    w.e1.props()["hp"] = Value{std::int64_t{55}};              // scalar
    w.e1.props()["gold"] = Value{std::int64_t{42}};            // persistent
    w.e1.props()["skills"][2]["level"] = Value{std::int64_t{99}};  // leaf
    w.step();
    w.step();
    w.step();  // tick 4: slow bucket due for the leaf
    EXPECT_EQ(std::get<std::int64_t>(std::get<Value>(w.e1.get("hp"))), 55);
    EXPECT_EQ(w.ival("bob", "hp"), 55);
    EXPECT_EQ(w.ival("alice", "gold"), 42);
    EXPECT_EQ(iv(field(rows_of(w.at("bob", "skills")).at(1), "level")), 99);
    // only gold is persistent in the shared schema (skills is not)
    std::vector<JournalEntry> journal = w.sync.drain_persistence();
    ASSERT_EQ(journal.size(), 1u);
    EXPECT_EQ(journal[0].path[0], "gold");
}

TEST(CppPropertySync, metatable_intercept_rejects_length_write) {
    g_case_name() = "metatable_intercept_rejects_length_write";
    ObservedWorld w;
    expect_error("property_sync: length changes must go through", [&] {
        w.e1.props()["skills"][3] =
            Row{{"id", std::int64_t{3}}, {"level", std::int64_t{3}}};
    });
    expect_error("property_sync: undeclared property",
                 [&] { w.e1.props()["unknown"] = Value{std::int64_t{7}}; });
    EXPECT_EQ(rows_of(w.e1.get("skills")).size(), 2u);
}

}  // namespace

// ============================================================================
// Consistency stress — same spec as property_sync_stress.lua, and the same
// deterministic LCG sequence, so both sides run the identical write trace
// (cross-validation: converged states must match on both sides).
// ============================================================================

namespace {

// Deterministic PRNG (LCG, MMIX constants) — bit-identical to the Lua
// stress script's sequence (int64 two's-complement wrap == uint64 wrap;
// Lua's >> is a logical shift, so shift the uint64 pattern).
struct Lcg {
    std::uint64_t state = 88172645463325252ULL;
    std::uint64_t next() {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return (state >> 33) % 2147483647ULL;
    }
    std::uint64_t pick(std::uint64_t n) { return next() % n + 1; }
};

SchemaSpec stress_schema_spec() {
    SchemaSpec spec;
    spec.buckets["fast"] = {2};
    spec.buckets["slow"] = {7};
    spec.props["hp"] = {"cell_public", "fast", true, false, {}};
    spec.props["pos"] = {"cell_public", "fast", false, false, {}};
    spec.props["mp"] = {"cell_public", "slow", true, false, {}};
    spec.props["gold"] = {"own_client", "normal", true, true, {}};
    spec.props["title"] = {"other_client", "slow", true, false, {}};
    spec.props["dbnote"] = {"base_public", "normal", true, true, {}};
    spec.props["secret"] = {"private", "normal", true, false, {}};
    spec.props["skills"] = {"cell_public", "slow", true, false,
                            {"id", "level", "exp"}};
    spec.props["gear"] = {"own_client", "fast", true, true, {"slot", "tier"}};
    return spec;
}

}  // namespace

TEST(CppPropertySyncStress, StressConsistency100Entities5Observers100Ticks) {
    g_case_name() = "stress";
    constexpr int kEntities = 100;
    constexpr int kTicks = 100;

    auto t0 = std::chrono::steady_clock::now();
    Sync sync(define_schema(stress_schema_spec()));
    std::vector<std::string> ids;
    for (int i = 1; i <= kEntities; ++i) {
        std::string id = "e" + std::to_string(i);
        ids.push_back(id);
        std::map<std::string, PropValue> init;
        init["hp"] = PropValue{Value{std::int64_t{1000 + i}}};
        init["pos"] = PropValue{Value{std::int64_t{0}}};
        init["mp"] = PropValue{Value{std::int64_t{10}}};
        init["gold"] = PropValue{Value{std::int64_t{5}}};
        init["title"] = PropValue{Value{std::string{"rookie"}}};
        init["dbnote"] = PropValue{Value{std::string{"init"}}};
        init["secret"] = PropValue{Value{std::string{"k" + std::to_string(i)}}};
        init["skills"] = PropValue{Rows{Row{{"id", std::int64_t{i}},
                                            {"level", std::int64_t{1}},
                                            {"exp", std::int64_t{0}}}}};
        init["gear"] = PropValue{Rows{Row{{"slot", std::int64_t{1}},
                                          {"tier", std::int64_t{1}}}}};
        sync.add_entity(id, std::string{"client-" + std::to_string(i)}, init);
    }

    // 5 observers (dispatch shape): one base, two plain other-clients, two
    // clients that own their entity and also watch the rest as others.
    sync.observe("basesrv", "base", "e1");
    sync.observe("watcher-a", "other_client", "e1");
    sync.observe("watcher-b", "other_client", "e1");
    sync.observe("client-1", "own_client", "e1");
    sync.observe("client-2", "own_client", "e2");
    for (int i = 2; i <= kEntities; ++i) {
        std::string id = "e" + std::to_string(i);
        sync.observe("watcher-a", "other_client", id);
        sync.observe("watcher-b", "other_client", id);
        if (i >= 3) {
            sync.observe("client-1", "other_client", id);
            sync.observe("client-2", "other_client", id);
        }
    }
    sync.observe("basesrv", "base", "e2");

    const std::vector<std::string> scalar_props = {
        "hp", "pos", "mp", "gold", "title", "dbnote", "secret"};
    Lcg rng;

    for (int t = 1; t <= kTicks; ++t) {
        int writes = static_cast<int>(rng.pick(60)) + 20;  // 21..80
        for (int wl = 0; wl < writes; ++wl) {
            Entity& ent = *sync.entities.at(ids[rng.pick(kEntities) - 1]);
            std::uint64_t roll = rng.pick(10);
            if (roll <= 4) {
                const std::string& name = scalar_props[rng.pick(7) - 1];
                ent.set(name, Value{static_cast<std::int64_t>(rng.next() % 100000 + 1)});
            } else if (roll <= 6) {
                std::uint64_t slot = rng.pick(ent.rows_size("skills"));
                static const char* kFields[3] = {"id", "level", "exp"};
                const char* field_name = kFields[rng.pick(3) - 1];
                ent.set_leaf("skills", slot, field_name,
                             Value{static_cast<std::int64_t>(rng.next() % 500 + 1)});
            } else if (roll <= 7) {
                std::uint64_t slot = rng.pick(ent.rows_size("gear"));
                ent.set_leaf("gear", slot, "tier",
                             Value{static_cast<std::int64_t>(rng.next() % 9 + 1)});
            } else if (roll <= 8) {
                std::uint64_t n = ent.rows_size("skills");
                std::int64_t delta = static_cast<std::int64_t>(rng.pick(3)) - 2;
                std::uint64_t target =
                    std::clamp<std::int64_t>(
                        static_cast<std::int64_t>(n) + delta, 1, 8);
                ent.resize("skills", static_cast<std::uint64_t>(target));
            } else {
                // nothing: exercise idle ticks
            }
        }
        sync.tick();
        for (const char* obs : {"basesrv", "watcher-a", "watcher-b",
                                "client-1", "client-2"}) {
            if (sync.mailboxes.count(obs)) {
                sync.deliver(obs);
            }
        }
    }

    // drain window: slow bucket period 7 -> 8 idle ticks suffice
    for (int t = 0; t < 8; ++t) {
        sync.tick();
        for (const char* obs : {"basesrv", "watcher-a", "watcher-b",
                                "client-1", "client-2"}) {
            sync.deliver(obs);
        }
    }

    // verification: every replica field-equal to the projected view
    long checked = 0;
    for (const char* obs :
         {"basesrv", "watcher-a", "watcher-b", "client-1", "client-2"}) {
        for (const std::string& id : ids) {
            const auto& per_entity = sync.replicas.at(obs);
            if (per_entity.count(id)) {
                ObserverClass cls = sync.observations.at(obs).at(id);
                ReplicaView view = authoritative_view(
                    sync.schema, *sync.entities.at(id), cls);
                ASSERT_EQ(view, per_entity.at(id))
                    << "replica of '" << obs << "' diverges on " << id;
                ++checked;
            }
        }
    }
    ASSERT_GE(checked, 300) << "expected >= 300 (observer, entity) pairs";

    // persistence channel: only persistent props, seq continuity
    std::vector<JournalEntry> journal = sync.drain_persistence();
    ASSERT_FALSE(journal.empty());
    for (size_t i = 0; i < journal.size(); ++i) {
        const std::string& prop = journal[i].path[0];
        ASSERT_TRUE(prop == "gold" || prop == "dbnote" || prop == "gear")
            << "non-persistent prop '" << prop << "' leaked into the journal";
        ASSERT_EQ(journal[i].seq, i + 1) << "journal sequence broken";
    }

    auto ms = std::chrono::duration_cast<std::chrono::microseconds>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
    std::printf(
        "cpp_property_sync_stress: %d entities x 5 observers x %d ticks — "
        "%ld pairs field-equal; journal %zu entries; %lld us total (%lld us "
        "/ tick)\n",
        kEntities, kTicks, checked, journal.size(),
        static_cast<long long>(ms), static_cast<long long>(ms / (kTicks + 8)));
}
