// Scene runtime-container unit tests (P0-3 deliverable validation).
//
// Coverage (object-model §2.5 / task-book §8 terms):
//   1. Scene owns the entity collection (taking over EntityManager's duties, equivalent migration);
//   2. player enter/leave API (enter/leave): an Avatar is born entering the scene, dies leaving it;
//      repeated entry is rejected; AOI moves in tandem with entry/leave;
//   3. Scene owns the AOI (SceneAoi, scene_id-isolated);
//   4. the tick six-phase skeleton (fixed order + per-phase counts observable).

#include "apollo/game/core/entity.hpp"
#include "apollo/game/base/avatar.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/game/world/viewer_state.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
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

using apollo::game::core::Entity;
using apollo::game::core::EntityId;
using apollo::game::core::PlayerId;
using apollo::game::cell::Avatar;
using apollo::game::world::Scene;
using apollo::game::world::SceneAoi;
using apollo::game::world::SceneTickPhase;
using apollo::game::world::ViewerState;

class CountingEntity final : public Entity {
public:
    explicit CountingEntity(EntityId id) : Entity(id, "counting") {}

    void on_update(float delta_time) override {
        ++update_count;
        last_delta = delta_time;
    }

    int update_count = 0;
    float last_delta = 0.0f;
};

bool test_scene_owns_entities() {
    Scene scene(1, "field");

    auto entity = std::make_shared<CountingEntity>(EntityId(10));
    scene.spawn_entity(entity);
    TEST_ASSERT(scene.get_entity_count() == 1, "entity registered in scene");
    TEST_ASSERT(entity->update_count == 0, "spawn 不触发 update");
    TEST_ASSERT(scene.get_entity(EntityId(10)) == entity, "按 id 取回实体");

    scene.update(0.1f);
    TEST_ASSERT(entity->update_count == 1, "scene tick 驱动实体 update");
    TEST_ASSERT(entity->last_delta == 0.1f, "delta 透传");

    scene.despawn_entity(EntityId(10));
    TEST_ASSERT(scene.get_entity_count() == 0, "despawn 移除实体");
    TEST_ASSERT(scene.get_entity(EntityId(10)) == nullptr, "移除后取不到");
    return true;
}

bool test_scene_enter_leave_avatar() {
    Scene scene(2, "town");

    auto avatar = std::make_shared<Avatar>(PlayerId(7), EntityId(70), "Alice");
    TEST_ASSERT(scene.enter(avatar, {1.0f, 2.0f, 3.0f}), "enter 成功");
    TEST_ASSERT(scene.has_avatar(PlayerId(7)), "在场玩家可查");
    TEST_ASSERT(scene.avatar_count() == 1, "在场人数");
    TEST_ASSERT(scene.get_avatar(PlayerId(7)) == avatar, "按玩家取回 Avatar");
    TEST_ASSERT(avatar->scene_id() == 2, "Avatar 挂 scene 归属");
    TEST_ASSERT(avatar->state() == apollo::game::cell::AvatarState::Active, "进 scene 生");
    TEST_ASSERT(avatar->position().x == 1.0f && avatar->position().z == 3.0f,
                "权威落点生效");
    TEST_ASSERT(scene.aoi().contains(EntityId(70)), "AOI 入列");

    TEST_ASSERT(!scene.enter(avatar, {0.0f, 0.0f, 0.0f}), "重复进入拒绝");
    TEST_ASSERT(scene.avatar_count() == 1, "重复进入无副作用");

    TEST_ASSERT(scene.leave(PlayerId(7)), "leave 成功");
    TEST_ASSERT(!scene.has_avatar(PlayerId(7)), "离场可查");
    TEST_ASSERT(avatar->scene_id() == 0, "出 scene 归属解除");
    TEST_ASSERT(avatar->state() == apollo::game::cell::AvatarState::Leaving, "出 scene 死前态");
    TEST_ASSERT(!scene.aoi().contains(EntityId(70)), "AOI 出列");
    TEST_ASSERT(!scene.leave(PlayerId(7)), "重复 leave 拒绝");

    // Entry order is observable (multiple players).
    auto a1 = std::make_shared<Avatar>(PlayerId(1), EntityId(11), "A");
    auto a2 = std::make_shared<Avatar>(PlayerId(2), EntityId(12), "B");
    scene.enter(a1, {});
    scene.enter(a2, {});
    const auto& order = scene.avatars();
    TEST_ASSERT(order.size() == 2 && order[0] == PlayerId(1) && order[1] == PlayerId(2),
                "进场顺序保序");
    return true;
}

bool test_scene_owns_aoi() {
    Scene scene(3, "aoi-scene");
    scene.aoi() = SceneAoi(100.0f, 100.0f, 10.0f, 20.0f);

    auto a1 = std::make_shared<Avatar>(PlayerId(1), EntityId(11), "A");
    auto a2 = std::make_shared<Avatar>(PlayerId(2), EntityId(12), "B");
    scene.enter(a1, {10.0f, 0.0f, 10.0f});
    scene.enter(a2, {15.0f, 0.0f, 12.0f});

    const auto viewers = scene.aoi().viewers_of(EntityId(11));
    TEST_ASSERT(viewers.size() == 2, "半径内互相可见（含自身）");
    TEST_ASSERT(scene.aoi().entity_count() == 2, "AOI 集合计数");

    scene.leave(PlayerId(2));
    TEST_ASSERT(scene.aoi().entity_count() == 1, "离场自动出 AOI");

    // Distant entities are invisible.
    auto a3 = std::make_shared<Avatar>(PlayerId(3), EntityId(13), "C");
    scene.enter(a3, {90.0f, 0.0f, 90.0f});
    const auto viewers2 = scene.aoi().viewers_of(EntityId(11));
    TEST_ASSERT(viewers2.size() == 1, "半径外不可见");
    return true;
}

bool test_scene_tick_six_phases() {
    Scene scene(4, "phases");
    TEST_ASSERT(scene.tick_count() == 0, "初始未 tick");

    scene.tick(0.1);
    TEST_ASSERT(scene.tick_count() == 1, "tick 计数");

    // Six phases in fixed order (concurrency.md: simulate→recalc→aoidecay→collect→
    // budget+flush→persist-batch); each phase runs exactly once per tick.
    TEST_ASSERT(scene.phase_count(SceneTickPhase::Simulate) == 1, "simulate 阶段计数");
    TEST_ASSERT(scene.phase_count(SceneTickPhase::Recalc) == 1, "recalc 阶段计数");
    TEST_ASSERT(scene.phase_count(SceneTickPhase::AoiDecay) == 1, "aoidecay 阶段计数");
    TEST_ASSERT(scene.phase_count(SceneTickPhase::Collect) == 1, "collect 阶段计数");
    TEST_ASSERT(scene.phase_count(SceneTickPhase::BudgetFlush) == 1, "budget+flush 阶段计数");
    TEST_ASSERT(scene.phase_count(SceneTickPhase::PersistBatch) == 1, "persist-batch 阶段计数");

    scene.tick(0.1);
    scene.tick(0.1);
    TEST_ASSERT(scene.tick_count() == 3, "tick 累计");
    TEST_ASSERT(scene.phase_count(SceneTickPhase::Simulate) == 3, "阶段随 tick 累计");

    // to_string is observable (phase names).
    TEST_ASSERT(apollo::game::world::to_string(SceneTickPhase::Simulate) == "simulate",
                "阶段名字面");
    TEST_ASSERT(apollo::game::world::to_string(SceneTickPhase::BudgetFlush) == "budget+flush",
                "阶段名字面（budget+flush）");
    return true;
}

bool test_scene_id_sentinel() {
    Scene unnamed;  // legacy-constructor compatibility (name-only, scene_id=0 sentinel)
    TEST_ASSERT(unnamed.scene_id() == 0, "未赋 id 场景哨兵 0");
    TEST_ASSERT(unnamed.get_name() == "DefaultScene", "默认名保留");

    Scene named(9, "nine");
    TEST_ASSERT(named.scene_id() == 9, "带 id 构造");
    return true;
}

// ---- AOI event surface (P1-3: Enter/Sync/Leave dispatch + ViewerState watermark) ----

// Event-collecting sink: records (kind, observer, subject) in order.
struct AoiEventLog {
    struct Row {
        SceneAoi::Event::Kind kind;
        std::uint64_t observer;
        std::uint64_t subject;
    };
    std::vector<Row> rows;

    void record(const SceneAoi::Event& e) {
        rows.push_back({e.kind, e.observer.value(), e.subject.value()});
    }
    std::size_t count(SceneAoi::Event::Kind kind, std::uint64_t observer,
                      std::uint64_t subject) const {
        std::size_t n = 0;
        for (const auto& r : rows) {
            if (r.kind == kind && r.observer == observer && r.subject == subject) {
                ++n;
            }
        }
        return n;
    }
};

bool test_scene_aoi_enter_events() {
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 20.0f);
    AoiEventLog log;
    aoi.set_event_sink([&log](const SceneAoi::Event& e) { log.record(e); });

    aoi.enter(EntityId(1), {50, 0, 50});
    TEST_ASSERT(log.rows.empty(), "首个实体无事件（无既有观察者）");

    aoi.enter(EntityId(2), {60, 0, 60});
    // Symmetric two sides: 1 receives 2's Enter; 2 receives 1's Sync (initial view baseline).
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Enter, 1, 2) == 1, "观察者 1 收 2 的 Enter");
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Sync, 2, 1) == 1, "观察者 2 收 1 的 Sync 铺底");
    TEST_ASSERT(log.rows.size() == 2, "进场恰两事件");

    // Disjoint entry (outside the radius) emits no events.
    log.rows.clear();
    aoi.enter(EntityId(3), {900, 0, 900});
    TEST_ASSERT(log.rows.empty(), "半径外进场无事件");
    return true;
}

bool test_scene_aoi_view_radius_spans_multiple_grids() {
    // View radius 25 spans 2 cells of a 10-unit grid; scanning only the 3x3 neighborhood would
    // miss the entity at x=55.
    SceneAoi aoi(100.0f, 100.0f, 10.0f, 25.0f);
    aoi.enter(EntityId(1), {35, 0, 35});
    aoi.enter(EntityId(2), {55, 0, 35});
    aoi.enter(EntityId(3), {61, 0, 35});
    const auto visible = aoi.viewers_of(EntityId(1));
    TEST_ASSERT(std::find(visible.begin(), visible.end(), EntityId(2)) != visible.end(),
                "跨越两个网格且在半径内的实体可见");
    TEST_ASSERT(std::find(visible.begin(), visible.end(), EntityId(3)) == visible.end(),
                "候选网格扩展后仍执行精确半径过滤");

    aoi.move(EntityId(2), {75, 0, 35});
    const auto moved = aoi.viewers_of(EntityId(1));
    TEST_ASSERT(std::find(moved.begin(), moved.end(), EntityId(2)) == moved.end(),
                "移动后离开视野的实体不可见");
    return true;
}

bool test_scene_aoi_move_events() {
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 20.0f);
    AoiEventLog log;
    aoi.set_event_sink([&log](const SceneAoi::Event& e) { log.record(e); });

    aoi.enter(EntityId(1), {100, 0, 100});
    aoi.enter(EntityId(2), {110, 0, 110});
    aoi.enter(EntityId(3), {500, 0, 500});
    log.rows.clear();

    // 2 moves away from 1 (out of 1's view) and over to 3 (into 3's view).
    aoi.move(EntityId(2), {510, 0, 510});
    // Observer 1: Leave(2)
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Leave, 1, 2) == 1, "1 视野内 2 离开 → Leave");
    // Observer 3: Enter(2)
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Enter, 3, 2) == 1, "3 视野内 2 进入 → Enter");
    // Observer 2: Leave(1) + Enter(3)
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Leave, 2, 1) == 1, "2 视野内 1 出视野");
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Enter, 2, 3) == 1, "2 视野内 3 进视野");
    // 1 must not receive any event about 3 (1 and 3 were never mutually visible).
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Enter, 1, 3) == 0 &&
                    log.count(SceneAoi::Event::Kind::Leave, 1, 3) == 0,
                "1 与 3 无直接事件");

    // In-view movement → Sync (bidirectional position updates), no Enter/Leave (505 is about
    // 7.1 from 3's (500,500), under radius 20; far enough from 1's (100,100)).
    log.rows.clear();
    aoi.move(EntityId(2), {505, 0, 505});
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Sync, 2, 3) == 1, "仍在视野 → Sync");
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Sync, 3, 2) == 1, "对称 Sync");
    for (const auto& r : log.rows) {
        TEST_ASSERT(r.kind == SceneAoi::Event::Kind::Sync, "视野内移动只产 Sync");
    }
    return true;
}

bool test_scene_aoi_leave_events() {
    SceneAoi aoi(1000.0f, 1000.0f, 100.0f, 20.0f);
    AoiEventLog log;
    aoi.set_event_sink([&log](const SceneAoi::Event& e) { log.record(e); });

    aoi.enter(EntityId(1), {100, 0, 100});
    aoi.enter(EntityId(2), {110, 0, 110});
    log.rows.clear();

    aoi.leave(EntityId(2));
    // Two-way Leave: 1 receives 2's Leave; 2 receives 1's Leave (its own view deregistration).
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Leave, 1, 2) == 1, "观察者 1 收 Leave");
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Leave, 2, 1) == 1, "离开者视野注销收 Leave");
    TEST_ASSERT(!aoi.contains(EntityId(2)), "集合移除");

    // Watermark is clean: the entities 1 can see again do not include 2.
    log.rows.clear();
    aoi.enter(EntityId(4), {105, 0, 105});
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Enter, 1, 4) == 1, "1 正常看见新人");
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Enter, 4, 2) == 0, "2 已离场不被看见");
    return true;
}

bool test_scene_aoi_watermark_driven_by_viewer_state() {
    // Direct ViewerState tests (contract: per-observer watermark over the viewer set): the
    // add/remove return values are the ENTER/LEAVE event criteria; visible is the SYNC criterion.
    ViewerState vs;
    const EntityId a(1);
    const EntityId b(2);

    TEST_ASSERT(!vs.tracked(a), "未登记观察者");
    vs.reset(a);
    TEST_ASSERT(vs.tracked(a) && vs.visible_set(a).empty(), "登记后空视野");
    TEST_ASSERT(!vs.visible(a, b), "空视野不可见");

    TEST_ASSERT(vs.add(a, b), "首次记入 → ENTER");
    TEST_ASSERT(!vs.add(a, b), "重复记入不产事件");
    TEST_ASSERT(vs.visible(a, b), "记入后可见 → SYNC 基准");
    TEST_ASSERT(!vs.remove(a, EntityId(99)), "移除未记入主体 → 无事件");
    TEST_ASSERT(vs.remove(a, b), "移除已记入主体 → LEAVE");
    TEST_ASSERT(!vs.remove(a, b), "重复移除无事件");
    TEST_ASSERT(vs.tracked(a), "空视野仍在册（水位独立于视野内容）");

    // remove_everywhere: drop the subject from every observer's view when it leaves.
    vs.add(a, b);
    vs.add(b, b);
    const auto affected = vs.remove_everywhere(b);
    TEST_ASSERT(affected.size() == 2, "两个观察者均受影响");
    TEST_ASSERT(!vs.visible(a, b) && !vs.visible(b, b), "全局摘除后互不可见");
    return true;
}

bool test_scene_enter_dispatches_aoi_events() {
    // Scene-level wiring: scene.enter/leave go through the AOI event surface (P0-3 set
    // maintenance + P1-3 dispatch).
    Scene scene(8, "events");
    AoiEventLog log;
    scene.aoi().set_event_sink([&log](const SceneAoi::Event& e) { log.record(e); });

    auto a1 = std::make_shared<Avatar>(PlayerId(1), EntityId(11), "A");
    auto a2 = std::make_shared<Avatar>(PlayerId(2), EntityId(12), "B");
    scene.enter(a1, {10, 0, 10});
    scene.enter(a2, {15, 0, 15});
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Enter, 11, 12) == 1,
                "scene.enter 触发 Avatar 实体间 Enter 事件");
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Sync, 12, 11) == 1, "铺底事件对称");

    scene.leave(PlayerId(2));
    TEST_ASSERT(log.count(SceneAoi::Event::Kind::Leave, 11, 12) == 1,
                "scene.leave 触发 Leave 事件");
    return true;
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;

    struct Case {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"scene_owns_entities", test_scene_owns_entities},
        {"scene_enter_leave_avatar", test_scene_enter_leave_avatar},
        {"scene_owns_aoi", test_scene_owns_aoi},
        {"scene_tick_six_phases", test_scene_tick_six_phases},
        {"scene_id_sentinel", test_scene_id_sentinel},
        {"scene_aoi_enter_events", test_scene_aoi_enter_events},
        {"scene_aoi_view_radius_spans_multiple_grids", test_scene_aoi_view_radius_spans_multiple_grids},
        {"scene_aoi_move_events", test_scene_aoi_move_events},
        {"scene_aoi_leave_events", test_scene_aoi_leave_events},
        {"scene_aoi_watermark_driven_by_viewer_state", test_scene_aoi_watermark_driven_by_viewer_state},
        {"scene_enter_dispatches_aoi_events", test_scene_enter_dispatches_aoi_events},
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

    std::cout << "SceneTests: " << passed << " passed, " << failed << " failed" << std::endl;
    return failed == 0 ? 0 : 1;
}
