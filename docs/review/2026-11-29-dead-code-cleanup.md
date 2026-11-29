# 废弃代码清理 + 代码关系盘点（用户令 2026-11-29）

- 范围：C++/CMake 代码面（modules / tests / apps / 根 CMakeLists）
- 方法：目标清单盘点（ninja -t targets）→ 孤儿检测（源文件 × CMake 引用；
  库 × 链接行）→ 死区圈界（python token 级 if/endif 嵌套解析）→ 删除 →
  四树全量重建 + ctest 验证
- 结论先行：**框架有效面 = 14 运行入口 + 41 全链接静态库 + 139 ctest；
  死面 = GTESTS 门内死区一整块（687 行）+ 21 个死文件 + 1 个无消费者
  option，已全部删除。**

## 一、当前框架下的代码关系（有效面）

### 入口层（apps/，14 个真实入口 + 2 工具）

```
仿真服务：world  cellServer  base  login  gateway  database
管理面：  admin  logger  machined  ops_probe  fleetctl
工具链：  apollo_gen（契约代码生成）  apolloc（CLI）  lua_precompile  interfaces
```

### 库层（modules/，41 个静态库，零孤儿）

core_*（config/log/metrics）、net_*（tcp/link/linkrpc/protocol/rpc/ws/http/
tls/discovery/remoteentity/contract_wire 等）、game_*（base/cell/core/session/
world/battle/social/orders/attributes/attrsync）、data_*（cache/orm）、
script（含 lua 桥 + cpp/property_sync 新库）。**每个库都出现在至少一条
可执行链接行里**（build.ninja 链接行全量比对，无 build-but-unlinked 孤儿）。

### 测试层（tests/ + modules/*/tests，主树 139 ctest）

104 个 test_*.cpp 全部挂接（无未注册孤儿）；单 cpp 直编（TEST_ASSERT）
与 gtest 目标并存；契约三件套注册于 modules/contract + sdks/gen。
四树门禁：build / build-off-tree2 / build-examples / build-san-game。

## 二、删除的废弃面（本批）

| 项 | 内容 | 证据 |
|---|---|---|
| CMake 死区 | `tests/CMakeLists.txt` 原 :77–:763 整块：`if(GTest_FOUND AND APOLLO_BUILD_GTESTS)` 门内目标（buffer/channel/bigworld_api/memory/string/terminal/thread_pool/time/core_*/runtime/base_avatar/baseappmgr/gateway_route/gateway_ingress/gateway_drain/protocol_bootstrap/data/net 等）+ 内层错挂 else 的「simple tests 兜底」段（同属死区永不执行） | 四树均 `APOLLO_BUILD_GTESTS=OFF` 配置，门内目标零生成（build.ninja 0 引用实证）；python 嵌套解析证实顶层门无 else、兜底段挂在内层 TARGET 守卫上 |
| 死文件 ×21 | 死区独占源 19（test_base_avatar/baseappmgr/bigworld_api/buffer/channel/core_config/core_lifecycle/core_log/data/gateway_ingress/gateway_route/memory/net/protocol_bootstrap/runtime/string/terminal/thread_pool/time.cpp）+ 未注册孤儿 2（test_all_features.cpp / test_thread_pool_simple.cpp） | 逐文件 grep 全仓 CMake 引用，仅死区引用或零引用；死区覆盖早已搬活区（todo L118/L122/L168 搬迁注记：gateway_route→push_downlink、gateway_drain→drain_swap、ingress→ws_ingress、avatar→base_home_zone 等） |
| 无消费者 option | 根 CMakeLists.txt `option(APOLLO_BUILD_GTESTS ...)` | 删除死区后全仓零引用（workflows/scripts/docs 无引用） |
| 过期文档 | tests/README.md：套件分组表 17 个死套件名、else() 兜底历史叙述、孤儿文件清单、Gate 计数 | 按清理后活区实名单重写 |

**删除不减任何可执行行为**：死区目标在全部四树从不生成，ctest 集合
不变（139 → 139），源文件改动零编译单元。

## 三、核对过但**不删**的面（如实记录）

- `apollo_legacy_compat` 库：在链接行上有消费者，活库不删（名字带
  legacy 不代表死码，以链接证据为准）。
- `modules/*/tests` 各自 CMakeLists（protocol_tests 等）：目标活、在
  ctest 集内。
- `protocol_tests[1]_tests.cmake` 类 ninja 工件：C++20 模块扫描的构建
  中间产物（build 树内、不入库），非仓库死码。
- README 门禁示例命令中的 GAME_MODULE 双跑流程：旧口径但可执行，属
  文档顺手项不属死码，随下次批次顺手刷新（四树现行名：
  build / build-off-tree2 / build-examples / build-san-game）。

## 四、验证

| 树 | 重建 | ctest |
|---|---|---|
| build（主，ninja） | 全量重建 exit 0 | **139/139**（252s） |
| build-off-tree2（Make） | 全量重建 exit 0 | **139/139**（237s） |
| build-examples（Make） | 全量重建 exit 0 | **139/139**（234s） |
| build-san-game（ninja，ASan+UBSan） | no work to do（预期：死区删除不改变任何编译输入） | **139/139**（294s） |

configure 全四树干净；孤儿源复扫零残留；删除前后 ctest 集合逐树同数（139）。

## 五、残留老旧面（未删，挂账待拍板/顺手批）

1. 文档层旧口径：docs/ 内部分历史注记引用已删目标名（如
   docs/review/2026-10-30-actions/* 中的 GatewayRouteTests 字样）——
   历史记录保持原样不改写（审计账原则），仅活文档（README/todo）已刷新。
2. todo.md 中的死区搬迁移注记：历史事实记录，保留。
