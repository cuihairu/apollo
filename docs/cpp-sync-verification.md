# C++ 属性同步对照验证报告（C++17 vs Lua 24 例）

- 日期：2026-11-29
- C++ 实现：`modules/script/cpp/property_sync/`（静态库 `apollo::property_sync`，零 apollo 依赖、纯标准库）
- Lua 参照：`modules/script/lua/property_sync/property_sync.lua`（24/24 已验证的语义基线）
- C++ 测试：`tests/test_cpp_property_sync.cpp`（gtest 目标 `cpp_property_sync_tests`，24 例逐例移植 + 同规格压力）
- **状态：已采纳（2026-11-29 用户裁决：C++ 版为热路径实现，Lua 版降级为参考实现）。**

## 一、语义对齐方式

C++ 版不是重设计，是 Lua 版的逐条镜像：

- 同一可见性矩阵、同一 tick 编号（从 1 起，`due = now % period == 0`）、同一水位前推规则、同一 shrink-supersedes-leaf 规则、同一 journal 语义；
- 错误消息逐字沿用 Lua 版 `fail()` 前缀（`property_sync: ...`），移植用例按相同前缀断言；
- Lua 元表拦截写面对应 C++ 代理面：`ent.props()["hp"] = v`、`ent.props()["skills"][2]["level"] = v`，走同一 mark/persist 管道；
- 压力用**同一条确定性 LCG 写轨迹**（同常数、同消费顺序），两侧跑完全相同的 100×5×100 写入序列——收敛态与 journal 逐位可对账。

## 二、逐用例对照表（24/24 × 24/24）

| # | 用例（两侧同名） | Lua | C++ |
| --- | --- | --- | --- |
| 1 | schema_validation_rejects_bad_metadata | PASS | PASS ¹ |
| 2 | schema_defaults_and_bucket_periods | PASS | PASS |
| 3 | write_api_misuse_is_rejected | PASS | PASS ² |
| 4 | observe_api_misuse_is_rejected | PASS | PASS |
| 5 | cell_public_reaches_own_and_other_not_base | PASS | PASS |
| 6 | own_client_exclusive_hidden_from_others | PASS | PASS |
| 7 | other_client_exclusive_hidden_from_owner | PASS | PASS |
| 8 | base_public_reaches_base_only | PASS | PASS |
| 9 | private_stays_authoritative_only | PASS | PASS |
| 10 | midstream_attach_gets_full_snapshot | PASS | PASS |
| 11 | snapshot_excludes_invisible_props | PASS | PASS |
| 12 | reliable_frames_apply_in_order | PASS | PASS |
| 13 | unreliable_coalesces_to_latest_only | PASS | PASS |
| 14 | bucket_throttle_holds_until_due | PASS | PASS |
| 15 | owned_direct_path_leads_broadcast | PASS | PASS |
| 16 | deep_leaf_write_produces_minimal_delta | PASS | PASS |
| 17 | resize_travels_whole_and_replica_parity | PASS | PASS |
| 18 | persistence_channel_separated_from_sync | PASS | PASS |
| 19 | detach_stops_delivery_and_reattach_resnaps | PASS | PASS |
| 20 | same_tick_writes_coalesce_to_final_value | PASS | PASS |
| 21 | deliver_is_idempotent_after_drain | PASS | PASS |
| 22 | converged_replicas_equal_authoritative_views | PASS | PASS |
| 23 | metatable_intercept_matches_explicit_api | PASS | PASS |
| 24 | metatable_intercept_rejects_length_write | PASS | PASS |

**通过率：Lua 24/24，C++ 24/24。** 移植注记（类型系统前移带来的不可表达子断言，均在用例内注释声明）：

1. 用例 1 的「空 layout 必须失败」：C++ spec 用空 vector 表示标量属性，空 layout 不可构造（非法状态编译期即排除）。
2. 用例 3 的 `set("hp", nil)`：Value 是变体类型，nil 写入不可表达（这正是取舍文档「类型安全前移」的收益面）；`resize(-1)` 同理（参数为 uint64）。

C++ 侧另有第 25 个 gtest：一致性压力（见下）。

## 三、一致性压力（同规格同轨迹）

两侧跑**同一条 LCG 轨迹**（LCG MMIX 常数、int64 两补绕转 == uint64 绕转、逻辑右移，逐位一致）：

| 指标 | Lua | C++ |
| --- | --- | --- |
| 规模 | 100 实体 × 5 观察者 × 100 tick | 同 |
| 每 tick 写入 | 21–80（标量/深层叶子/gear 叶子/skills resize/空闲） | 同（同 RNG 消费序） |
| 收敛验证 | **400/400 对逐字段相等** | **400/400 对逐字段相等** |
| 持久 journal | **1073 条，序号连续，无越权属性** | **1073 条，序号连续，无越权属性** |

同一写轨迹两侧收敛到同一状态、同一 journal 条数——交叉验证成立（不是各自跑各自的随机序列）。

Lua 侧双重解释器复核：vcpkg liblua（沙箱宿主桥）与官方 5.5.1 standalone `-O3` 解释器各跑一遍，均 24/24 + 400 对 + 1073 条。

## 四、性能对照（每 tick 耗时，静默机三轮采样）

口径：整个压力面（实体构建 + 100 tick + 8 拍排空 + 收敛验证 + journal 校验）除以 108 tick。两侧同机、同时段、同负载状态采样。

| 构建档 | C++（µs/tick，三轮） | Lua（µs/tick，三轮） | 中位比值 |
| --- | --- | --- | --- |
| **Release -O3**（独立编译：C++ g++ 单 TU；Lua 官方源码 `make MYCFLAGS=-O3`） | 655 / 562 / 593 | 929 / 947 / 828 | **C++ 快 ~1.6×** |
| Debug -O0（门禁树内，C++ gtest vs 沙箱桥 liblua） | 4373 / 4861 / 4281 | 3290 / 3497 / 3629 | C++ 慢 ~1.25× |

如实解读（测量结论，非调优结论）：

1. **Release 档（真实档位）C++ 快 ~1.6×**：同步热路径（每 tick 实体×属性×观察者 diff + 帧拷贝 + 副本应用）原生执行的优势已显形，但幅度远小于取舍文档预估的 10–100×——那是指调优后的原生集成（平坦数据结构、wire 直写、无帧深拷贝），本对照实现与 Lua 版**语义逐位镜像**（包括帧值深拷贝语义），不是调优热路径。本报告不给调优建议。
2. **Debug 档 C++ 反而慢 1.25×**：-O0 下 C++ 标准容器（map/string/variant）未优化代码开销大于 Lua 解释器内循环，属构建档位现象，不代表 Release 行为。
3. 中途修正：C++ 压力循环曾误用深拷贝 `get()` 读行数（Lua 是活表引用读），已改为零拷贝 `rows_size()` 对齐 Lua 引用语义后才采样——上表数字两侧口径一致。
4. 门禁树为 Debug 构建，Release 数字来自独立编译路径（vcpkg Release 依赖本机拉取超时，C++ 侧本就零依赖、Lua 侧用官方源码），方法学已注明。

## 五、四树门禁

| 树 | 结果 |
| --- | --- |
| build（主） | 139/139 |
| build-off-tree2 | 139/139 |
| build-examples | 139/139 |
| build-san-game（ASan+UBSan） | 139/139 |

（137→138→139：Lua 桥 + C++ 套件两个新目标先后入册。san 树 WorldDrainTests 首跑红为已知负载时窗 flake——单跑 1/1 绿、全量重跑 exit 0，与本批改动无关，两轮门禁同签名。）

另：`g++ -O3` 独立编译零告警（修掉三处 narrowing 后），sanitizer 树下 C++ 压力全量过，无内存/UB 告警。

## 六、裁决请求

**建议：采纳 C++ 版为热路径实现、Lua 版降级为参考实现**（取舍文档「接入点一处」方案）：

1. **语义零漂移已被锁定**：24 例同名移植全绿 + 同轨迹压力两侧逐位收敛（400 对/1073 条），漂移风险受同一套用例看管（谁改谁红）。
2. **Release 档 C++ 快 ~1.6×**，且尚未做任何热路径调优（帧深拷贝语义与 Lua 镜像）；接入生产 wire 后的真实差距由后续批次测量。
3. **类型安全前移**兑现：三类非法状态（nil 写、空 layout、负 resize）在 C++ 里不可表达，直接消失。
4. **零侵入兑现**：纯新增模块 + 测试目标，存量零改动。

代价（取舍文档已固化）：失去热更路径——C++ 改同步语义需重编重启；缓解方案（C++ 热路径 + Lua 业务胶水）已在该文档。

**不采纳的代价**：属性同步只能留在 Lua 解释执行（Release 1.6× 与类型安全前移全部放弃）；24 例语义锁仍归 Lua 版所有，后续 C++ 化需重新移植。
