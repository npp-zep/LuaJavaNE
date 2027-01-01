local java = require("java")

print("=== table 双向互调测试 ===")

-- 测试夹具位于 test/ 目录，先运行 `make test` 将其编译到 out/
local TestBridge = java.import("com.luajava.TestBridge")

-- ===== 方向 A：Lua table -> Java (LuaTable 惰性引用) =====
print("\n--- 方向 A: Lua table -> Java (LuaTable) ---")

local t = {
    name = "world",
    n = 42,
    ok = true,
    x = 5,
    10, 20, 30   -- 数组部分
}

-- Java 端惰性读取（不复制）
print(TestBridge.analyze(t))   -- 期望 name=world n=42 ok=true size=3

-- Java 端遍历键
print("countKeys =", TestBridge.countKeys(t))

-- Java 端原地写回，Lua 侧立即可见（活引用）
print("方向A写回前 t.x =", t.x)
TestBridge.touch(t)
print("方向A写回后 t.x =", t.x, "  fromJava =", t.fromJava)

-- ===== 方向 B：Java Map/List -> Lua (JavaTable 惰性代理) =====
print("\n--- 方向 B: Java Map -> Lua (JavaTable) ---")

local m = TestBridge.makeMap()
print("map.a =", m.a, " map.b =", m.b, " map.c =", m.c)
print("map.size(#) =", #m)

print("遍历 map:")
for k, v in pairs(m) do
    print("  ", k, "=>", v)
end

-- Java Map 可由 Lua 端惰性写入
m.d = 99
print("map.d =", m.d)

print("\n--- 方向 B: Java List -> Lua (JavaTable 列表) ---")

local l = TestBridge.makeList()
print("list[0] =", l[0], " list[1] =", l[1], " list[2] =", l[2])
print("list.size(#) =", #l)

print("遍历 list:")
-- 列表下标 0 基（与 Java.Array 一致），因此用数值 for 或 pairs，而不是 ipairs
for i = 0, #l - 1 do
    print("  ", i, "=>", l[i])
end
for i, v in pairs(l) do
    print("  pairs:", i, "=>", v)
end

-- Java List 可由 Lua 端惰性写回
l[1] = "changed"
print("list[1] 写回后 =", l[1])

print("\n双向 table 互调测试完成")