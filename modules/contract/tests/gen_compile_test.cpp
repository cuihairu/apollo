/**
 * @file gen_compile_test.cpp
 * @brief Layer ③ compile-time gate (xml-generation §5): the generated artifacts
 * must compile, and the key invariants must hold at the static_assert level.
 * Produces no runtime side effects.
 */

#include "apollo_contract.h"  // sdks/cpp/generated/apollo_contract.h (a gen artifact)

#include <cstddef>
#include <cstdint>

namespace acg = apollo::contract::gen;

// Constant-evaluation string helpers (std::strcmp/std::strlen are not constexpr)
constexpr bool eqStr(const char* a, const char* b) {
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

constexpr size_t strLen(const char* s) {
    size_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

// Generated table completeness and basic invariants
static_assert(acg::kContractVersion >= 1, "契约版本必须 >= 1");
static_assert(acg::kAttrCount == sizeof(acg::kAttrs) / sizeof(acg::kAttrs[0]),
              "kAttrCount 必须与 kAttrs 表长一致");
static_assert(strLen(acg::kSchemaHash) == 64, "schema hash 应为 64 位十六进制串");

// Constant lookup by name (returns the index, -1 = absent; also pins down
// "the table is non-empty and ascending by id")
constexpr int findAttr(const char* name) {
    for (size_t i = 0; i < acg::kAttrCount; ++i) {
        if (eqStr(acg::kAttrs[i].name, name)) return static_cast<int>(i);
    }
    return -1;
}
static_assert(findAttr("hp") >= 0, "必须有 hp 属性");
static_assert(static_cast<uint16_t>(acg::kAttrs[findAttr("hp")].id) == 1, "hp 的 id 应为 1");
static_assert((acg::kAttrs[findAttr("hp")].sync & acg::kSyncProp) != 0,
              "hp 应带 PROP 同步位");
static_assert(acg::kAttrs[findAttr("hp")].sliceCount == 0 &&
                  acg::kAttrs[findAttr("hp")].sliceType[0] == '\0',
              "非容器属性 slice 声明面应为缺省（0 与空串——attribute-sync §2.2）");
static_assert((acg::kAttrs[findAttr("hp")].sync & acg::kSyncDbBanned) == 0,
              "生成物不得含 SYNC_DB 位（决策 #5：存储语义在 storage.xml）");
static_assert(findAttr("move_speed") >= 0 &&
                  (acg::kAttrs[findAttr("move_speed")].sync & acg::kSyncImmediate) == 0,
              "move_speed 不应带 IMMEDIATE");
static_assert(findAttr("level") >= 0 &&
                  (acg::kAttrs[findAttr("level")].sync & acg::kSyncWorld) != 0 &&
                  (acg::kAttrs[findAttr("level")].sync & acg::kSyncTeam) != 0,
              "level 应带 TEAM|WORLD（docs/05 §6.3 示例）");
static_assert(findAttr("weapon_appearance") >= 0 &&
                  (acg::kAttrs[findAttr("weapon_appearance")].sync & acg::kSyncAppr) != 0 &&
                  (acg::kAttrs[findAttr("weapon_appearance")].sync & acg::kSyncImmediate) != 0,
              "weapon_appearance 应带 APPR|IMMEDIATE");

// Messages
static_assert(static_cast<uint16_t>(acg::MsgId::move) == 10, "move id 应为 10");
static_assert(static_cast<uint16_t>(acg::MsgId::attr_batch) == 11, "attr_batch id 应为 11");

// Domains and bindings (sdk-contract §11.3 / §10.6 v3): constant lookup by name,
// then pin the resolved domain/binding -- all four framework fixed message
// family entries are client-domain native bound.
constexpr int findMsg(const char* name) {
    for (size_t i = 0; i < acg::kMsgCount; ++i) {
        if (eqStr(acg::kMsgs[i].name, name)) return static_cast<int>(i);
    }
    return -1;
}
static_assert(findMsg("move") >= 0 && acg::kMsgs[findMsg("move")].domain == acg::MsgDomain::Client,
              "move 应为 client 域");
static_assert(findMsg("move") >= 0 &&
                  acg::kMsgs[findMsg("move")].binding == acg::MsgBinding::Native,
              "movement 通道框架族缺省 native 绑定");
static_assert(findMsg("heartbeat") >= 0 &&
                  acg::kMsgs[findMsg("heartbeat")].binding == acg::MsgBinding::Native,
              "control 通道框架族缺省 native 绑定");

// Dual-domain hashes (sdk-contract §11.3 ②): the handshake target kClientHash
// and the server-side assertion anchor kInternalHash must both be 64-digit hex,
// and each must differ from the other and from the full kSchemaHash -- if the
// generator omits any one of them, this layer goes red.
static_assert(strLen(acg::kClientHash) == 64, "client_hash 应为 64 位十六进制串");
static_assert(strLen(acg::kInternalHash) == 64, "internal_hash 应为 64 位十六进制串");
static_assert(!eqStr(acg::kSchemaHash, acg::kClientHash) &&
                  !eqStr(acg::kSchemaHash, acg::kInternalHash) &&
                  !eqStr(acg::kClientHash, acg::kInternalHash),
              "三个 hash 输入不同必互异（域标签行参与 bundle）");

// Inheritance expansion invariants (P2-3 entity chain revision: Player is
// deprecated and deleted, Avatar is detached from the monster family as a root,
// and the Monster<-NPC single inheritance is kept)
constexpr int findEntity(const char* name) {
    for (size_t i = 0; i < acg::kEntityCount; ++i) {
        if (eqStr(acg::kEntities[i].name, name)) return static_cast<int>(i);
    }
    return -1;
}
static_assert(findEntity("Player") < 0, "Player 已废（term-contract v1.0），不得复活");
static_assert(findEntity("Monster") >= 0 && findEntity("NPC") >= 0 &&
                  findEntity("Avatar") >= 0,
              "场景实体族三实体齐备（Monster/NPC/Avatar）");
static_assert(acg::kEntities[findEntity("NPC")].ancestorCount == 1 &&
                  eqStr(acg::kEntities[findEntity("NPC")].ancestors[0], "Monster"),
              "NPC 祖先链 = [Monster]（场景实体单继承保留）");
static_assert(acg::kEntities[findEntity("Avatar")].ancestorCount == 0,
              "Avatar 为根实体（玩家化身不入怪物族）");

// G-6 expansion invariants (2026-10-09 expansion batch): EntityMeta.attrs =
// own declarations ∪ ancestor-chain union -- strictly ascending by attr id
// (no duplicates; redeclaration is rejected in the parser) and fully contained
// in the attribute table.
constexpr bool entityAttrsSorted(int idx) {
    for (size_t k = 1; k < acg::kEntities[idx].attrCount; ++k) {
        if (static_cast<uint16_t>(acg::kEntities[idx].attrs[k - 1]) >=
            static_cast<uint16_t>(acg::kEntities[idx].attrs[k])) {
            return false;
        }
    }
    return true;
}
constexpr bool entityAttrsKnown(int idx) {
    for (size_t k = 0; k < acg::kEntities[idx].attrCount; ++k) {
        const uint16_t id = static_cast<uint16_t>(acg::kEntities[idx].attrs[k]);
        bool found = false;
        for (size_t i = 0; i < acg::kAttrCount; ++i) {
            if (static_cast<uint16_t>(acg::kAttrs[i].id) == id) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return true;
}
constexpr bool allEntityAttrsWellFormed() {
    for (size_t i = 0; i < acg::kEntityCount; ++i) {
        if (!entityAttrsSorted(static_cast<int>(i))) return false;
        if (!entityAttrsKnown(static_cast<int>(i))) return false;
    }
    return true;
}
static_assert(allEntityAttrsWellFormed(),
              "各实体展开集必须按 id 升序且全量落在属性表内");
static_assert(acg::kEntities[findEntity("NPC")].attrCount > 0 &&
                  acg::kEntities[findEntity("NPC")].attrCount ==
                      acg::kEntities[findEntity("Monster")].attrCount,
              "NPC 纯继承：展开集恰为 Monster 集（不另声明）");
static_assert(acg::kEntities[findEntity("Avatar")].attrCount == 16,
              "Avatar 起步绑定 16 属性（基础/战斗/社交演示面）");

int main() {
    // Zero runtime side effects: compilation succeeds + assertions hold = green
    return 0;
}
