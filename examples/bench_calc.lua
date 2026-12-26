local calc = require("calc")
local math = require("math")
local iterations = 500000

print("=== 计算性能对比(500000次) ===")

local start = os.clock()
for i = 1, iterations do
    local _ = calc.add(i, 0.5)
end
print("calc.add:", string.format("%.6f", os.clock() - start), "s")

start = os.clock()
for i = 1, iterations do
    local _ = i + 0.5
end
print("Lua +:", string.format("%.6f", os.clock() - start), "s")

start = os.clock()
for i = 1, iterations do
    local _ = math.sin(i)
end
print("math.sin:", string.format("%.6f", os.clock() - start), "s")

start = os.clock()
for i = 1, iterations do
    local _ = calc.sin(i)
end
print("calc.sin:", string.format("%.6f", os.clock() - start), "s")
