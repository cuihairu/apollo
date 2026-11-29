# Lua 属性同步原型验证报告（APOLLO-LUASYNC-001）

- 日期：2026-11-28
- 待裁决产物：`modules/script/lua/property_sync/property_sync.lua`（纯 Lua，BigWorld 式实体属性同步）
- 验证载体：`tests/test_lua_property_sync.cpp`（ScriptRuntime 宿主桥，三个 gtest 用例）
- 用例与压力脚本：`property_sync_tests.lua`（22 例）、`property_sync_stress.lua`（一致性压力）
- **状态：已裁决（2026-11-29）——C++ 版采纳为热路径实现（见
  `docs/cpp-sync-verification.md`），本 Lua 版降级为参考实现
  （semantic reference），24 例语义锁继续生效。**

## 一、实现范围（派单 6 项清单逐项对账）

| 派单要求 | 实现语义 | 验证用例 |
| --- | --- | --- |
| 1. CELL_PUBLIC / BASE_PUBLIC / OWN_CLIENT / OTHER_CLIENT 四类可见性 | 可见性矩阵：own 看 CELL_PUBLIC+OWN_CLIENT；other 看 CELL_PUBLIC+OTHER_CLIENT；base 看 BASE_PUBLIC；PRIVATE 仅权威端 | 用例 5–9、11 |
| 2. 拥有者 vs 其他客户端两条推送路径 | 拥有者走直接路径（period=1，下一 tick 即达）；其他观察者走广播路径（按属性桶周期节流） | 用例 7、14、15 |
| 3. reliable / unreliable | reliable 每观察者 FIFO 序号 + 断号检出；unreliable 每路径 latest-wins 合并 | 用例 12、13、21 |
| 4. 每属性频率桶 | 桶 period N，`due = now % period == 0`；脏属性等桶到点 | 用例 2、14、15 |
| 5. 快照 + 增量 | 新观察者下一 tick 收全量投影快照 + 水位前推，之后只收增量；中途挂靠/重挂都走快照 | 用例 10、11、19 |
| 6. 持久独立通道 | persistent 属性写即入 journal，独立于观察者、桶与可见性 | 用例 18 + 压力 journal 校验 |
| +（派单实现面）访问器 metatable 拦截写→diff 队列 | `ent.props.hp = 100` 经 `__newindex` 拦截走与 `set()` 完全相同的 mark/persist 管道；`ent.props.skills[2].level = 99` 经行级代理拦截为叶子写 | 用例 23、24 |

## 二、用例清单与通过率

桥（gtest）三层，**3/3 通过**：

1. `ModuleLoadsUnderProductionBudget` — 模块在生产默认预算（每调用 10 万指令、8 MiB 内存）下装载并暴露完整 API 面。
2. `SuiteCasesAllPass` — **24/24 用例通过**（派单要求不少于 12）。
3. `StressConsistency100Entities5Observers100Ticks` — 一致性压力通过（见下）。

22 例清单：

1. schema_validation_rejects_bad_metadata — 非法桶周期/未知可见性/未知桶/坏 layout 全拒
2. schema_defaults_and_bucket_periods — 默认桶 period=1、声明桶生效
3. write_api_misuse_is_rejected — 未声明属性、结构属性误用 set、nil 值、越界槽位、未知字段、重复实体 id 全拒
4. observe_api_misuse_is_rejected — 未知实体、own_client 非拥有者、未知 kind 全拒
5. cell_public_reaches_own_and_other_not_base
6. own_client_exclusive_hidden_from_others
7. other_client_exclusive_hidden_from_owner
8. base_public_reaches_base_only
9. private_stays_authoritative_only
10. midstream_attach_gets_full_snapshot — 中途挂靠拿全量快照，后续只收增量
11. snapshot_excludes_invisible_props — 快照按可见性过滤
12. reliable_frames_apply_in_order — FIFO 全序到达
13. unreliable_coalesces_to_latest_only — 同拍多次写只达最新一帧
14. bucket_throttle_holds_until_due — fast 桶 tick 2 达、slow 桶持旧值到 tick 4
15. owned_direct_path_leads_broadcast — 拥有者 tick 2 即达，广播观察者 tick 4 才达
16. deep_leaf_write_produces_minimal_delta — 深层叶子写只发单帧叶子增量
17. resize_travels_whole_and_replica_parity — 长度变化整 prop 传播且副本一致
18. persistence_channel_separated_from_sync — 无观察者时 journal 照常入账、同步帧不含持久专属流量
19. detach_stops_delivery_and_reattach_resnaps — 摘除停发、重挂重快照
20. same_tick_writes_coalesce_to_final_value — 同拍多次写合并为终值
21. deliver_is_idempotent_after_drain — 取空后再取零帧
22. converged_replicas_equal_authoritative_views — 三类观察者副本与权威投影逐字段相等
23. metatable_intercept_matches_explicit_api — `ent.props.hp = 100` / `ent.props.skills[2].level = 99` 拦截写与显式 API 帧序、水位、journal 完全同管道
24. metatable_intercept_rejects_length_write — 数组长度写拒绝（语言限制如实声明：`#` 只读，resize 保持显式）、未声明属性拦截同样拒

**一致性压力**（确定性 LCG 驱动，可精确复现）：

- 规模：100 实体 × 5 观察者 × 100 tick；每 tick 21–80 次随机写（标量/深层叶子/结构 resize/空闲拍混合）
- 结果：**400 个（观察者, 实体）对全部与权威投影逐字段相等**；持久 journal 1073 条、序号连续、无越权属性混入
- 慢桶（period 7）尾窗以 8 拍空闲排空后才判定收敛

## 三、四树门禁

| 树 | 结果 |
| --- | --- |
| build（主） | 138/138 |
| build-off-tree2 | 138/138 |
| build-examples | 138/138 |
| build-san-game（ASan+UBSan） | 138/138 |

新增桥用例后全树 137 升 138；sanitizer 树下压力全量跑过，无内存/UB 告警。

## 四、Lua 版本口径

- 仓库经 vcpkg 锁定 **Lua 5.5.1**（unofficial-lua，builtin-baseline 固定），高于派单文本提到的 5.4.7。
- 按用户令「使用 lua 最新版本」，原型在 **5.5.1** 上实现并验证（经 ScriptRuntime 5.5 签名宿主桥跑通即证）。
- 代码面刻意收在 5.4 兼容子集内（未用 goto/`<close>`/string.pack 等 5.4+ 边缘面），回退 5.4 解释器不需改代码。

## 五、已知边界（如实声明，非缺陷隐瞒）

1. **止步帧边界**：帧 = 路径 + 值（`{prop}` 或 `{prop, slot, field}`），不做位级 wire 打包；落地 C++ 时由 wire 层接手。
2. **无网络丢包模拟**：reliable 有序性以每观察者序号断号检出验证，unreliable 以 latest-wins 语义验证；真实网络重排/丢失属 wire 层职责。
3. **resize 整 prop 降级**：长度变化发全 prop 帧（BigWorld 同样对结构变化整发）；未做差分编码。
4. **拦截写面的语言边界**：Lua 元表拦得住字段写与行内字段写（`props.hp`、`props.skills[2].level`），拦不住数组长度变化（`#` 只读）——`resize()` 保持显式 API，用例 24 把该边界钉死。
5. **单线程 tick 模型**：原型验证同步语义，不含多线程/多进程（cell-base 跨进程）编排；那是落地时的宿主侧工作。
6. **压力写速率与桶周期是测试参数**，不是性能结论（见下）。

## 六、性能声明

按派单要求：**本报告不含任何性能调优结论**。压力数字（100×5×100、21–80 写/tick）只用于一致性验证的载荷强度，不构成性能评估；帧率/吞吐/内存占用均未测量、不应从本报告外推。

## 七、裁决请求：是否采纳为最终方案

**建议：采纳**——作为属性同步的语义基线（semantic reference），理由：

1. **清单全覆盖且被压力钉死**：6 项派单要求全落地，22 用例 + 100×5×100 逐字段收敛把语义钉死在可复现脚本上。
2. **BigWorld 原版关键语义保真**：可见性矩阵、路径式增量、拥有者直接路径领先广播、快照水位前推（旧写不重发）、持久独立通道，均与原版机制一一对应；简化处全部显式记录（§五），无 invented semantics。
3. **已在本仓 Lua 沙箱（5.5.1）宿主面验证**：不是纸面方案，生产沙箱（指令预算/内存上限/sandbox 白名单）下跑通，落地脚本侧零适配。
4. **sanitizer 全绿**：ASan+UBSan 树下压力全量通过。

采纳后的落地边界（供裁决参考）：模块是纯 Lua 语义参考，进入生产需宿主侧接线（帧 → wire 序列化、tick 驱动接入 WorldApp/cell、journal → 存储通道）；该接线工作量与 wire 协议改动属后续批次，不在本派单内。

**不采纳的代价**：6 项清单语义需在 C++ 侧重新实现并重写同等验证面；本原型的用例矩阵可平移为 C++ 侧验收基线，弃用即重付这部分成本。
