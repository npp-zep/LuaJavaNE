-- examples/bench_calc.lua
-- calc 批量函数基准：预热 + 多次取 best，避免首次分配/调度噪声。
-- 用法:
--   CALC_BENCH_N=1000000 OMP_NUM_THREADS=4 ./luaj.sh examples/bench_calc.lua
-- 可选环境变量:
--   CALC_BENCH_N       数组长度（默认 1000000）
--   CALC_BENCH_WARMUP  预热次数（默认 3）
--   CALC_BENCH_REPS    计时次数，取 best（默认 7）

local calc = require("calc")
local utils = require("utils")

local N       = tonumber(os.getenv("CALC_BENCH_N")) or 1000000
local WARMUP  = tonumber(os.getenv("CALC_BENCH_WARMUP")) or 3
local REPS    = tonumber(os.getenv("CALC_BENCH_REPS")) or 7
local THREADS = os.getenv("OMP_NUM_THREADS") or "default"

-- 输入保持正数且有界：sqrt/pow/exp 都走正常路径
-- 下标 0 基（比照 Java.Array / Java List）
local a = calc.array(N)
local b = calc.array(N)
for i = 0, N - 1 do
    a[i] = 0.5 + (i % 1000) * 0.001
    b[i] = 1.0 + (i % 100) * 0.01
end

local function bench(name, fn)
    for _ = 1, WARMUP do
        fn()
    end
    local best = math.huge
    for _ = 1, REPS do
        local t0 = utils.monotonic_time()
        fn()
        local dt = utils.monotonic_time() - t0
        if dt < best then
            best = dt
        end
    end
    print(string.format("%-12s %8.3f ms", name, best * 1000))
    return best
end

print(string.format("calc bench: N=%d, warmup=%d, reps=%d, OMP_NUM_THREADS=%s",
                    N, WARMUP, REPS, THREADS))
print("function       best")
bench("batch_add",   function() return calc.batch_add(a, b) end)
bench("batch_mul",   function() return calc.batch_mul(a, b) end)
bench("batch_sqrt",  function() return calc.batch_sqrt(a) end)
bench("batch_sin",   function() return calc.batch_sin(a) end)
bench("batch_exp",   function() return calc.batch_exp(a) end)
bench("batch_pow",   function() return calc.batch_pow(a, b) end)
