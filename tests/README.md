# Apollo 测试套件

## 概述

统一测试树：单 cpp 直编惯例（`TEST_ASSERT` 宏 + `bool test_xxx` 用例 + `main` runner）与 gtest 目标并存，`tests/CMakeLists.txt` 挂 CTest；契约测试三件套注册在 `modules/contract/` 与 `sdks/gen/`，与 tests/ 树共同构成 ctest 全集（主树 139 项、CI 五腿 + coverage——两树注册集不完全重合，见「门禁口径」注记）。

tests/ 下 104 个 `test_*.cpp`，**无未注册孤儿**（2026-11-29 清理后口径）。其余挂在 `tests/CMakeLists.txt` 的 102 条 `add_test` 上。历史清理账：2026-10-15 删初始导入脚手架 8 目标（305c4d6f）；2026-10-16 将 24 个 TEST_ASSERT 套件从 GTest 兜底分支移到顶层注册；**2026-11-29 删除 `APOLLO_BUILD_GTESTS` 死区整块**（tests/CMakeLists.txt 原 :77–:763，`if(GTest_FOUND AND APOLLO_BUILD_GTESTS)` 门内目标四树从不生成、改了也不编译，含其 19 个死区独占源 test_buffer/memory/string/time/terminal/thread_pool/channel/bigworld_api/base_avatar/baseappmgr/core_*/data/net/runtime/gateway_route/gateway_ingress/protocol_bootstrap + 孤儿 test_all_features/test_thread_pool_simple；覆盖早已搬活区，见 todo L118/L122/L168 搬迁注记）——同批删除根 `option(APOLLO_BUILD_GTESTS)`（已无消费者）。

## 门禁口径

四树构建 + CTest 全绿（数字随批增长，各批交付注记为凭；2026-11-29 实测主树 139/139）：

```bash
# 树 1/2：默认树 ON / OFF（GAME_MODULE 开关各验一遍，OFF 验完还原 ON）
cmake -S . -B build && cmake --build build -j && ctest --test-dir build
cmake -S . -B build -DAPOLLO_BUILD_GAME_MODULE=OFF && cmake --build build -j \
  && ctest --test-dir build
cmake -S . -B build -DAPOLLO_BUILD_GAME_MODULE=ON && cmake --build build -j

# 树 3：Examples 树
cmake -S . -B build-examples -DAPOLLO_BUILD_EXAMPLES=ON \
  && cmake --build build-examples -j && ctest --test-dir build-examples
```

san 树（树 4）为独立 sanitizer 配置（`/tmp` 下 ASan+UBSan + `-fno-sanitize-recover=all`），不在上面三条 configure 命令内。

> **注册集分布注记**：本地树与 CI 腿注册集不完全重合（本地有 CI 未见的 AttrSync/SceneScript/ScriptHost/M1 族与 sanitizer 树专属目标）；两树互补，单看一棵树全绿不足为凭，提交须本地树 + CI 收账双侧确认。CI windows Release 腿曾有预存红（`ScriptAsync.CallOutsideCoroutineRejected` SEH）——94c6550c（luaL_error 跨 C++ 帧修复）后五腿 + coverage 全绿，预存红消除。

## 套件分组（按域，实际注册面）

| 域 | 套件（CTest 名，2026-11-29 清理后活区） |
|---|---|
| contract 契约生成（注册于 modules/contract、sdks/gen） | apollo_contract_tests / apollo_contract_gen_compile_test / apollo_gen_golden_check / ContractHandlerTests / RouteVersionCompatSmoke |
| base/core 基础件 | AsyncTests / BytecodeCacheTests(±ToolSmoke) / CryptoTests / LoggerRetrievalTests / LogStructuredTests / MetricsTests / TimerWheelTests / TimerManagerTests / EventLoopHeartbeatTimeoutTests / EventLoopReentrantTests / SharedMemoryChannelTests / VersionStoreTests / apollo_base_tests(±comprehensive) / apollo_core_tests(±comprehensive) |
| runtime 进程面 | apollo_runtime_tests(±comprehensive) / RolloutTests / UpdateContinuityTests / CanaryTests / MigrationChainTests / HostedServicesTests / PatchLoaderTests / DashboardTests(±E2eSmoke) / BiTapTests / QosTests / RestCurlTests / AlertNotifierTests / AlertWebhookTests / ApolloCliTests / ArchiveWriterTests |
| net 网络件 | apollo_net_tcp/reactor/rpc_session/rpc_native_adapter/websocket/http_tests / NetWireTests / LinkTests / LinkRpcTests / LinkTraceTests / ReconnectTests / TlsLinkTests / WsTests / GameConnectionTests / MetricsPushTests / LogPushTests |
| login/gateway 准入与路由 | LoginM1AdmissionTests / LoginChainE2eTests / LoginServiceRegisterTests(±Client) / GatewayM1EgressTests / GatewayPushDownlinkTests / GatewayDrainSwapTests / GatewaySessionResumeTests / GatewayWsIngressTests / GatewayBaseActivationTests / OnlineDirectoryM1ControlTests |
| world/cell/game 会话与玩法 | WorldHostTests / WorldRoleTests / WorldPositionProjectionTests / WorldDrainTests / WorldAppAcceptanceTests / WorldAppM1LinkTests / WorldAppScriptHostTests / WorldCellIndependentSmoke / CellAppTests / CellRegisterTests / CellServerEntrySmoke / SessionWorldTests / AvatarTests / SceneTests / InstanceTests / GameTests / PlayerDirectoryTests / DirectoryMirrorTests / SquadInstanceTests / SquadReservationLedgerTests / SquadWireE2eTests / OrdersTests / RemoteEntityTests / D31FinalTopologyDrill / DevFleetTwoBaseSmoke |
| battle/社交/编队 | BattleRuntimeTests / RngSubstreamTests / BattleOffloadTests / SocialTests / DiscoveryTests / FleetRecoveryTests / FleetRehomeChainTests / SupervisorTests |
| data 持久化 | PersistJournalTests / PersistenceChainTests / RecoveryTests / BaseDatabaseTests / BaseDatabaseProcessSmoke / BaseUpdateMigrationDrill |
| script 脚本域 | ScriptTests / ScriptStateTests / SceneScriptTests / AttrSyncTests / LuaPropertySyncTests / CppPropertySyncTests |
| base 业务 M1 | BaseM1Tests / BaseBusinessWireTests / BaseSquadValidationServiceTests / BaseWorldSquadClientTests / BaseHomeZoneTests / PhaseATests |

## 新增测试惯例

1. 测试文件 `tests/test_<域>.cpp`：`bool test_xxx()` 用例 + `TEST_ASSERT(cond, msg)` 失败即返回 false + `main` 注册表（先例：`test_social.cpp` / `test_metrics.cpp`）。
2. `tests/CMakeLists.txt` 挂 `add_executable` + `add_test(NAME ... COMMAND ...)`；模块源直编（不依赖 GAME_MODULE target 的，照 scene_tests / game_tests 先例列相对路径源）；Windows 分支带 `ws2_32`，MSVC 带 `/utf-8`。
3. 依赖条件 target 的注册用 `if(TARGET …)` 守卫（先例：SessionWorldTests / BaseHomeZoneTests——缺依赖时静默不注册，门禁计数相应变化需留意）。
4. 集成/环境敏感用例（如真广播 loopback）做能力探测降级：不可达环境打 SKIP 按过计（先例：test_discovery.cpp `broadcast_loopback_reachable`）。
5. 时序敏感断言避免跨两次 sleep 的相对比较（CI 高负载抖动面，先例教训：test_time.cpp `test_timer_reset`）。

## 常用命令

```bash
ctest --test-dir build --output-on-failure     # 全量（失败输出）
ctest --test-dir build -R MetricsTests -V      # 单套件
ctest --test-dir build -N                      # 列出全部套件
```

## 历史

本 README 前身为 Actor 框架测试文档（Actor 模块已移除，见 modules/CMakeLists.txt Level 6 注记）；2026-10-07 随 P4-1 文档修订重写为现状口径。
