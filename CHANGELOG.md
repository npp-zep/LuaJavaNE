# Changelog

All notable changes to LuaJavaNE will be documented in this file.

## [2.6.0] - 2027-01-01

### Fixed
- **混合参数形状的重载枚举会漏掉正确签名**: `get_possible_arg_types` 用一个共享的 `static char* optPtrs[]` 返回候选表，而签名枚举是递归的——第 2 个参数的递归会把父层正在遍历的候选数组覆盖掉。结果只有“所有参数类型相同”的形状能枚举正确（`(double, double)`、`(int, int)`），混合形状如 `(int, double)` 永远试不到 `(double, double)`，只能掉到反射打分，并按打分结果选错重载：`Math.max(1, 2.5)` 返回 `1`（整数重载 + `lua_tointeger` 对 2.5 取 0）、`Math.max(2.5, 1)` 返回 `1`。现在候选表改由调用方持有（指向不可变静态字符串表），混合形状在快速路径即可正确解析，`Math.max(1, 2.5)` 返回 `2.5`。
- **`LuaRuntime.close()` followed by any API call segfaulted**: `close()` zeroed `statePtr` and the JNI entries dereferenced it without a check. `LuaRuntime` now guards every access with `okState()` (throws `LuaRuntimeError: LuaRuntime has been closed`) and the JNI entries (`doString`/`setGlobal`/`getGlobalObject`/`compile`/`doFile`/`callFunctionMultipleNative`/`registerCallback`) report the same error on `Lptr == 0`.
- **`java.complete(id, value)` lost the value type**: numbers came back as strings and booleans as `nil` because the result was always written with an `'S:'` prefix. `java_complete` now writes `I:`/`N:`/`B:`/`S:`/`O:` by `lua_type`, matching the `checkPromise` parser and `AsyncRunner.serializeScalar` (`Object` values register in the object pool and come back as `O:<id>`).
- **`java.await` coroutine never reported `dead`**: after `lua_resume` the return values stayed on the coroutine stack, so `auxstatus()` saw a non-empty stack and `coroutine.status()` stayed `suspended` — the documented `while coroutine.status(co) ~= "dead"` loop span forever. The `complete` resume path now pops the `nres` values.
- **Promise registry lookup was O(N)**: `promise_find`/`promise_remove` scanned a single linked list, so once many unconsumed promises puled up, every `checkPromise`/`complete`/`await` went linear (200 lookups of a missing id took 190 ms with 200k promises). An id-indexed hash bucket (`promose_hash` + `hnext`, 1024 buckets, grows at 0.75 load) now gives O(1) lookup/removal; the list stays for clean-up traversal.
- **CLI exit code stayed 0 on script errors**: `luaj -e "error('x')"` and a missing script file now exit with 1 (like a missing `--lib` path).
- **`calc.random(min, max)`**: extra arguments were silently treated as 2-argument form, and `(uint64_t)(max - min + 1)` overfowed for extreme intervals; the code now rejects wrong argument counts and computes the span overflow-safe.

### Added
- **MSVC / Windows 支持**: 新增 `native/compat/lj_pthread.h`，Windows 下用 `CRITICAL_SECTION` 模拟 `pthread_mutex_*`（保持 `PTHREAD_MUTEX_RECURSIVE` 语义，异步回调与 `java.yield` 的解锁/重锁行为不变），4 个源文件改用该头；`promise_mutex` 在 Windows 下由 `JNI_OnLoad` 补初始化；`java.yield` 的 `nanosleep` 在 Windows 下改走 `Sleep`；`CalcArray` 的柔性数组在 MSVC 下用 1 元素占位 + `offsetof` 计算分配大小。CMake 增加 MSVC 分支：Windows 不再定义 `LUA_USE_DLOPEN`（`package.loadlib` 走 `LUA_USE_WINDOWS` 的 `LoadLibraryA`）、不链接 `m`/`dl`、x64 加 `/arch:AVX2`、源码按 `/utf-8` 编译、定义 `_CRT_SECURE_NO_WARNINGS` 与 `_CRT_NONSTDC_NO_DEPRECATE` 以消除 C4996 噪声；Sleef 在 MSVC 下自动关闭（仓库自带的 Sleef 头文件依赖 `__attribute__`/`__builtin_*` 等 GNU 扩展），`calc` 回退 libm 标量实现，结果一致；JNI 回退查找新增 `lib/jvm.lib`。`LuaRuntime` 的库搜索路径增加 `luajava.dll` 以及 `build/Release`、`build/Debug`（MSVC 多配置生成器的产物位置）。README 增加 Windows（MSVC）构建小节。
- **ARM64 per-function Sleef selection**: `calc` batch math now chooses Sleef vs libm per function instead of a global switch. On AArch64 the 2-wide Sleef kernels are used for inverse-trig/hyperbolic/log families, while `sqrt` (hardware `fsqrt`), `pow`, `exp/exp2/expm1`, and `sin`/`cos`/`tan` use libm + OpenMP. Measured on Termux at N=10⁶ with stable OMP-build comparisons: `sqrt` 7.1ms → 3.5ms, `pow` 42.4ms → 17.4ms, `exp` 16.8ms → 10.9ms, and vector d2 `sin` 42.0ms vs 18.5ms for libm+OMP (≈2.3× slower). Non-OMP build timings are unreliable under Android's `energy_step` governor (442–2002MHz core scaling), so only OMP-vs-OMP comparisons were used. x86_64 AVX2 keeps Sleef d4 and full parallelism for every function. `examples/bench_calc.lua` now warms up 3 times and reports the best of 7 runs.
- **calc NEON / ISA vectorization**: AArch64 now has explicit NEON 2-wide paths for `batch_add/sub/mul/div` and Sleef AdvSIMD (`d2_*advsimd`) kernels for batch unary/binary math, auto-detected by CMake and falling back to scalar libm when the symbols are unavailable. x86_64 keeps AVX2 4-wide paths with an SSE2 fallback. Linking Sleef now also pulls in the C++ runtime and tlfloat when the static library requires them.
- **CLI `--lib`**: `luaj --lib "a.jar,classes-dir"` registers JARs/directories with the shared `JarLoader` before the Lua runtime is created, so scripts can `java.import` those classes immediately. Comma-separated; a missing/invalid path aborts with exit code 1. Native libraries are not extracted by `--lib` (use `java.load(path, {natives=true})` for that).
- **Java-side API conveniences**: `LuaRuntime.eval(code, args...)` executes a chunk and returns all values, `getFunction(name)` returns a global function (or `null`), and `newTable()` creates an empty live `LuaTable`. `LuaTable` / `LuaFunctionObj` now implement `AutoCloseable` (`close()` == `destroy()`), and passing a `LuaTable` back through `setGlobal` or call arguments restores the original Lua table instead of wrapping it as a Java userdata proxy.
- **Async task timeout exposed**: `java.runAsync` / `java.runAsyncObj` accept a trailing options table `{timeout=<milliseconds>}`, mapped to `LuaAgent.submitTaskFuture(task, timeout, MILLISECONDS)`. Omitting it keeps the existing 300-second default; `timeout=0` disables the limit. A timed-out task completes with `E:Task timeout after N MILLISECONDS`.

### Performance
- **缓存“返回 this”标志**: 复用接收者 userdata 仍要在返回值上做一次身份判断，而判定之前还要跑完整条值转换链（`LuaTable`/`LuaFunctionObj`/`String`/`Boolean`/`Character`/`Number` 逐个 `FindClass`+`IsInstanceOf`，再判 `Map`/`List`，反射路径约 20 次 JNI 调用）。现在方法缓存与反射缓存的条目各多记录一个 `retThis`（`0` 未知 / `1` 上次确实复用了接收者 / `-1` 上次不是），由上次调用的实际结果反推：标志为 `1` 时只需一次 `IsSameObject` 就能直接复用并跳过整条转换链；若某次没有复用则立刻降级为 `-1` 并退回原路径，因此标志不会被固定死（同一方法交替返回 `this` 与新对象时结果始终正确）。只有真的走了复用分支才记 `1`，所以 `String`/数字/布尔/容器返回永远不会带上这个标志（`String#intern()` 仍是 Lua 字符串）。快路径负条目（只能走反射的那些形状）与反射条目互相镜像同一结论：命中负条目时把结论直接作为提示交给反射兜底，反射调用结束后再镜像回来；反射侧的回写时机改到条目建立之后（原先写在结果压栈处，首次调用会写不进去、标志晚一轮生效）。x86_64/JDK 25 实测（N=200000）：`sb:append("x")` 1167.3ms → 888.8ms，`sb:append("y"):append(1)` 2473.6ms → 1854.5ms（相对加缓存前的 1328.3/2815.0 分别快 33%/34%）；镜像与回写时机这两处属于一致性修正，实测（200k 次 794~805ms vs 811~830ms）在噪声范围内、无可测收益。
- **返回值就是接收者时复用 userdata（`return this`）**: `sb:append(x)` 这类返回 `this` 的调用，以往每次都要把返回的对象重新包成一个新 userdata（`new_java_object_ud`：约 8 次 JNI 调用 + 新 global ref + 新弱引用），既浪费又丢失同一性。现在方法调用会记下冒号语法传入的接收者 userdata（`selfIdx`），返回值若与接收者是同一个对象（`IsSameObject`）就直接复用该 userdata：`rawequal(sb:append(x), sb)` 为真，链式调用不再堆积包装对象。复用发生在值转换的最后一环（`java_table_dispatch_ex`），因此 `String`/数字/布尔/`Map`/`List`/数组仍按原规则转成 Lua 原生值——例如 `String#intern()` 依旧返回 Lua 字符串而不是 userdata。x86_64/JDK 25 实测（N=200000）：`sb:append("x")` 1328.3ms → 1167.3ms（约 12%），`sb:append("y"):append(1)` 2815.0ms → 2473.6ms（约 12%），剩余耗时集中在反射兜底的装箱与 `GetMethodID`。
- **JNI 元数据缓存（Lua → Java 调用路径）**: 每次属性访问/方法调用原本都要从零解析目标（`new_method_lookup` → 4^nargs 次 `GetMethodID` 枚举 → 失败再 `getMethods()` 全扫描 + 打分；字段访问要依次探测 4 种签名并清 4 次异常）。新增进程级缓存（1024 桶 FNV-1a 哈希 + `pthread_mutex`，上限 8192 条后整体清空并释放 global ref），按 `类名|成员名|参数形状|分派模式` 缓存四类结果：`jmethodID`（含 `<init>` 构造器）、反射选出的 `Method`/`Constructor` 对象、`jfieldID`（含“确认不存在”的负缓存）、`class_has_method` 的布尔结果（含负结果）。同时把类名改成惰性缓存在 userdata / `MethodLookup` 上，避免每次访问都做 `GetObjectClass + Class.getName + GetStringUTFChars`；键拼接改为自写 `meta_key`（不用 `snprintf`）。x86_64 / JDK 25 实测（N=200000，同一脚本改前改后对比）：`Integer.parseInt` 2194.5ms → 200ms（约 11×）、`String.length` 894.8ms → 163ms（约 5.5×）、实例字段读 694.4ms → 38ms（约 18×）、静态字段读 310.2ms → 35ms（约 9×）、静态字段写 43.5ms → 37ms、构造对象 209.0ms → 209ms（原路径本就只需一次 `GetMethodID`，持平）、反射兜底 `String.split` 1440.7ms → 189ms（剩下部分是 Phase 2 装箱与 `split` 内部的 `Pattern` 编译）。缓存对 `jfieldID` 条目同样持有类的 global ref，避免类卸载后 ID 失效；命中时在锁内 `NewLocalRef`/`NewGlobalRef` 返回副本，异步回调线程调用同样安全。**快路径确认无解的结论也会缓存（负条目）**：混合形状或返回数组/`short`/`char` 的方法本来只能靠反射兜底，以往每次调用都要重跑一遍 4^nargs 组合枚举（每次失败还带一次 Java 异常抛出与清除），现在只付一次。补测混合形状/反射兜底（N=200000，`Short.compare`/`split` 为 N/10，旧版 → 现在）：`Math.max(1, 2.5)` 40611.5ms → 188ms（且结果由错误的 `1` 变为 `2.5`）、`Math.max(2.5, 1)` 7244.9ms → 177ms、`StringBuilder:append(int)` 19234.2ms → 1392.8ms、`Long.compare(1, 2)` 7978.5ms → 170ms、`Short.compare(1, 2)` 7028.4ms → 124ms、`String#split(",")` 1504.6ms → 189ms。

### Changed
- **数组类下标统一为 1 基（**BREAKING**）**: `Java.List` 惰性代理与 `calc` 数组本来就是 1 基，而 `Java.Array`（`java.newArray` / Java 方法返回的数组）是 0 基，三者不一致。现在全部统一为 1 基：有效范围 `1 .. #x`，`#x` 是元素个数；List 的 `pairs` 键也同样变为 `1 .. #x`，`l[#l + 1] = v` 表示追加（等价 `List.add`，`table.insert` 走的也是这条），越界写入报 `list index out of bounds: N (size M)`，非整数键写入报 `list index must be an integer`，读取越界/非整数键返回 `nil`；`calc` 数组与 `Java.Array` 越界均报 `array index out of bounds: N (size M)`。由于下标与 Lua 习惯一致，`ipairs`、`pairs`、`table.insert` 与 `for i = 1, #x` 都能直接使用，无需任何下标换算。示例、`docs/APIs.md`、`docs/Java4Lua.md`、`docs/inner_func.md` 与 JUnit 用例已同步。严格 0 基的旧语义保留在 `0based` 分支（与主线行为不兼容，两个分支的数组下标不能混用）。
- **`java.__agent_exec` hidden**: the unused internal hook was removed from the `java` module table (and its dead C function deleted), so it no longer shows up when inspecting the module. Use the documented `java.complete` / Promise APIs instead.
- **`calc` build options**: Sleef and OpenMP are now explicit compile-time switches — `-DLUAJAVA_ENABLE_SLEEF=OFF` and the new `-DLUAJAVA_ENABLE_OPENMP=OFF` disable the vector/parallel paths entirely. Both default to ON and still fall back to libm / serial loops automatically when unavailable.
- **`calc` module renamed**: the math/SIMD library is now `calc` (`require("calc")`, `luaopen_calc`, `Calc.Array`, `CALC_USE_*` build flags) instead of the old `clac` spelling. Docs, examples, REPL completion and CMake messages were updated; existing scripts must switch to `require("calc")`.
- **`testpkg.TestBridge` moved back into `test/`**: the fixture is now `test/TestBridge.java` (package `com.luajava`) and its demo-style `System.out` calls are replaced by return values asserted in the new JUnit suite `TestBridgeTest`, which covers the same Lua↔Java table interop through the `java.import` path. Release jars no longer carry `testpkg`; `examples/table_bridge.lua` imports `com.luajava.TestBridge` and therefore needs `make test` first.

### Docs
- **`docs/Lua4Java.md` aligned with the current Java API**: fixed the `compile()` example (a chunk must be called before invoking the returned function), documented `LuaTable`/`LuaFunctionObj` type mapping and the `LuaTable` methods, added a `LuaRuntime` method cheat-sheet, a `JarLoader` section (including `natives=true` and warnings), and refreshed the FAQ/type-mapping notes.
- **Consistency pass across README and `docs/`**: documented the async `{timeout=ms}` option (README, `Java4Lua.md`, `AgentV2.md`), the `LuaFunctionObj`/`LuaTable` round-trip mappings, the `calc` rename and its optional Sleef/OpenMP switches (`APIs.md`), fixed the Java snippet fences/comments in README, aligned the `TestBridge` sample with the real fixture, and refreshed doc version footers.
- **数组下标说明随分支同步**: README 类型映射表下新增一段 1 基下标说明（有效范围、追加写法、可用的迭代/插入函数，以及 `0based` 分支的存在），`docs/APIs.md`、`docs/Java4Lua.md`、`docs/Lua4Java.md`、`docs/inner_func.md` 中的下标示例与「0 基」表述全部改为 1 基，`examples/` 下的 `calc` / `table_bridge` 示例同步。

## [2.5.1] - 2026-11-08

### Added
- **`java.load(path, {natives=true})`**: extracts native libraries (`.so` / `.dylib` / `.dll`) bundled in a JAR, filters them by the current `os.name`/`os.arch` platform markers, and registers them through the runtime loader's `findLibrary`, so `System.loadLibrary("foo")` inside JAR classes binds correctly. A plain `System.load` from the application loader cannot reach classes defined by the child loader, which is why the binding goes through `findLibrary`.
- **Unused-path hints**: `java.load` now detects (a) classes shadowed by the application classpath, (b) the same class shipped by two loaded JARs, (c) native entries that match no platform, and (d) duplicate native library names. Each warning is printed to stderr and returned as the second Lua return value (string array, first 10 kept, then `further warnings suppressed`).

### Changed
- **`java.load` returns two values**: the number of newly added entries plus the warning list. Existing single-assignment usage (`local n = java.load(...)`) is unaffected.

## [2.5.0] - 2026-11-08

### Added
- **`java.load(path, ...)`**: attaches JAR/ZIP files or plain class directories to a process-wide `URLClassLoader` at runtime, so `java.import`, `java.createProxy` and `java.runAsync` can reach classes that are not on the startup classpath. Accepts multiple paths, de-duplicates by absolute path, returns the number of newly added entries, and raises a Lua error with the concrete reason on failure. `java.import` now falls back to that loader when JNI `FindClass` misses (the JNI loader cannot see runtime-added URLs).
- **`JarLoader`** (Java): public `load`, `resolve`, `loader()` and `loadedPaths()` helpers.

## [2.4.1] - 2026-11-07

### Added
- **`java.cleanup()`**: a Lua-facing entry point for the existing `java_cleanup` implementation, clearing the whole process-global `java.store` table.
- **Java object arguments in async tasks**: `runAsync` / `runAsyncObj` now accept Java object/array userdata. The C side registers them in a dedicated argument-object pool and passes an `O` hint + id; `AsyncRunner` resolves the id without removing it (overload matching may inspect it multiple times) and releases it in `finally` after the task.
- **`java.await` now works with `runAsync`**: completion resumes the waiting coroutine on the worker thread under `lua_mutex`, with a liveness check so a closed/removed state is not resumed.

### Changed
- **Method calls with 7+ arguments use the reflective path**: signature lookup is limited to 6 arguments to avoid exponential combination search; results are unchanged, only the fast path is skipped.

### Fixed
- **JVM crash for methods with 7+ arguments**: `try_find_method` concatenated up to four candidate signatures per argument into a 128-byte `sig` buffer; seven `int` arguments (and seven `String` arguments) already overflowed the stack (ASan: `stack-buffer-overflow` at `try_method_combinations`). The buffer is now 512 bytes, every append is capacity-checked, and 7+ argument calls fall back to reflection.
- **Unicode corruption in both directions**: Java `char`/`Character` returns were truncated to one byte, Java `String` returns used JNI modified UTF-8 (emoji became 6-byte CESU-8), and Lua UTF-8 strings passed to Java were decoded as modified UTF-8 (emoji became `ð`). All conversions now go through UTF-16 (`GetStringChars`/`NewString`), preserving 4-byte UTF-8 and embedded NULs; invalid bytes and lone surrogates become `U+FFFD`.
- **Java exceptions lost their type and message**: synchronous method calls now report `java.lang.异常类: message`; reflective failures return a dedicated `-2` code so the captured throwable is surfaced instead of a bare "method not found".

## [2.4.0] - 2026-11-06
### Added
- **Python-style multi-line REPL editing**: the JLine REPL now keeps the whole logical block in one editable buffer. Arrow keys move between physical lines first and only switch history at the first/last line (`up-line-or-history`/`down-line-or-history`), a block is submitted by a blank line while a closed single-line statement submits immediately, an unterminated string/bracket keeps the buffer open, multi-line entries stay one history item, and continuation lines use a `>> ` prompt with Lua-keyword auto-indentation (`LuaCompletenessChecker`). Ctrl-C aborts the pending block.
- **`InputCompletenessChecker` SPI**: pluggable `check(buffer)` / `indentationFor(buffer)` used by `LineEditor` to decide continuation vs submission; the Lua implementation lexes short/long strings, long brackets, comments, bracket nesting and block keywords (`if`/`for`/`while`/`do`/`function`/`repeat` → `end`/`until`).
- **OpenMP batch parallelism**: `calc` batch functions now run `omp parallel for` for arrays of 4096+ elements, tunable with `OMP_NUM_THREADS`. On 8 cores, 2M-element `batch_sin` drops from ~0.24 s to ~0.12 s. Builds without OpenMP run serially.
- **Sleef AVX2 vector kernels for batch math**: batch functions now use Sleef `d4` AVX2 vector routines (28 symbols) instead of scalar math; `batch_sqrt`/`batch_abs` use the hardware `sqrtpd`/`vandpd` instructions directly. Array tails and hosts without AVX2 automatically fall back to scalar/libm.
- **Opt-in multi-value async results**: `java.promise(true)` expands an `Object[]` task result into the `M:` protocol, so `checkPromise` and `onComplete` receive one Lua value per element. Elements are length-prefixed (safe for `:`/`|`) and non-primitive elements remain retrievable via `java.getObject`. Without the flag, arrays keep returning `O:id` as before.

### Changed
- **Sleef detection requires headers *and* a linkable library**: header-only detection could enable Sleef without a `libsleef` to link against (undefined symbols at load time), and the old scalar `Sleef_*_f64` names produced implicit declarations. CMake now pairs the header with the library (vendored or system) and otherwise compiles without it; `-DLUAJAVA_ENABLE_SLEEF=OFF` opts out explicitly.
- Batch math results are unchanged numerically (verified over array sizes 3–8191 for every SIMD-vectorized batch function, relative error ≤ 1e-12).

### Removed
- **Unused legacy JNI entry points** (−248 lines): `LuaRuntime.registerJavaMethod`, `LuaPromise.complete`, `LuaPromise.resumeExceptionally`, `LuaRuntime._newAgentState`, plus their only helper `JavaMethodBinding`/`java_method_callback`. None had Java-side declarations or callers.

### Fixed
- **Async result pool eviction was silent**: when more than 10,000 results were left unconsumed, the oldest pins were dropped and `getObject` returned `nil`, indistinguishable from "never existed" or "already taken". Evictions now log a warning (first and every 1000), are tracked in a bounded id set, and `java.getObject` raises `async result N was discarded: ...` for them; `LuaAgent.wasEvicted(id)` and `getRegistryStats()` expose the same information.
- **Async arguments missed several Java types**: `AsyncRunner.convert` only handled `String`/`boolean`/`int`/`long`/`float`/`double`/`byte[]`, so methods taking `short`, `byte`, `char`, `BigInteger`, `BigDecimal` or an enum never matched. These now convert (with range checks for `short`/`byte`, single-character checks for `char`, constant-name lookup for enums), and overload scoring ranks the matching primitive. Numeric-looking Lua strings are also no longer re-rendered as `%.17g`, so large integer strings keep full precision.
- **A dedicated thread was spawned per timed async task**: every `submitTaskFuture` with a timeout started its own `Thread` that slept until the timeout instant, so N pending tasks meant N sleeping threads. All timeout checks now share one daemon `ScheduledThreadPoolExecutor`; a task cancels its pending check when it finishes (`setRemoveOnCancelPolicy(true)`), and the scheduler is torn down by `shutdown()`/`shutdownNow()`.
- **Resource cleanup relied on the deprecated `finalize()`**: `LuaRuntime`, `LuaFunctionObj` and `LuaTable` now register `java.lang.ref.Cleaner` actions that hold only the state pointer and registry ref, so explicit `close()`/`destroy()` and GC cleanup share one idempotent path. `finalize` overrides were removed.
- **Proxies failed on Object and default interface methods**: a handler table that did not define `toString`/`hashCode`/`equals` made the proxy unusable in collections, logging or `Objects.equals` (`NoSuchMethodError`); interface `default` methods also failed. Missing `default` methods now run the Java implementation via `InvocationHandler.invokeDefault`, and missing `toString`/`hashCode`/`equals` fall back to proxy identity semantics. Lua-defined functions still take precedence.
- **Proxy errors read freed JNI memory**: the method name from `GetStringUTFChars` was released before being used by `lua_getfield` and the "not implemented" error message, producing garbled method names. The name is copied into a local buffer before release.
- **Lua integers beyond 32 bits were truncated**: `lua_to_java_object` always boxed Lua integers as `Integer` via a `(jint)` cast, so values like `9007199254740993` came back as `1`. Values that fit in 32 bits still return `Integer`; larger ones now return `Long` with the full 64-bit value.
- **`setGlobal` only accepted strings**: the native setter always pushed a raw `jstring`, so numbers, booleans, Java objects and arrays could only be injected via `doString`. It now takes `Object` and pushes through the normal Java→Lua conversion (numbers/booleans stay native Lua values, objects/arrays become Java userdata). Added `getGlobalObject` for typed reads; `getGlobal` keeps returning the stringified value.
- **Async type hints were ignored**: the `I/D/Z/S` hints built on the Lua side never reached conversion, so booleans were sent as empty strings (`lua_tostring` on a boolean is NULL) and numbers went through `lua_tostring`'s 14-digit formatting. Arguments are now rendered as `%lld` / `%.17g` / `true|false`, and Java uses the hint: `Object` parameters receive `Long`/`Double`/`Boolean` instead of strings, and a Lua float can bind to an integral parameter when it has no fractional part.
- **Instance methods ignored overload scoring**: `AsyncRunner.invokeInstance` used the first convertible overload, while static calls went through `scoreMethodMatch`; instance calls now score all candidates too, so both paths pick the same overload for a given argument list.
- **Java objects returned from Lua were lost as `null`**: `lua_to_java_object` had no `LUA_TUSERDATA` branch, so `Java.Object`, `Java.Class`, `Java.Array` and `Java.Table` values passed back to Java (via `LuaRuntime.callFunction`, `LuaTable.get`, table writes, proxy returns) all became `null`. All four metatables are now mapped to the underlying object with a fresh local reference.
- **Double release of a proxy handler's Lua registry reference**: `LuaInvocationHandler.destroy()` released `statePtr`/`tableRef` while `Cleaner` retained the same values and released them again at GC time (double `luaL_unref` + `lua_state_release_ref`, risking premature `lua_close`). Both paths now share one `Cleaner.Cleanable`, which executes at most once.
- **Unbounded growth of the async result pin pool**: every non-primitive async result was strongly referenced in `LuaAgent.pinnedObjects` until fetched, so ignored results leaked JVM object graphs forever; `unregisterObject` also failed to drop the strong reference. The pool is now FIFO-capped at 10,000 entries, and unregister/get release pins correctly.
- **`java.createProxy` no longer crashes the JVM on malformed input**: the interface-name list is validated before any JNI work — an empty list (including the common mistake of passing the `handler` table first) returns `nil` + `invalid interface list ... expected java.createProxy({interface...}, handler)` instead of dereferencing NULL in `GetObjectClass` (SIGSEGV); non-string interface names report `interface name at index N is not a string`; every JNI step (class lookup, interface-array allocation/fill, `LuaInvocationHandler`/proxy creation, class-loader resolution) is now guarded with NULL/exception checks and fails with a clear Lua error after releasing local refs and the registry reference
- **`java.newArray` rejects negative sizes**: a negative length made `Array.newInstance` throw `NegativeArraySizeException` and return NULL, later crashing on `NewGlobalRef(NULL)`; it now returns `nil` + `array size must be >= 0`

## [2.3.1] - 2026-09-30
### Added
- **List append from Lua**: `l[#l + 1] = v` on a Java `List` now appends via `List.add` (indices within `1..#l` still overwrite via `set`, and `table.insert` works as usual)
- **Java objects callable from Lua (`__call`)**: calling an object `obj(args...)` dispatches to its instance method `call(args...)`, e.g. `Function`-style proxy handlers; a missing `call` method raises a clear `method not found: call` error
- **Lua functions inside Java containers stay callable**: storing a Lua function into a Java `Map`/`List` (or putting one back via `LuaTable.put`) now reads out as the original, directly callable Lua function instead of an opaque userdata (`push_luafunc_to_lua` restores the `LuaFunctionObj` registry reference)
- **`testpkg.TestBridge` ships in the main jar**: `TestBridge.java` moved from `test/` to `java/src/testpkg/` and the Makefile compiles all of `java/src`, so default `make` builds it into `out/` and packs it into `luajava.jar` — `examples/table_bridge.lua` runs out of the box (no `make test` needed) and release packages carry it too

### Fixed
- **List out-of-bounds write now errors clearly**: writing beyond `size + 1` raises `list index out of bounds: N (size M)` instead of triggering an unchecked JNI exception; reads past the end still return `nil` (kept for `#` / `ipairs` termination)
- **`examples/table_bridge.lua` "class not found: testpkg.TestBridge"**: `luaj.sh` previously missed the `out/` directory on the classpath (test classes were only built by `make test`)

## [2.3.0] - 2026-09-30
### Added
- **Bidirectional table interop between Lua and Java** via lazy (live) proxies:
  - **Lua table → Java**: Java receives Lua tables as a live `LuaTable` reference (`get` / `put` / `size` / `keys`), backed by a `luaL_ref` registry reference so reads and writes go straight to the original table without copying. Changes made from Java are immediately visible in Lua, and vice versa.
  - **Java Map/List → Lua**: `Map` and `List` returned from Java (or passed as `@LuaFunction` module return values) are wrapped as lazy `JavaTable` userdata with `__index` / `__newindex` / `__len` / `__pairs` metamethods — Lua can read fields, take `#` length, `pairs` / `ipairs` iterate, and write back in place.
  - **Type-conversion consistency**: tables are now handled at every conversion point — function/`@LuaFunction` arguments and return values, `LuaRuntime.callFunction*`, and overload scoring (`lua_score_with_class` prioritizes `LuaTable` for tables, and `Map`/`Collection` interfaces for container args).
- **JUnit tests**: `TableBridgeTest` (11 cases) covering both directions — Java reading/traversing/mutating Lua tables live-referenced, and Lua reading/`#`/iterating/writing Java `Map`/`List` lazily. Registered in `make test`.

### Fixed
- **JVM SIGSEGV when iterating Java `Map`/`List` from Lua**: `lua_pushcclosure(L, -3, 2)` passed a stack *index* as the C-function pointer, so `pairs`/`ipairs` crashed during iteration. Now pushes the actual closure function.
- **`pairs` over Java `Map` returned stale keys on repeat**: the generic-for `control` value (a string key) was reused as iteration state on the 2nd+ pass; iteration now uses the upvalue ordinal cursor instead of depending on `control`.
- **`#` / `ipairs` on a Java `List` raised on out-of-bounds access**: iteration termination relies on `t[size+1]` hitting the end; the list indexer now returns `nil` for OOB instead of throwing, so exact ranges and `ipairs` terminate cleanly.
- **`@LuaFunction`/`@LuaModule` methods returning `Map`/`List` produced opaque userdata**: the callback return path now routes non-primitive results through `java_table_dispatch`, wrapping containers as `JavaTable` (previously only `new_java_object_ud`), consistent with argument conversion.

## [2.2.7] - 2026-09-05
### Added
- **`java.listall()` to enumerate the cross-state store**: iterates the FNV-1a hash table and returns a `key -> value` Lua table snapshot of all stored entries, e.g. `for k, v in pairs(java.listall()) do ... end`. Entries whose value was degraded to `nil` (unsupported complex types) are skipped. Registered between `fetch` and `deleteStore`; documented in README and `docs/Java4Lua.md`.
- **Module-aware REPL autocompletion**: the JLine completer now covers the full Lua 5.4 standard library (base globals plus `string`, `table`, `math`, `io`, `os`, `coroutine`, `utf8`, `debug`, `package`) and all LuaJavaNE extension libraries (`java`, `calc`, `utils`, `gc`). Typing a dotted prefix like `string.s` or `calc.batch_` only suggests functions of that module; bare words complete keywords, base functions and module names.

### Fixed
- **REPL autocompletion no longer appends a trailing space**: JLine itself appends a space after a completed word whenever the `Candidate` is marked `complete` — even with a `null` suffix. The completer now creates candidates with `complete=false`, so accepting a completion yields `print` / `java.` with no auto-space; whether to add a space is left to the user.
- **REPL continuation prompt (JLine) misjudged indentation when open/close keywords share one line**: `countNesting` only matched lines that were *entirely* a keyword, so a self-closing line such as `if x then print(1) end` was counted as +1 and the REPL wrongly waited for more input in `>>` mode. It now scans tokens and balances same-line pairs — `if..then..end`, `while..do..end`, `for..in..do..end`, `function..end`, standalone `do..end` and `repeat..until` all net to 0, `else`/`elseif` no longer change depth, and keywords inside string literals or `--` comments are ignored.

## [2.2.6.1] - 2026-08-24
### Fixed
- **Release package now includes `LICENSE`**: previous release packages (2.2.6) were missing the license file. `make release` now copies `LICENSE` into the package. Since the release package does not bundle JUnit, the EPL-1.0 license (JUnit's) is intentionally not copied.

## [2.2.6] - 2026-08-23
### Fixed
- `LuaRuntime.compile()` crash on x86_64 Linux — use-after-free resolved via reference counting on `lua_State`: each `LuaFunctionObj` / `LuaInvocationHandler` holds a reference on the state, which is only `lua_close`d when the last reference is released (even if `LuaRuntime.close()` is called first)
- Static-method colon call syntax `Class:method(...)` now correctly strips the implicit class `self` argument, fixing "method not found" for static methods (e.g. `Math:max(10, 20)`)
- `LuaFunctionObj` JNI method names aligned with the Java declarations (`callMultipleNative` / `destroyNative`)
- Dynamic proxy `Object`-returning interface methods (e.g. `Supplier.get()`) now convert boxed/string results to native Lua values instead of opaque userdata, matching Java→Lua argument/return conversion
- **JVM SIGSEGV / wrong-overload calls**: method and constructor overload resolution no longer binds to the first name/arity-compatible method. A per-argument scoring resolver (`lua_score_with_class`) now prefers the exact primitive match (respecting integer range), and only accepts reference parameters assignable from the Lua boxed value — so `sb:append(5)` picks `append(int)`/`append(long)` instead of `append(StringBuffer)` and passing an Integer to the wrong slot no longer crashes the JVM. Method and constructor calls share the same two-phase (pick-best + invoke) resolver, with the fast signature-based lookup still attempted first.
- **JVM SIGSEGV when calling `System.gc()` (or any later full GC) after a static-method call**: static methods dispatched through the auto-detect path (`Class.method(...)` via `new_method_lookup(..., isStatic=-1)`) ended with `DeleteLocalRef(cls)` being called on a **global** reference (the resolved `cls` was `ml->obj`, a `NewGlobalRef`), corrupting the JNI reference table — the next full GC then crashed in `G1FullGCMarker::mark_and_push`. The cleanup guard now only releases `cls` when it is a genuine local reference (`(jobject)cls != ml->obj`); instance/constructor paths continue to free their local `cls` correctly. Verified with `-Xcheck:jni` (no more "Invalid local JNI handle passed to DeleteLocalRef").

### Changed
- Docs: removed the known "compile() crash on x86_64" limitation; documented static-method colon syntax and the refcount-based lifecycle of `LuaFunctionObj`
- **Unified Java array behavior**: arrays returned by Java methods are now wrapped with the same `Java.Array` userdata as `java.newArray` (0-based indexing, `#` length, element read/write); `String[]` returned by Java now reads back as Lua strings, consistent with `java.newArray("String", n)`
- **Completed Java→Lua argument passing** (`LuaRuntime.callFunction*`): previously only `String`/`Double`/`Integer`/`Boolean` were converted (others became `nil`); now all boxed number types, `Character`, arrays (as `Java.Array`) and arbitrary Java objects (as userdata) are passed through consistently, matching the return-value conversion
- `make test` now launches the JVM with `-Xshare:off` to avoid class-data-sharing archive crashes on some JDK 25 sandbox environments

## [2.2.5] - 2026-08-15
### Added
- **Callback-based async consumption**: `java.onComplete(id, callback)` alongside `checkPromise` polling — user picks either style
  - Callback signature `callback(err, result...)`, `err == nil` means success
  - Immediate dispatch when the task already finished (handles race between completion and registration)
  - Auto-cleanup of the PromiseEntry and callback reference after dispatch
- **`java.yield(ms)` wait primitive**: briefly releases `lua_mutex` so background worker threads can run registered callbacks during wait loops (unlike `Thread.sleep`, which does not release the lock)
- **Reflective method invocation fallback**: when regular signature matching fails, falls back to Java reflection (`Method.invoke`) — supports methods returning arbitrary object types (e.g. `java.math.BigInteger`/`BigDecimal`), static method detection, and overload try-and-continue
- **Examples**: `examples/callback.lua` (callback API), `examples/proxy.lua` (dynamic proxy with `java.yield` wait)

### Changed
- Object indexing now **prefers methods over fields** — e.g. `BigDecimal.scale()` calls the method instead of reading the private `int` field
- Async methods now reliably support **multiple arguments** (previously documented as single-arg)
- Docs refresh: README callback API + complete `java.*` API table; callback docs merged into `docs/AgentV2.md` (removed `docs/callback.md`)

### Fixed
- JVM crash (SIGSEGV in G1 GC) in callback examples caused by the main thread holding `lua_mutex` while background callbacks were dispatched — resolved with `java.yield`
- Method-not-found for methods returning concrete object types (e.g. `java.math` core methods)
- Deadlock-prone `Thread.join()` pattern documented in the proxy example (replaced with `java.yield` wait loop)

## [2.2.4] - 2026-07-17
### Added
- **Java arrays as Lua userdata**: automatic array detection and metadata caching when creating Java object wrappers
  - Array length and type info stored in userdata extra slots
  - Proper array element access and `#` length retrieval from Lua side
  - Supports primitive arrays (int[], double[], boolean[]) and object arrays (String[])

### Changed
- **Optimized `java.store` with hash table**: replaced linear linked-list search with FNV-1a hash table
  - O(1) average lookup time vs O(n) linear scan
  - Dynamic bucket resizing at 0.75 load factor
  - Reduced memory overhead with union type for value storage
  - Added `java.cleanup()` for manual GC of store memory
- **Stripped logging from LuaAgent**: removed all `LOGGER.debug/info/warning/severe` calls for production
  - All core functionality preserved (statistics, registry management, thread pool control, timeout handling)

### Fixed
- **CI build failure on GitHub Actions**:
  - Removed non-standard `bits/pthread_types.h` include
  - Fixed JNI `AttachCurrentThread` type warning
  - Updated workflow for multi-platform release artifacts

## [2.2.3] - 2026-07-09
### Added
- **Multi-platform Release**: Linux x86_64, Linux ARM64, macOS ARM64 pre-built packages
- **version.properties**: single source of truth for project version/metadata
- **Examples**: `examples/hello.lua`, `examples/async.lua`, `examples/calc.lua`
- **make release**: one-step packaging into `release/` directory
- **helpRepl()**: separate REPL-specific help message
- Cross-platform LuaRocks support via `LD_PRELOAD` + `LUA_PATH`/`LUA_CPATH` detection

### Changed
- `LuaJMain.java` reads version/copyright/license from system properties
- `luaj.sh` auto-detects Lua module paths on Linux/macOS/Termux
- CI/CD: matrix build for multi-platform releases, fixed test workflow
- `_VERSION` now shows `LuaJavaNE 2.2.3 (Lua x.x.x, PUC-Rio)`

### Fixed
- External Lua C extensions (e.g. `lfs.so`) now load correctly via `LD_PRELOAD`
- Release package now includes `lib/jline.jar`
- `copyright`/`credits`/`license` no longer show duplicate help text

## [2.2.1] - 2026-06-18
🎉 This is the 100th commit of the LuaJavaNE project.
### Added
- **Examples**: `examples/hello.lua` (basic interop), `examples/async.lua` (Agent v2), `examples/calc.lua` (CalcArray)
- **make release**: one-step packaging of `luajava.so`, `luajava.jar`, `luaj.sh`, examples, and docs into `release/`
- `lualibjava_internal.h`: added missing `<pthread.h>` and complete forward declarations for all exported functions
- `CHANGELOG.md` documenting all milestones from v1.0.0 to v2.2.1
### Changed
- Cleaned up stray files (`Review.md`, test artifacts)
### Fixed
- Compilation warning in `lualibjava.c` (array index out of bounds)
- `LD_PRELOAD` pollution in user environment (no longer set by project)

## [2.2.0] - 2026-06-17
### Added
- **Cross-platform LuaRocks support**: `luaj.sh` now auto-detects LUA_PATH/LUA_CPATH via pkg-config, lua5.4, or common paths (Termux, Linux, macOS, Homebrew, MacPorts)
- **Agent v2 async API**: `java.runAsync()`, `java.runAsyncObj()`, `java.getObject()` with thread-pool execution and Promise-based result passing
- **CalcArray batch operations**: `calc.array(n)` creates native double arrays, `calc.batch_add/sub/mul/div/sin` operate in pure C memory (83x faster than Lua table loops)
- Full `cmath` functions in `calc`: `erf`, `tgamma`, `lgamma`, `exp2`, `log2`, `hypot`, `atan2`, `copysign`, `nextafter`, etc.
- `LuaAgent` thread pool with daemon threads, auto-shutdown on `LuaRuntime.close()`
- `LuaRuntime` now implements `AutoCloseable` for try-with-resources
- `AsyncRunner` scoring-based overload resolution for constructors and methods
- JUnit `AsyncTest` (8 tests covering constructor, static/instance, multi-return, errors, concurrent, shutdown)
- Project documentation in `docs/async-api.md`

### Changed
- **Project structure refactored**: Lua source in `lua/`, JNI in `native/jni/`, custom libs in `native/lualib/`, Java in `java/src/`
- **Lua source kept vanilla**: custom libraries registered via `lua_custom_init.c` without patching `linit.c` or `lualib.h`
- `CMakeLists.txt` auto-detects Lua directory with `file(GLOB lua-*)` – no version hardcoding
- `Makefile` unified: `make`, `make ninja`, `make test`, `make junit` targets
- Improved error handling in `checkPromise` (returns error strings, no `lua_error` on 'E' case)

### Fixed
- `PromiseEntry.result` uninitialized causing segfaults
- `checkPromise` not returning error messages properly
- `Makefile` duplicate javac steps breaking jar packaging
- `lualib_async.c` symbol redefinition with `lualibjava.c`

## [2.0.0] - 2026-05-16
### Added
- Multi-thread async Java calls with `java.runAsync()` (worker threads, Promise results)
- `AsyncRunner.runStatic` for reflective Java method invocation
- Calc high-performance math library: basic arithmetic, trigonometric, hyperbolic, random, constants
- `make test` runs JUnit suite (AllTests, PromiseTest, AsyncTest)
- REPL enhanced: `--version` shows C compiler info, `--help` detailed usage, `copyright`/`credits`/`license` commands

### Changed
- Moved from `Lua5.4.8/` flat structure to modular `native/`, `java/`, `lua/` directories
- Custom Lua libraries (`java`, `calc`) now registered via `lua_custom_init.c` instead of patching `linit.c`

### Fixed
- `LuaRuntime.compile()` crash on x86_64 (partially, known issue remaining)
- Various memory leaks and JNI reference management

## [1.0.0] - 2026-05-09
### Initial Release
- Basic Lua ↔ Java bidirectional interop
- `java.import()`, field access, method calls, array handling
- Dynamic proxy (`java.createProxy`)
- Annotation binding (`@LuaModule`, `@LuaFunction`)
- REPL with JLine, history, expression evaluation
- Promise/await coroutine model for async
- `store/fetch/deleteStore` C-side global cache
- Calc math library (basic operations)
