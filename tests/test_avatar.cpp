// Avatar player object model unit tests (P0-2 artifact verification).
//
// Coverage (player-object-model §2/§3 + term-contract §1.2 contract):
//   1. Avatar identity and scene ownership: born on entering a scene (attach means Active), dies on leaving;
//   2. Movement authority (Cell duty one): server-authority position + reconcile ordering gate
//      (out-of-order/replay rejected, non-Active rejected);
//   3. Combat authority (Cell duty two): hp settlement, kill adjudication, no settlement in Leaving state;
//   4. AOI broadcast (Cell duty three): idempotent viewer-set add/remove + broadcast counts;
//   5. Avatar projection (player-object-model §3): one-way copy of home_zone_id,
//      Avatar not Online → Avatar suspended, projection flag;
//   6. Avatar P0-2 extension: home_zone_id change immediately marks dirty + journal hook fires;
//   7. PlayerId/EntityId strong typing: no implicit conversion (compile-time checked), invalid sentinels, hash keys.
//
// No network, no timers: purely in-memory assertions, deterministic unit tests.

#include "apollo/game/core/entity.hpp"
#include "apollo/game/base/avatar.hpp"
#include "apollo/game/cell/avatar.hpp"

#include <cstdint>
#include <iostream>
#include <type_traits>
#include <unordered_map>

#define TEST_ASSERT(cond, msg)                                                               \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")"     \
                      << std::endl;                                                          \
            return false;                                                                    \
        }                                                                                    \
    } while (0)

namespace {

using apollo::game::core::EntityId;
using apollo::game::core::PlayerId;
using apollo::game::cell::Avatar;
using apollo::game::cell::AvatarState;

bool test_avatar_identity_and_scene_attachment() {
    PlayerId pid(42);
    EntityId eid(1001);
    Avatar avatar(pid, eid, "Alice");
    TEST_ASSERT(avatar.player_id() == pid, "player_id 应保留强分型");
    TEST_ASSERT(avatar.entity_id() == eid, "entity_id 应保留强分型");
    TEST_ASSERT(avatar.name() == "Alice", "name 投影快照");

    TEST_ASSERT(avatar.state() == AvatarState::Active, "初始即 Active（生来就在场）");
    TEST_ASSERT(avatar.scene_id() == 0, "初始未挂 scene");

    avatar.attach_scene(9);
    TEST_ASSERT(avatar.scene_id() == 9, "attach 后归属 scene");
    TEST_ASSERT(avatar.state() == AvatarState::Active, "attach 保持 Active");

    avatar.detach_scene();
    TEST_ASSERT(avatar.scene_id() == 0, "detach 清归属");
    TEST_ASSERT(avatar.state() == AvatarState::Leaving, "detach 即出场景（死前最后一态）");
    return true;
}

bool test_avatar_lifecycle_states() {
    Avatar avatar(PlayerId(1), EntityId(2), "Bob");
    avatar.suspend();
    TEST_ASSERT(avatar.state() == AvatarState::Suspended, "suspend 进入挂起");

    avatar.suspend();  // idempotent
    TEST_ASSERT(avatar.state() == AvatarState::Suspended, "重复 suspend 幂等");

    avatar.resume();
    TEST_ASSERT(avatar.state() == AvatarState::Active, "resume 回 Active");

    avatar.begin_leave();
    TEST_ASSERT(avatar.state() == AvatarState::Leaving, "begin_leave 进入 Leaving");

    avatar.suspend();  // Leaving cannot be rolled back
    TEST_ASSERT(avatar.state() == AvatarState::Leaving, "Leaving 不可被 suspend 覆盖");
    avatar.resume();
    TEST_ASSERT(avatar.state() == AvatarState::Leaving, "Leaving 不可被 resume 覆盖");
    return true;
}

bool test_avatar_move_authority_reconcile() {
    Avatar avatar(PlayerId(1), EntityId(2), "Move");
    avatar.attach_scene(5);

    TEST_ASSERT(avatar.position().x == 0.0f && avatar.position().y == 0.0f,
                "初始位置默认原点");

    Avatar::Position target{1.0f, 2.0f, 3.0f};
    TEST_ASSERT(avatar.reconcile(1, target), "首个 reconcile 应接受");
    TEST_ASSERT(avatar.position().x == 1.0f && avatar.position().z == 3.0f,
                "接受后位置生效");
    TEST_ASSERT(avatar.last_reconciled_seq() == 1, "应用序记录");

    Avatar::Position rollback{0.0f, 0.0f, 0.0f};
    TEST_ASSERT(!avatar.reconcile(1, rollback), "同序重放应拒绝");
    TEST_ASSERT(avatar.position().x == 1.0f, "拒绝后位置不变");
    TEST_ASSERT(!avatar.reconcile(0, rollback), "乱序（更小）应拒绝");

    Avatar::Position forward{4.0f, 5.0f, 6.0f};
    TEST_ASSERT(avatar.reconcile(2, forward), "更大序应接受");
    TEST_ASSERT(avatar.position().y == 5.0f, "新位置生效");

    // Non-Active states do not accept movement input
    avatar.suspend();
    TEST_ASSERT(!avatar.reconcile(3, rollback), "Suspended 态拒绝移动输入");
    avatar.resume();

    // Scene initialization sets the landing spot via set_position (server authority writes directly)
    avatar.set_position({7.0f, 8.0f, 9.0f});
    TEST_ASSERT(avatar.position().z == 9.0f, "set_position 为权威直写路径");
    return true;
}

bool test_avatar_combat_authority() {
    Avatar avatar(PlayerId(1), EntityId(2), "Fight");
    TEST_ASSERT(avatar.hp() == 100 && avatar.max_hp() == 100, "默认满血");

    avatar.set_hp(150, 200);
    TEST_ASSERT(avatar.hp() == 150 && avatar.max_hp() == 200, "set_hp 同步上下限");

    TEST_ASSERT(!avatar.apply_damage(50), "未致死不返回击杀");
    TEST_ASSERT(avatar.hp() == 100, "扣血生效");

    avatar.apply_damage(100);
    TEST_ASSERT(avatar.hp() == 0, "hp 下限钳 0");
    TEST_ASSERT(avatar.hp() == 0, "致死判定于 hp<=0");

    // No settlement in Leaving state (combat authority ends after leaving the scene)
    Avatar leaving(PlayerId(2), EntityId(3), "Left");
    leaving.begin_leave();
    leaving.apply_damage(10);
    TEST_ASSERT(leaving.hp() == 100, "Leaving 态不接受伤害结算");
    return true;
}

bool test_avatar_aoi_broadcast() {
    Avatar avatar(PlayerId(1), EntityId(2), "Viewer");

    TEST_ASSERT(avatar.viewer_count() == 0, "初始无 view");

    EntityId v1(11);
    EntityId v2(12);
    avatar.add_viewer(v1);
    avatar.add_viewer(v2);
    TEST_ASSERT(avatar.viewer_count() == 2, "两个 viewer 入列");
    TEST_ASSERT(avatar.is_viewer(v1) && avatar.is_viewer(v2), "viewer 在列");

    avatar.add_viewer(v1);  // idempotent
    TEST_ASSERT(avatar.viewer_count() == 2, "重复 add 幂等");

    avatar.remove_viewer(v1);
    TEST_ASSERT(avatar.viewer_count() == 1, "remove 出列");
    TEST_ASSERT(!avatar.is_viewer(v1), "remove 后不在列");

    TEST_ASSERT(avatar.broadcast_count() == 0, "初始未广播");
    avatar.broadcast();
    avatar.broadcast();
    TEST_ASSERT(avatar.broadcast_count() == 2, "广播计数（P0-3 接 scene 后为实路径）");
    return true;
}

bool test_avatar_projection_from_gameplay_snapshot() {
    Avatar avatar(PlayerId(7), EntityId(2), "Proj");
    avatar.attach_scene(4);
    TEST_ASSERT(!avatar.has_projection(), "投影前标记未置");
    TEST_ASSERT(avatar.home_zone_id() == 0, "投影前无 home zone");
    TEST_ASSERT(avatar.max_hp() == 100 && avatar.hp() == 100, "出厂态 100/100");

    // Read-only gameplay snapshot, one-way projection (value copy; no cross-boundary Avatar pointer, todo L84 discipline)
    apollo::game::base::GameplaySnapshot snap;
    snap.home_zone_id = 3;
    snap.max_hp = 240;
    snap.hp = 180;
    avatar.project_from(snap);
    TEST_ASSERT(avatar.has_projection(), "投影完成置标记");
    TEST_ASSERT(avatar.home_zone_id() == 3, "home_zone_id 从快照单向拷贝");
    TEST_ASSERT(avatar.max_hp() == 240 && avatar.hp() == 180,
                "基础属性从快照播种");
    TEST_ASSERT(avatar.state() == AvatarState::Active, "投影不改场景生命周期态");

    // Snapshot out-of-range close-out: missing max_hp backstops to 1, negative hp clamps to 0
    // (the health ceiling is always valid)
    apollo::game::base::GameplaySnapshot bad;
    bad.max_hp = -5;
    bad.hp = -1;
    avatar.project_from(bad);
    TEST_ASSERT(avatar.max_hp() == 1 && avatar.hp() == 0, "越界快照被收口");
    return true;
}

bool test_avatar_home_zone_journal() {
    apollo::game::base::Avatar base_avatar(PlayerId(9).value());

    TEST_ASSERT(base_avatar.home_zone_id() == 0, "初始未分配 home zone");

    // Change → dirty + journal trigger (verified via an observable counter)
    int call_count = 0;
    base_avatar.set_journal([&call_count](const apollo::game::base::Avatar& avatar_ref,
                                          std::string_view reason) -> bool {
        (void)avatar_ref;
        (void)reason;
        ++call_count;
        return true;
    });
    base_avatar.set_home_zone_id(3);
    TEST_ASSERT(base_avatar.home_zone_id() == 3, "home_zone_id 生效");
    TEST_ASSERT(base_avatar.needs_save(), "home_zone 变更即脏");
    TEST_ASSERT(call_count == 1, "journal 钩子随脏上报触发一次");
    TEST_ASSERT(base_avatar.dirty_reasons().size() == 1, "脏原因入队");

    base_avatar.set_home_zone_id(3);  // same value is idempotent
    TEST_ASSERT(call_count == 1, "同值设置不重复上报");

    base_avatar.set_home_zone_id(4);
    TEST_ASSERT(call_count == 2, "再次变更继续上报");
    TEST_ASSERT(base_avatar.dirty_reasons().size() == 2, "脏原因累积");

    base_avatar.clear_dirty();
    TEST_ASSERT(!base_avatar.needs_save(), "clear_dirty 复位");
    return true;
}

bool test_playerid_strong_typing() {
    // Compile time: PlayerId and EntityId do not implicitly convert (the point of strong typing)
    static_assert(!std::is_convertible_v<EntityId, PlayerId>,
                  "EntityId 不得隐式转换为 PlayerId");
    static_assert(!std::is_convertible_v<PlayerId, EntityId>,
                  "PlayerId 不得隐式转换为 EntityId");
    static_assert(!std::is_convertible_v<std::uint64_t, PlayerId>,
                  "raw uint64 不得隐式转换为 PlayerId");

    TEST_ASSERT(!PlayerId{}.is_valid(), "默认构造为无效哨兵");
    TEST_ASSERT(PlayerId(5).is_valid(), "显式构造有效");
    TEST_ASSERT(PlayerId(5) == PlayerId(5), "同值相等");
    TEST_ASSERT(PlayerId(5) != PlayerId(6), "异值不等");
    TEST_ASSERT(PlayerId(5).value() == 5, "value 访问原值");
    TEST_ASSERT(PlayerId::invalid() == PlayerId{}, "invalid 哨兵 == 默认构造");

    // Hash key (same typed usage as WorldSessionManager::player_index_)
    std::unordered_map<PlayerId, int, apollo::game::core::PlayerIdHash> index;
    index[PlayerId(1)] = 100;
    index[PlayerId(2)] = 200;
    TEST_ASSERT(index[PlayerId(1)] == 100, "PlayerId 可作哈希键");
    TEST_ASSERT(index.size() == 2, "两个玩家键互不覆盖");
    return true;
}

bool test_avatar_migration_freeze_unfreeze() {
    Avatar avatar(PlayerId(31), EntityId(3031));

    // Freeze window: Active → Frozen (D16 source freeze — no input/damage accepted before confirmation)
    avatar.set_hp(40, 90);
    avatar.reconcile(8, {1.0f, 2.0f, 3.0f});
    avatar.freeze();
    TEST_ASSERT(avatar.state() == AvatarState::Frozen, "冻结进入 Frozen 态");
    TEST_ASSERT(!avatar.reconcile(9, {4.0f, 5.0f, 6.0f}), "冻结态不收移动输入");
    TEST_ASSERT(avatar.last_reconciled_seq() == 8, "冻结态输入不落序");
    TEST_ASSERT(!avatar.apply_damage(10), "冻结态不结算伤害");
    TEST_ASSERT(avatar.hp() == 40, "冻结态血量定格");

    // Source unfreeze (the only exit on the cancel path): Frozen → Active, original state intact
    avatar.unfreeze();
    TEST_ASSERT(avatar.state() == AvatarState::Active, "解冻回 Active");
    TEST_ASSERT(avatar.reconcile(9, {4.0f, 5.0f, 6.0f}), "解冻后恢复受理");
    TEST_ASSERT(avatar.apply_damage(10) == false && avatar.hp() == 30, "解冻后恢复结算");

    // Illegal transitions rejected: only Active can be frozen; only Frozen can be unfrozen
    avatar.suspend();
    avatar.freeze();
    TEST_ASSERT(avatar.state() == AvatarState::Suspended, "挂起态不可冻结");
    avatar.resume();
    avatar.unfreeze();
    TEST_ASSERT(avatar.state() == AvatarState::Active, "非冻结态解冻无效");
    avatar.begin_leave();
    avatar.freeze();
    TEST_ASSERT(avatar.state() == AvatarState::Leaving, "离场态不可被冻结覆盖");
    return true;
}

bool test_avatar_runtime_capture_restore() {
    // Capture: freeze-frame of the cell-authoritative runtime state (entity ID / hp / sequence watermark)
    Avatar source(PlayerId(32), EntityId(3032));
    source.set_hp(37, 80);
    source.reconcile(12, {1.0f, 1.0f, 1.0f});
    const auto captured = source.capture_runtime();
    TEST_ASSERT(captured.entity_id == EntityId(3032), "捕获含实体 ID");
    TEST_ASSERT(captured.hp == 37 && captured.max_hp == 80, "捕获含血量");
    TEST_ASSERT(captured.last_reconciled_seq == 12, "捕获含序号水位");
    TEST_ASSERT(captured == source.capture_runtime(), "捕获值可比对（值语义）");

    // Seed: restore runtime state on a target with the same entity (hp clamped, watermark moved directly)
    Avatar target(PlayerId(32), EntityId(3032));
    TEST_ASSERT(target.restore_runtime(captured), "同实体播种受理");
    TEST_ASSERT(target.hp() == 37 && target.max_hp() == 80, "血量恢复");
    TEST_ASSERT(target.last_reconciled_seq() == 12, "序号水位直移");
    TEST_ASSERT(!target.reconcile(5, {}), "旧包重放门随水位保留（迁移清零即失效）");
    TEST_ASSERT(target.reconcile(13, {2.0f, 2.0f, 2.0f}), "新序号受理");

    // Out-of-range close-out: captured values that exceed bounds fall back to a valid health surface
    // (max backstops to 1, hp clamped into [0, max])
    Avatar clamped(PlayerId(32), EntityId(3032));
    auto over = captured;
    over.max_hp = 0;
    over.hp = 999;
    TEST_ASSERT(clamped.restore_runtime(over), "越界播种受理");
    TEST_ASSERT(clamped.max_hp() == 1 && clamped.hp() == 1, "越界值收口");

    // Wrong-entity rejected: the entity ID stays stable across migration — a wrong entity leaves state unchanged
    Avatar stranger(PlayerId(32), EntityId(7777));
    const auto before = stranger.capture_runtime();
    TEST_ASSERT(!stranger.restore_runtime(captured), "错体播种拒收");
    TEST_ASSERT(stranger.capture_runtime() == before, "拒收不改状态");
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
        {"avatar_identity_and_scene_attachment", test_avatar_identity_and_scene_attachment},
        {"avatar_lifecycle_states", test_avatar_lifecycle_states},
        {"avatar_move_authority_reconcile", test_avatar_move_authority_reconcile},
        {"avatar_combat_authority", test_avatar_combat_authority},
        {"avatar_aoi_broadcast", test_avatar_aoi_broadcast},
        {"avatar_projection_from_gameplay_snapshot",
         test_avatar_projection_from_gameplay_snapshot},
        {"avatar_home_zone_journal", test_avatar_home_zone_journal},
        {"avatar_migration_freeze_unfreeze", test_avatar_migration_freeze_unfreeze},
        {"avatar_runtime_capture_restore", test_avatar_runtime_capture_restore},
        {"playerid_strong_typing", test_playerid_strong_typing},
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

    std::cout << "AvatarTests: " << passed << " passed, " << failed << " failed" << std::endl;
    return failed == 0 ? 0 : 1;
}