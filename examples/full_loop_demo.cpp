// Minimal end-to-end chain driver (P4-2, task spec §29: the full
// login -> lobby -> create instance -> enter -> spawn -> AOI -> battle -> reward -> leave flow).
//
// Shape: a single-threaded in-process driver over the six real modules (same
// direct-compile convention as the benchmarks, no GAME_MODULE target dependency):
// login anchor (session/AvatarManager) -> eight-state instance lifecycle
// (world/Instance) -> entry plus AOI event stream (world/Scene+SceneAoi) -> five-stage
// battle (battle/BattleRuntime) -> reward accounting (session/AvatarRewardSink -> long-lived
// Avatar state mark_dirty). Cross-process wiring (gateway/login protocol stack, G-1
// grouping) is out of scope here -- it belongs to the P3-1 G-1 close-out batch and net M1.
//
// Contract for this verifier: every step has an assertion gate (failure exits non-zero),
// so it doubles as a combined regression over the P0-P2 delivery surface.

#include "apollo/game/battle/battle_runtime.hpp"
#include "apollo/game/core/entity.hpp"
#include "apollo/game/base/avatar_manager.hpp"
#include "apollo/game/base/avatar_reward_sink.hpp"
#include "apollo/game/cell/avatar.hpp"
#include "apollo/game/world/instance.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/game/world/scene_aoi.hpp"

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

using apollo::game::battle::BattleInput;
using apollo::game::battle::BattlePhase;
using apollo::game::battle::BattleRuntime;
using apollo::game::core::EntityId;
using apollo::game::core::PlayerId;
using apollo::game::base::AvatarManager;
using apollo::game::base::AvatarRewardSink;
using apollo::game::cell::Avatar;
using apollo::game::cell::AvatarPtr;
using apollo::game::world::Instance;
using apollo::game::world::Scene;
using apollo::game::world::SceneAoi;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                     \
    do {                                                                                     \
        if (cond) {                                                                          \
            std::cout << "  [OK] " << (msg) << std::endl;                                    \
        } else {                                                                             \
            std::cout << "  [FAIL] " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")"  \
                      << std::endl;                                                          \
            ++g_failures;                                                                    \
        }                                                                                    \
    } while (0)

void step(const char* name) {
    std::cout << "\n== " << name << " ==" << std::endl;
}

} // namespace

int main() {
    constexpr std::uint64_t kPlayer = 1001;     // Main actor (login through battle and reward)
    constexpr std::uint64_t kObserver = 1002;   // Scene observer (AOI event viewpoint)
    constexpr float kWorld = 100.0f;            // 100x100 world (same as model B)
    constexpr std::uint64_t kSeed = 42;

    AvatarManager avatars;
    std::uint64_t enter_events = 0;
    std::uint64_t sync_events = 0;
    std::uint64_t leave_events = 0;

    // ---- 1. login: activate the login anchor (long-lived session state present) ----
    step("1. login（AvatarManager::activate）");
    auto base_avatar = avatars.activate(kPlayer);
    CHECK(base_avatar != nullptr, "锚激活");
    CHECK(avatars.find(kPlayer) == base_avatar, "重登幂等（同锚）");

    // ---- 2. lobby: create the instance (first two of the eight states: Create -> Initialize -> Waiting) ----
    step("2. lobby + create instance（八态 Create→Waiting）");
    Instance instance(1, 1, "demo-instance");
    CHECK(!instance.enter(PlayerId{kPlayer}), "Create 态进场拒绝（放行面仅 Waiting/Running）");
    CHECK(instance.initialize() && instance.ready(), "initialize→ready");
    CHECK(instance.state() == Instance::State::Waiting, "等待态");

    // ---- 3. Load the gameplay payload (attachment window = Waiting; rewards flow one way to the anchor) ----
    step("3. attach battle（IRewardSink→Avatar 单向落账口）");
    AvatarRewardSink sink(*base_avatar);
    auto battle = std::make_unique<BattleRuntime>(1, kSeed, &sink);
    CHECK(instance.attach_battle(std::move(battle)), "Waiting 窗口挂接");
    CHECK(instance.battle() != nullptr, "副本持有玩法负载");

    // ---- 4. enter: enter the instance and place the scene (observer first, main viewpoint second) ----
    step("4. enter instance + spawn to scene");
    CHECK(instance.enter(PlayerId{kObserver}), "观察者预进（Waiting 可进）");
    CHECK(instance.enter(PlayerId{kPlayer}), "主角预进");

    Scene scene(1, kWorld > 0 ? "demo-scene" : "");
    scene.aoi() = SceneAoi(kWorld, kWorld, 25.0f, 20.0f);
    scene.aoi().set_event_sink([&](const SceneAoi::Event& e) {
        switch (e.kind) {
        case SceneAoi::Event::Kind::Enter: ++enter_events; break;
        case SceneAoi::Event::Kind::Sync: ++sync_events; break;
        case SceneAoi::Event::Kind::Leave: ++leave_events; break;
        }
    });

    auto observer = std::make_shared<Avatar>(PlayerId(kObserver), EntityId(kObserver),
                                             "observer");
    CHECK(scene.enter(observer, SceneAoi::Vec3{50.0f, 0.0f, 50.0f}), "观察者落点");

    auto avatar = std::make_shared<Avatar>(PlayerId(kPlayer), EntityId(kPlayer), "hero");
    CHECK(scene.enter(avatar, SceneAoi::Vec3{40.0f, 0.0f, 50.0f}), "主角落点（观察者视野内）");
    CHECK(enter_events == 1, "观察者视角 Enter×1（主角进视野）");

    // ---- 5. move + AOI: constant-speed drift diff (Sync events = broadcast message volume contract) ----
    step("5. move + AOI diff（Enter/Sync/Leave 计数）");
    for (int f = 0; f < 3; ++f) {
        scene.aoi().move(EntityId(kPlayer),
                         SceneAoi::Vec3{40.0f + static_cast<float>(f + 1), 0.0f, 50.0f});
    }
    CHECK(sync_events >= 1, "主角移动产生 Sync 差集");
    CHECK(leave_events == 0, "视野内未出界无 Leave");

    // ---- 6. battle: middle of the five stages (start calls begin internally; decision domain advanced by explicit ticks) ----
    // Skeleton-phase contract: participant collection is forwarded by Instance::enter (collection during Created/Entering);
    // Instance::start() internally checks that participants are non-empty and calls battle.begin(); the tick_index space
    // belongs to Instance::tick (which drives battle.tick internally), while an explicit battle->tick with input is
    // the only injection surface during the skeleton phase -- the two must not be mixed (jumped the gun). This example uses the explicit input surface;
    // instance.tick-driven execution comes with the input-channel wiring batch.
    step("6. battle（Waiting→start→Running；tick×5 带 opcode=1 意图）");
    CHECK(instance.start(), "start→Running（参战者收集完成校验在 start 内）");
    CHECK(instance.battle()->phase() == BattlePhase::Battling, "begin 已随 start 完成");
    CHECK(!instance.battle()->enter_player(kPlayer), "Battling 起进人只观战不参战");
    CHECK(!instance.attach_battle(nullptr), "Running 起挂接拒绝");
    for (std::uint32_t t = 0; t < 5; ++t) {
        std::vector<BattleInput> inputs;
        inputs.push_back(BattleInput{t, kPlayer, 1}); // opcode 1 = attack
        CHECK(instance.battle()->tick(t, inputs), "tick 推进");
    }
    CHECK(instance.battle()->hash_chain() != 0, "hash 链滚动（确定性指纹）");
    CHECK(instance.tick_count() == 0, "副本 tick 计数（显式判定域驱动不经 instance.tick）");

    // ---- 7. reward: settle and record (battle -> long-lived Avatar state mark_dirty) ----
    step("7. reward + settle（五段尾 Rewarding→Finished；exp 落账）");
    CHECK(instance.battle()->finish(), "finish 结算");
    CHECK(instance.battle()->phase() == BattlePhase::Finished, "散场终态");
    CHECK(base_avatar->progress(AvatarRewardSink::kExpKey) > 0, "exp 落账（长期态）");
    CHECK(!base_avatar->dirty_reasons().empty(), "长期态变更即脏（随 SaveQueue 落档）");

    // ---- 8. leave: leave view, complete the eight instance states, and log out ----
    step("8. leave（AOI Leave→finish→settle→drain→destroy→deactivate）");
    const auto leave_before = leave_events;
    CHECK(scene.leave(PlayerId{kObserver}), "观察者离场");
    CHECK(leave_events > leave_before, "Leave 差集（离场双向事件：离场者视角+他人视角）");
    CHECK(instance.leave(PlayerId{kPlayer}) && instance.leave(PlayerId{kObserver}), "副本出场");
    CHECK(instance.finish() && instance.settle() && instance.drain() && instance.destroy(),
          "八态尾四段单向推进");
    CHECK(instance.is_destroyed(), "Destroyed 终态封死");
    avatars.deactivate(kPlayer);
    CHECK(avatars.find(kPlayer) == nullptr, "登出锚回收");

    // ---- Summary ----
    std::cout << "\n全链路（login→lobby→instance→enter→spawn→AOI→battle→reward→leave）："
              << (g_failures == 0 ? "全部通过" : "存在失败") << std::endl;
    std::cout << "AOI 事件：Enter=" << enter_events << " Sync=" << sync_events
              << " Leave=" << leave_events << std::endl;
    return g_failures == 0 ? 0 : 1;
}
