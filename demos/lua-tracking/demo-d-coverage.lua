-- Demo D (Sidecar Observer) minimal verification: without touching the Lua source,
-- use Lua 5.5 built-in mechanisms to observe table writes and measure whether each
-- write path can actually be captured.
-- Key semantics: __newindex only fires when the key **does not exist in that table**;
-- assigning to an existing key mutates the table directly, bypassing metamethods.
-- This determines the coverage ceiling of the "no source modification" approach.

print("===== Demo D: 写入路径覆盖度验证 =====")
print("验证问题：不改 Lua 源码，能捕获全部写入吗？\n")

-- Observer: attach __newindex on the target table itself (keys must genuinely live
-- in the same table, otherwise the difference cannot be measured)
local function track(name)
  local log = {}
  local t = setmetatable({}, {
    __newindex = function(tbl, k, v)
      rawset(tbl, k, v)   -- actually writes the table (the key exists from now on)
      log[#log+1] = ("%s[%s]=%s"):format(name, tostring(k), tostring(v))
    end,
  })
  return t, log
end

-- Path 1: assigning a new key -> __newindex fires (OK)
print("--- 路径1: 新 key 赋值 ---")
local t1, log1 = track("t1")
t1.hp = 100
print("  捕获: " .. (#log1 > 0 and table.concat(log1, ", ") or "无"))
print("  结论: ✅ 捕获（key 不存在，__newindex 生效）\n")

-- Path 2: reassigning an existing key -> __newindex does NOT fire (the most fatal case)
print("--- 路径2: 已存在 key 再赋值 ---")
local t2, log2 = track("t2")
t2.hp = 100                       -- first time: __newindex fires
local n1 = #log2
t2.hp = 500                       -- second time: key exists, direct mutation, bypasses __newindex
print("  首次后捕获数: " .. n1 .. "，二次赋值后捕获数: " .. #log2 .. "（未增）")
print("  结论: ❌ 未捕获（已存在 key 直改表，绕过元方法）—— 不改源码方案的致命盲区\n")

-- Path 3: rawset bypass
print("--- 路径3: rawset(t, k, v) ---")
local t3, log3 = track("t3")
t3.hp = 100
local n3 = #log3
rawset(t3, "mp", 200)
print("  rawset 前后捕获数: " .. n3 .. " → " .. #log3)
print("  结论: ❌ 未捕获（rawset 是明确的绕过语义）\n")

-- Path 4: direct writes through the C API
print("--- 路径4: C API 直写（lua_setfield / lua_rawset）---")
print("  宿主 C++ 代码 lua_setfield(L, idx, \"gold\", 999) 直改表，")
print("  __newindex 不参与。apollo 的 pyhost/C++ 侧写入正属此类")
print("  结论: ❌ 未捕获\n")

-- Path 5: debug.sethook snapshot backstop (works, but slow)
print("--- 路径5: debug.sethook 快照比对兜底 ---")
local t5 = {hp = 100}
local snap = {hp = "100"}
local hits = 0
debug.sethook(function()
  for k, v in pairs(t5) do
    local ks = tostring(k)
    if snap[ks] ~= tostring(v) then
      snap[ks] = tostring(v)
      hits = hits + 1
      print(("  [hook] 捕获 %s=%s"):format(ks, tostring(v)))
    end
  end
end, "c", 20)
t5.hp = 300
rawset(t5, "mp", 500)
debug.sethook()
print("  hook 捕获数: " .. hits)
print("  结论: ✅ 能兜住上述漏网路径，代价=每 20 条 VM 指令全表快照比对\n")

print("===== Demo D 结论 =====")
print("1. 单靠 __newindex：只捕获新 key；已存在 key 赋值 / rawset / C API 全漏")
print("2. debug.sethook 快照能兜，但有指令级开销 + 延迟 + 大表比对成本")
print("3. 要『零延迟 + 全路径捕获』只能在 ltable.c/lvm.c 实际写入点插入观察")
print("   —— 这是 D 方案的核心代价：fork Lua 5.5.1 源码")
