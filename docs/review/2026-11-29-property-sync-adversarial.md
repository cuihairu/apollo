# 属性同步对抗审查（协议定义 + 数据存储）

- 日期：2026-11-29
- 对象：`modules/script/lua/property_sync/`（参考实现）×
  `modules/script/cpp/property_sync/`（已采纳热路径实现）
- 方法：两侧源码逐行对撞 50 项假设清单 → 存疑项**双面探针实证**
  （/tmp/psync_probe_lua.lua + /tmp/psync_probe_cpp.cpp，Lua 5.5.1
  standalone + C++ g++ 直接驱动库），全部结论有探针输出背书，无单凭读码下判。
- 性质：**审查报告，未落任何修复**——修复方案列出，等用户裁决后另批执行。

## 一、确认的分歧（探针实证）

### F1【高】未初始化标量属性：快照路径 C++ 崩、Lua 静默省略

- 场景：`add_entity` 允许部分初始化（合法 API 形态）；实体带**从未 set 过的
  可见标量属性**，新观察者挂载后 `Sync::tick()` 触发快照。
- Lua：`authoritative_view` 对未设标量赋 `view[name] = nil` → **键省略**，
  tick 正常完成（探针：`view has hp key: false`；`get(hp)` 返回 nil）。
- C++：`ent.scalars_.at(name)` 抛**裸 `std::out_of_range: map::at`**，
  且从 `Sync::tick()` 入口**无捕获直接逃逸**（探针 bisect 定位：崩在首次
  tick 的快照段，非库外调用者问题）。
- 影响面：24 例锁定面未覆盖（现有用例全部全量初始化），但这是
  reachable 生产状态——部分初始化是 add_entity 的设计内用法。
- 修复选项：
  a. C++ `authoritative_view` 跳过未设标量（与 Lua omit-key 逐字对齐；
     后续标量帧到达时 `view[prop] = value` 两侧都收敛）；
  b. C++ `get()` 未设属性抛 `PropertyError`（typed API 无法表达 nil，
     作为 port divergence 记档）。
  （a 是语义锁要求；b 是 typed API 边界表述，两者不冲突。）

### F2【中】journal 叶子路径槽位元素类型：Lua number vs C++ string

- 探针：同一持久叶子写，Lua `path[2]` = `1`（type **number**），
  C++ `path[1]` = `"1"`（**string**，`vector<string>` 载体所限）。
- 影响面：数据存储消费方拿到的 journal 工件类型不同；进 JSON/wire 后
  3 与 "3" 是两种载荷。锁定面未断言 path[2] 类型（压力只对账条数/序号/
  属性归属），故两侧 24/24 仍成立。
- 修复选项：a. 存储层接入时统一规范化（按 Lua 语义 number 化）；
  b. 改 Lua 参考实现 path 槽位为 tostring（参考工件变更，用户拍板）。

### F3【低中】空 layout 字段名校验：C++ 拒、Lua 收

- 探针：`layout = {""}` → Lua **接受**（true），C++ 抛
  `layout fields must be strings`（false）。
- C++ 更严；Lua 接受空字段名后该字段可写可同步（垃圾但自洽）。
- 修复选项：a. Lua 参考实现补同款拒绝（语义锁变更，用户拍板）；
  b. 记档为「C++ 有意加严」，两侧用例各自锁定。

### F4【中】set_leaf 打从未初始化的结构化属性：Lua 裸崩、C++ 干净报错

- 探针：实体无 skills 状态直接 `set_leaf("skills",1,...)`：
  - Lua：`attempt to get length of a nil value`（**不走
    `property_sync:` 错误通道**的裸运行时错，崩在 `#rows`）；
  - C++：干净的 `PropertyError("slot out of range for 'skills': 1")`
    （operator[] 值初始化空 Rows 后走正常范围检查）。
- 修复选项：Lua 参考 `set_leaf` 补 `rows == nil` 守卫走 fail()
  （参考实现变更，用户拍板）；C++ 侧无需动。

## 二、参考实现（Lua）独有隐患——采纳侧已免疫

### F5【中】Lua 标量值无类型校验 → 表值别名直通状态/journal/副本

- Lua `set("hp", t)`（t 为 table）无类型检查：状态、脏标记、journal、
  快照副本全部**持有同一活表引用**，事后改表=改历史。
- C++ `Value` 变体（int64/double/bool/string）结构性排除表值——
  类型安全前移的实际兑现面，采纳侧（C++ 为热路径）无此隐患。
- 处置：记档为 Lua 参考实现已知限制即可（Lua 已降级参考位）；
  若要封死可给 Lua set 补类型断言（用户拍板）。

## 三、协议/存储边界注记（两侧一致、锁定面内，接入批次必须决策）

以下不是分歧，是**两侧共享的设计边界**，wire/存储接线批次（尚未派单）
开工前必须逐条拍板：

1. **path_key 非单射**：`\1` 分隔符拼接，entity/prop 名含 `\1` 可构造
   碰撞（unreliable 合并键 `entity\1path_key` 同理）。wire 层不得复用
   此键构造，需换长度前缀或转义编码。
2. **reliable 断号 = 永久 fail-stop**：gap 检查抛错时 mailbox 未清空、
   副本已部分推进、水位停旧——无恢复 API，重 deliver 同点再炸。
   真链路需补 resync-on-gap（如重快照）语义。
3. **journal 无上限、seq 按排空重计**：不排空无限增长（无背压）；
   跨排空拼接会 seq 撞号，消费方必须按（排空纪元, seq）复合键。
   持久结构属性 resize 每次全量深拷贝入账——存储放大点。
4. **无实体删除语义**：remove_entity 两侧都没有，存储无法表达实体
   消亡（tombstone 缺位）——接入批次必补。
5. **no-op resize 也入账**：n == 现行数的 resize 照常标脏+帧+journal
   （两侧一致，浪费但锁定）。
6. **实体 flush 顺序非契约**：Lua pairs 序（未定义）vs C++ 按 id 序，
   帧交错不同但按实体键应用、终态收敛一致（文档已声明跨类顺序非契约，
   此条延伸到跨实体）。
7. **脏标记图只增不减**：grow 到过的每个 (slot, field) 路径键永久留驻
   dirty/leaf 表（两侧一致；高槽位 churn 场景的内存画像注意点）。
8. **数值类型规范化是 wire 层义务**：Lua 5.5 整数子类型 vs C++
   int64/double 变体，int 与 float 的区分必须在线上协议显式钉死。

## 四、对抗确认的干净面（对撞未破）

- 可见性矩阵、due/水位前推、shrink-supersedes-leaf、快照水位推进：
  两侧逐行同构；
- reliable FIFO 断号检出语义（含 fail-stop 形态）两侧一致；
- unreliable latest-wins + 排序键序（ASCII 下 Lua strcoll ==
  C++ byte 序）一致；
- deliver 幂等、drop-race 丢弃、own_client 属主校验、重复实体、
  journal 通道分离与 seq 重计：一致；
- **改 observe 换 class 双侧同为静默 no-op 保留原 class**（探针：
  两侧均返回 "other"）——一致但属 API 尖角，接入批次考虑补显式报错
  （变更需拍板）；
- 拦截写面（Lua 元表 / C++ 代理）与显式 API 同管道：24 例中 23/24 锁定；
- 同 LCG 轨迹压力两侧逐位收敛（400 对/1073 条）在审查日复跑仍成立。

## 五、修复裁决清单（未落任何改动，等用户令）

| # | 项 | 选项 |
|---|---|---|
| 1 | F1 C++ 快照/get 未设标量 | a 快照跳过（对齐 Lua omit）+ b get 抛 PropertyError 记档；**修后须 24 例双侧回归 + san 树** |
| 2 | F2 journal 槽位类型 | a 存储层规范化；b 改 Lua 参考工件 |
| 3 | F3 空字段名 | a Lua 补拒绝；b 记档 C++ 加严 |
| 4 | F4 Lua set_leaf 裸崩 | Lua 补 nil 守卫走 fail() |
| 5 | F5 Lua 表值别名 | a 记档限制；b Lua set 补类型断言 |
| 6 | §三 8 条边界 | 并入接线批次任务书前置决策项 |

F1 是唯一在**采纳侧（C++）**的高危项；F2/F3/F4 偏参考实现与工件面；
§三 8 条是接线批次的输入，不阻塞当前。
