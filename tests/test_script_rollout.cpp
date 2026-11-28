// §3.2 Phase A engineering-face delivery orchestration: one prepare (in a
// separate prepare sandbox) → staged delivery to multiple targets (one
// Scene×ScriptRuntime per scene thread) → Phase C observation and verdict →
// full rollout or rollback. The pending_* queues are the host's staged
// delivery face (each step is queued onto the matching target scene thread,
// same shape as §7.1 attach); this test drives them directly on one thread,
// i.e. the synchronous form of that path.

#include "apollo/script/lua_bytecode_cache.hpp"  // fnv1a64 / to_hex (e2e manifest)
#include "apollo/script/module_canary.hpp"
#include "apollo/script/module_rollout.hpp"
#include "apollo/script/patch_loader.hpp"
#include "apollo/script/script_runtime.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace apollo::script;

namespace {

ScriptConfig rollout_config() {
    ScriptConfig c;
    c.instruction_budget = 100000;
    c.memory_limit_bytes = 1 << 20;
    return c;
}

RolloutModule mod(std::string name, std::uint64_t version,
                  std::vector<std::string> deps, std::string source) {
    RolloutModule m;
    m.name = std::move(name);
    m.version = version;
    m.deps = std::move(deps);
    m.source = std::move(source);
    return m;
}

const char* kGood =
    "return { onTick = function() end, smoke = function() return true end }";
const char* kBadOnTick =
    "return { onTick = function() error('boom') end, smoke = function() return true end }";

// Target fleet: N independent runtimes (post-Scene×ScriptRuntime bridge
// shape — one state per scene thread). All runtimes are built in bulk with
// the same config (target pointers refer to these instances; replacing them
// after construction is forbidden).
struct Fleet {
    std::vector<std::unique_ptr<ScriptRuntime>> rt;
    std::vector<RolloutTarget> targets;
    Fleet(std::size_t n, ScriptConfig cfg = rollout_config()) {
        for (std::size_t i = 0; i < n; ++i) {
            rt.push_back(std::make_unique<ScriptRuntime>(cfg));
            targets.push_back({"s" + std::to_string(i), rt.back().get()});
        }
    }
    ScriptRuntime& at(std::size_t i) { return *rt[i]; }
    std::size_t idx(const std::string& key) const {
        return static_cast<std::size_t>(std::stoul(key.substr(1)));
    }
};

// Drive one frame of observation: only canary targets get a tick advance +
// handler drive (an owning-thread action, mirroring how the host feeds a
// runtime tick), then advance the observation window for each canary target.
void frame(ModuleRollout& r, Fleet& f, const std::string& module) {
    for (const auto& s : r.statuses()) {
        if (!s.canary) continue;
        ScriptRuntime& rt = f.at(f.idx(s.key));
        rt.set_tick(rt.current_tick() + 1);
        (void)rt.call_module(module, "onTick");
        r.observe_target(s.key);
    }
}

class Rollout : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = std::filesystem::temp_directory_path() / "apollo_rollout_test";
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
    }
    void TearDown() override { std::filesystem::remove_all(dir_); }

    std::filesystem::path dir_;
};

}  // namespace

// ── Main loop ───────────────────────────────────────────

TEST_F(Rollout, HealthyCanaryPromotesRest) {
    Fleet f(4);  // s0/s1 canary; s2/s3 awaiting promotion
    for (auto& rt : f.rt) ASSERT_TRUE(rt->swap_module({"math", 1, {}}, kGood));
    ModuleRollout r(f.targets, rollout_config());
    EXPECT_TRUE(r.prepare({mod("math", 2, {}, kGood)}, {"s0", "s1"},
                          CanaryParams{5, 0}));
    EXPECT_EQ(r.state(), RolloutState::kCanaryPending);
    EXPECT_EQ(r.pending_canary().size(), 2u);

    r.commit_target("s0");
    EXPECT_EQ(r.state(), RolloutState::kCanaryPending);  // remaining canary targets not yet delivered
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    EXPECT_EQ(r.state(), RolloutState::kObserving);
    EXPECT_EQ(f.at(0).module_version("math"), 2u);
    EXPECT_EQ(f.at(1).module_version("math"), 2u);
    EXPECT_EQ(f.at(2).module_version("math"), 1u);  // full-traffic targets untouched before the verdict

    for (int i = 0; i < 4; ++i) frame(r, f, "math");
    EXPECT_EQ(r.state(), RolloutState::kObserving);  // 5-beat window not yet full
    frame(r, f, "math");
    EXPECT_EQ(r.state(), RolloutState::kPromoting);
    EXPECT_EQ(r.pending_promote().size(), 2u);
    for (const auto& k : r.pending_promote()) r.commit_target(k);

    EXPECT_EQ(r.state(), RolloutState::kPromoted);
    for (std::size_t i = 0; i < 4; ++i) EXPECT_EQ(f.at(i).module_version("math"), 2u);
    EXPECT_TRUE(r.errors().empty());
    for (const auto& s : r.statuses()) EXPECT_EQ(s.committed, true);
}

TEST_F(Rollout, UnhealthyCanaryFailsFastAndRollsBack) {
    Fleet f(2);  // s0 canary; s1 full traffic (must not be touched if the verdict is bad)
    for (auto& rt : f.rt) ASSERT_TRUE(rt->swap_module({"math", 1, {}}, kGood));
    ModuleRollout r(f.targets, rollout_config());
    ASSERT_TRUE(r.prepare({mod("math", 2, {}, kBadOnTick)}, {"s0"},
                           CanaryParams{600, 0}));
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    ASSERT_EQ(f.at(0).module_version("math"), 2u);

    frame(r, f, "math");  // v2 onTick error → attributed fault → early failure past the threshold (0)
    EXPECT_EQ(r.state(), RolloutState::kRollingBack);
    EXPECT_EQ(r.pending_rollback(), std::vector<std::string>({"s0"}));
    for (const auto& k : r.pending_rollback()) r.rollback_target(k);

    EXPECT_EQ(r.state(), RolloutState::kRolledBack);
    EXPECT_EQ(f.at(0).module_version("math"), 1u);  // canary target back to its pre-canary version
    EXPECT_EQ(f.at(1).module_version("math"), 1u);  // full-traffic target never touched
    const auto st = r.statuses();
    ASSERT_EQ(st.size(), 2u);
    EXPECT_EQ(st[0].rolled_back, true);
    EXPECT_GE(st[0].window_faults, 1u);  // observation face: in-window attributed fault recorded
    EXPECT_FALSE(st[1].committed);
    EXPECT_TRUE(st[1].errors.empty());  // no error line for undelivered targets
}

TEST_F(Rollout, DepsCommittedInTopologicalOrder) {
    Fleet f(2);
    // Input order is deliberately reverse-topological: app (depends on base)
// comes first — orchestration must prepare and deliver dependencies first.
    const std::vector<RolloutModule> set = {
        mod("app", 2, {"base"}, kGood),
        mod("base", 2, {}, kGood),
    };
    ModuleRollout r(f.targets, rollout_config());
    EXPECT_TRUE(r.prepare(set, {"s0"}, CanaryParams{2, 0}));
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    // Committing in reverse order would make app fail to load for want of base →
// bad verdict and rollback; the phase must still be alive here.
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    EXPECT_EQ(f.at(0).module_version("base"), 2u);
    EXPECT_EQ(f.at(0).module_version("app"), 2u);
    frame(r, f, "app");
    frame(r, f, "app");
    EXPECT_EQ(r.state(), RolloutState::kPromoting);
    for (const auto& k : r.pending_promote()) r.commit_target(k);
    EXPECT_EQ(r.state(), RolloutState::kPromoted);
    EXPECT_EQ(f.at(1).module_version("base"), 2u);
    EXPECT_EQ(f.at(1).module_version("app"), 2u);
    EXPECT_TRUE(r.errors().empty());
}

// ── Prepare/load failure face ───────────────────────────

TEST_F(Rollout, PrepareFailureDeliversNothing) {
    Fleet f(2);
    ModuleRollout r(f.targets, rollout_config());
    EXPECT_FALSE(r.prepare({mod("app", 1, {"ghost"}, kGood)}, {"s0"},
                           CanaryParams{5, 0}));
    EXPECT_EQ(r.state(), RolloutState::kFailed);
    EXPECT_FALSE(r.errors().empty());
    EXPECT_TRUE(r.pending_canary().empty());
    for (auto& rt : f.rt) EXPECT_EQ(rt->module_version("app"), 0u);
}

TEST_F(Rollout, InvalidArgumentsRefusedWithoutDelivery) {
    Fleet f(2);
    ModuleRollout r(f.targets, rollout_config());
    EXPECT_FALSE(r.prepare({}, {"s0"}, CanaryParams{5, 0}));  // empty module set
    EXPECT_FALSE(r.prepare({mod("m", 1, {}, kGood)}, {}, CanaryParams{5, 0}));  // empty canary set
    EXPECT_FALSE(r.prepare({mod("m", 1, {}, kGood)}, {"ghost"},
                           CanaryParams{5, 0}));  // unknown canary key
    EXPECT_FALSE(r.prepare({mod("m", 1, {}, kGood), mod("m", 2, {}, kGood)},
                           {"s0"}, CanaryParams{5, 0}));  // duplicate name
    EXPECT_FALSE(r.prepare({mod("a", 1, {"b"}, kGood), mod("b", 1, {"a"}, kGood)},
                           {"s0"}, CanaryParams{5, 0}));  // dependency cycle
    EXPECT_EQ(r.state(), RolloutState::kFailed);
    EXPECT_FALSE(r.errors().empty());
    for (auto& rt : f.rt) EXPECT_TRUE(rt->active_modules().empty());
}

TEST_F(Rollout, NullRuntimeTargetRefused) {
    ModuleRollout r({{"ghost", nullptr}}, rollout_config());
    EXPECT_FALSE(r.prepare({mod("m", 1, {}, kGood)}, {"ghost"},
                           CanaryParams{5, 0}));
    EXPECT_EQ(r.state(), RolloutState::kFailed);
}

// ── Multi-module sets and reuse ─────────────────────────

TEST_F(Rollout, FaultInAnySetModuleRollsBackWholeSet) {
    Fleet f(1);  // whole set on a single canary target
    ASSERT_TRUE(f.at(0).swap_module({"base", 1, {}}, kGood));
    ASSERT_TRUE(f.at(0).swap_module({"app", 1, {"base"}}, kGood));
    ModuleRollout r(f.targets, rollout_config());
    // Move the whole set to v2: base healthy, app's onTick judged bad — a fault
// in any module rolls back the whole set.
    ASSERT_TRUE(r.prepare({mod("base", 2, {}, kGood),
                           mod("app", 2, {"base"}, kBadOnTick)},
                          {"s0"}, CanaryParams{600, 0}));
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    frame(r, f, "app");  // attributed fault on app → early failure
    EXPECT_EQ(r.state(), RolloutState::kRollingBack);
    for (const auto& k : r.pending_rollback()) r.rollback_target(k);
    EXPECT_EQ(r.state(), RolloutState::kRolledBack);
    EXPECT_EQ(f.at(0).module_version("base"), 1u);
    EXPECT_EQ(f.at(0).module_version("app"), 1u);
}

TEST_F(Rollout, CanaryCommitFailureFailsRollout) {
    Fleet f(2);
    ModuleRollout r(f.targets, rollout_config());
    // Round 1: base judged bad and rolled back. The prepare face keeps base;
    // neither target ends up with an active base (s0 was freshly installed
    // with no frozen zone, so rollback_module refuses and logs an error —
    // established-face semantics).
    ASSERT_TRUE(r.prepare({mod("base", 1, {}, kBadOnTick)}, {"s0"},
                           CanaryParams{600, 0}));
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    frame(r, f, "base");
    ASSERT_EQ(r.state(), RolloutState::kRollingBack);
    for (const auto& k : r.pending_rollback()) r.rollback_target(k);
    ASSERT_EQ(r.state(), RolloutState::kRolledBack);

    // Round 2 (same orchestrator reused; the prepare face already has base):
    // app depends on base, canary target s1 — s1 has no base → commit refuses
    // to load (missing dependency) → canary-face load failure = bad verdict,
    // moving to the rollback phase (the phase must run to completion even
    // with nothing to roll back).
    EXPECT_TRUE(r.prepare({mod("app", 1, {"base"}, kGood)}, {"s1"},
                          CanaryParams{5, 0}));
    EXPECT_EQ(r.state(), RolloutState::kCanaryPending);
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    EXPECT_EQ(r.state(), RolloutState::kRollingBack);
    EXPECT_EQ(r.pending_rollback(), std::vector<std::string>({"s1"}));
    for (const auto& k : r.pending_rollback()) r.rollback_target(k);
    EXPECT_EQ(r.state(), RolloutState::kRolledBack);
    EXPECT_EQ(f.at(1).module_version("app"), 0u);
    const auto st = r.statuses();
    ASSERT_EQ(st.size(), 2u);
    EXPECT_FALSE(st[1].errors.empty());  // missing-dependency error line reaches the statuses face
}

TEST_F(Rollout, PromoteFailureRecordedPerTarget) {
    Fleet f(2);
    ModuleRollout r(f.targets, rollout_config());
    // Round 1: base judged bad and rolled back → s0 keeps base (fresh install,
// no frozen zone), s1 never installed it.
    ASSERT_TRUE(r.prepare({mod("base", 1, {}, kBadOnTick)}, {"s0"},
                           CanaryParams{600, 0}));
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    frame(r, f, "base");
    ASSERT_EQ(r.state(), RolloutState::kRollingBack);
    for (const auto& k : r.pending_rollback()) r.rollback_target(k);
    ASSERT_EQ(r.state(), RolloutState::kRolledBack);

    // Round 2: app depends on base; canary s0 (has base) is healthy → good
    // verdict, entering the promotion phase; s1 has no base → promotion
    // commit refuses to load (per-target error, verdict unchanged).
    ASSERT_TRUE(r.prepare({mod("app", 1, {"base"}, kGood)}, {"s0"},
                           CanaryParams{3, 0}));
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    for (int i = 0; i < 3; ++i) frame(r, f, "app");
    ASSERT_EQ(r.state(), RolloutState::kPromoting);
    for (const auto& k : r.pending_promote()) r.commit_target(k);
    EXPECT_EQ(r.state(), RolloutState::kPromoted);  // good verdict unchanged
    EXPECT_EQ(f.at(0).module_version("app"), 1u);
    EXPECT_EQ(f.at(1).module_version("app"), 0u);
    const auto st = r.statuses();
    ASSERT_EQ(st.size(), 2u);
    EXPECT_TRUE(st[0].errors.empty());
    EXPECT_FALSE(st[1].errors.empty());  // s1 lacks a dependency; retry face handed to the host
}

// ── Persistence discipline (§3.2: rollback must persist the current version pointer) ──

TEST_F(Rollout, RollbackRewindsPersistedCurrentPointer) {
    const std::string store = (dir_ / "current_versions").string();
    ScriptConfig cfg = rollout_config();
    cfg.version_store_path = store;
    Fleet f(1, cfg);
    ASSERT_TRUE(f.at(0).swap_module({"math", 1, {}}, kGood));  // pointer lands on v1
    ModuleRollout r(f.targets, rollout_config());
    ASSERT_TRUE(r.prepare({mod("math", 2, {}, kBadOnTick)}, {"s0"},
                           CanaryParams{600, 0}));
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    frame(r, f, "math");
    ASSERT_EQ(r.state(), RolloutState::kRollingBack);
    for (const auto& k : r.pending_rollback()) r.rollback_target(k);
    ASSERT_EQ(r.state(), RolloutState::kRolledBack);
    // Rollback rewinds the "latest known healthy version" to v1 — the
// crash-loop protection discipline lands at the delivery-orchestration layer.
    EXPECT_EQ(f.at(0).current_version_manifest().at("math"), 1u);
}

// ── End to end: patch directory → orchestration (Phase A engineering steps 1+2 combined) ──

TEST_F(Rollout, EndToEndFromPatchDirectory) {
    const std::string src =
        "return { onTick = function() end, smoke = function() return true end }";
    {
        std::ofstream out(dir_ / "math.lua", std::ios::binary | std::ios::trunc);
        out << src;
    }
    const std::uint64_t hash =
        fnv1a64(reinterpret_cast<const std::uint8_t*>(src.data()), src.size());
    {
        std::ofstream out(dir_ / "manifest", std::ios::binary | std::ios::trunc);
        out << "math\t" << to_hex(hash) << '\t' << to_hex(hash)
            << "\tsig-current\n";
    }
    auto loaded = load_patch_directory(dir_.string());
    ASSERT_TRUE(loaded.errors.empty())
        << (loaded.errors.empty() ? "" : loaded.errors.front());
    ASSERT_EQ(loaded.modules.size(), 1u);
    EXPECT_TRUE(loaded.modules[0].bytecode.empty());  // no luac = source-only fallback

    Fleet f(2);
    ModuleRollout r(f.targets, rollout_config());
    const std::vector<RolloutModule> set = {
        mod("math", 2, {}, loaded.modules[0].source),
    };
    EXPECT_TRUE(r.prepare(set, {"s0"}, CanaryParams{3, 0}));
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    for (int i = 0; i < 3; ++i) frame(r, f, "math");
    ASSERT_EQ(r.state(), RolloutState::kPromoting);
    for (const auto& k : r.pending_promote()) r.commit_target(k);
    EXPECT_EQ(r.state(), RolloutState::kPromoted);
    for (std::size_t i = 0; i < 2; ++i) EXPECT_EQ(f.at(i).module_version("math"), 2u);
}

// ── Phase discipline ───────────────────────────────────

TEST_F(Rollout, StepsOutOfPhaseAreInert) {
    Fleet f(2);
    ModuleRollout r(f.targets, rollout_config());
    EXPECT_EQ(r.state(), RolloutState::kIdle);
    r.observe_target("s0");  // not prepared: observation is a no-op
    EXPECT_EQ(r.state(), RolloutState::kIdle);
    r.commit_target("s0");
    r.rollback_target("s0");
    EXPECT_EQ(r.state(), RolloutState::kIdle);

    ASSERT_TRUE(r.prepare({mod("math", 1, {}, kGood)}, {"s0"},
                          CanaryParams{1, 0}));
    r.observe_target("s1");  // non-canary target: no-op
    for (const auto& k : r.pending_canary()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kObserving);
    frame(r, f, "math");
    EXPECT_EQ(r.state(), RolloutState::kPromoting);
    r.observe_target("s0");  // promotion phase: observation is a no-op
    r.commit_target("s0");   // non-promotion target: no-op
    for (const auto& k : r.pending_promote()) r.commit_target(k);
    ASSERT_EQ(r.state(), RolloutState::kPromoted);
    frame(r, f, "math");           // drive after terminal state: no-op
    r.rollback_target("s0");      // rollback after terminal state: no-op
    EXPECT_EQ(r.state(), RolloutState::kPromoted);
    for (std::size_t i = 0; i < 2; ++i) EXPECT_EQ(f.at(i).module_version("math"), 1u);
}
