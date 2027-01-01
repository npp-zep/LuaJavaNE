local calc = require("calc")

print("=== 基本函数 ===")
print("pi:", calc.pi())
print("sin(pi/2):", calc.sin(calc.pi() / 2))
print("sqrt(144):", calc.sqrt(144))
print("erf(1):", calc.erf(1))
print("tgamma(5):", calc.tgamma(5))

print("=== 批量运算 (CalcArray) ===")
-- 下标 0 基（与 Java.Array、Java List 一致）：有效范围 0 .. #a-1
local a = calc.array(5)
local b = calc.array(5)
for i = 0, #a - 1 do
    a[i] = (i + 1) * 10
    b[i] = i + 1
end
local c = calc.batch_add(a, b)
for i = 0, #c - 1 do
    print(string.format("  a[%d] + b[%d] = %.1f", i, i, c[i]))
end

local sines = calc.batch_sin(a)
print("sin(a[0]):", sines[0])

print("Calc 示例完成")
