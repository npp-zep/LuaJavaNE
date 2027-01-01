# LuaJavaNE - Lua 端调用 Java API 参考手册

本文档面向使用 **LuaJavaNE** 的 Lua 开发者，介绍如何在 Lua 脚本中无缝调用 Java 类库、对象、数组和异步任务。

> 所有示例均假设已通过 `local java = require("java")` 加载了 `java` 模块。

---

## 1. 加载 Java 模块

在 Lua 脚本中，首先需要引入 `java` 模块：

```lua
local java = require("java")
```

该模块提供了所有与 Java 交互的入口。

---

## 2. 导入 Java 类

使用 `java.import(类全名)` 获取 Java 类的引用（相当于 Java 的 `Class` 对象）。

```lua
local String = java.import("java.lang.String")
local ArrayList = java.import("java.util.ArrayList")
local HashMap = java.import("java.util.HashMap")
local System = java.import("java.lang.System")
```

**注意**：类名必须使用全限定名（包名 + 类名），例如 `"java.lang.String"`。

### 2.1 运行期加载 JAR（java.load）

对于不在 classpath 中的类，可在运行期把 JAR/ZIP 或散装 class 目录附加进来，然后再 `import`：

```lua
java.load("libs/mylib.jar")
local Greeter = java.import("demo.Greeter")
print(Greeter.hi("lua"))
```

- 支持多个路径：`java.load("a.jar", "b.jar")`；也支持目录：`java.load("build/classes")`。
- 返回值是本次新增的条目数；重复加载同一路径返回 `0`。
- 路径按当前工作目录解析，内部会规范化为绝对路径。
- 加载失败直接抛出 Lua 错误，例如：
  - `java.load failed: java.io.IOException: path not found: /abs/nope.jar`
  - `java.load failed: java.io.IOException: not a jar/zip file: /abs/foo.txt`

命令行也可以用 `--lib` 在解释器启动前注入 JAR（逗号分隔，路径可为 JAR 或 classes 目录）：

```bash
./luaj.sh --lib "libs/a.jar,libs/b.jar" script.lua
```

`--lib` 只注册类路径，不解压 JAR 内本地库；需要 `.so` 时仍用脚本内的 `java.load(path, {natives=true})`。

#### 2.1.1 加载带本地库的 JAR

很多 JNI 库把 `.so` / `.dylib` / `.dll` 一并打进 JAR，并在类里调用 `System.loadLibrary("foo")`。默认不会处理，需要显式打开：

```lua
local added, warnings = java.load("libs/native-lib.jar", {natives=true})
for _, w in ipairs(warnings) do
    print("[warn] " .. w)
end

local Calc = java.import("demo.Calc")
print(Calc():add(2, 3))     -- 绑定成功后可正常调用 native 方法
```

- 选项表必须放在参数末尾，可与多路径组合：`java.load("a.jar", "b.jar", {natives=true})`。
- 只提取与当前平台（`os.name` + `os.arch`，如 `linux-x86_64`）匹配的条目；路径里带 `windows-x86_64`、`aarch64` 等其它平台标记的会被跳过。
- 库名按文件名推导：`libcalc.so` / `calc.dll` → `System.loadLibrary("calc")` 可绑定。
- 解压目录为 `java.io.tmpdir/luajavane-natives/<指纹>`，指纹包含 JAR 路径、大小与修改时间。
- 为什么必须这样做：JVM 按“声明 native 方法的类所属加载器”查找 native 实现，父加载器 `System.load` 的库对子加载器定义的类不可见；这里通过重写 `findLibrary` 把提取路径交给 JVM。

**告警**：以下情况会打印到 stderr，并作为 `java.load` 的第二个返回值（字符串数组）返回，最多 10 条，之后折叠为 `further warnings suppressed`。

| 场景 | 告警内容 |
|---|---|
| classpath 已提供同名类 | `class X is already provided by the application classpath; the copy in <jar> is shadowed` |
| 两个已加载 JAR 含同名类 | `class X exists in both <a> and <b>; the copy in <b> will not be used` |
| 告警本地库但无匹配平台 | `no native library matching <platform> found in <jar> (N entries skipped)` |
| 同名本地库来自不同 JAR | `native library 'x' already provided by <a>; ignoring <b>` |

**限制**：

| 项 | 说明 |
|---|---|
| 类卸载 | JVM 不支持卸载类，加载后常驻；同路径重复 `java.load` 不会重新读取 |
| 委派顺序 | 父加载器优先，classpath 中已有同名类会胜出（加载时给出告警，但不会改变结果） |
| 资源 | `getResource`、`ServiceLoader`（线程上下文加载器）看不到仅由该 JAR 提供的资源 |
| native 库 | 需 `{natives=true}`；且 JAR 代码必须自己调用 `System.loadLibrary` / `System.load`，仅声明 native 方法不会自动绑定 |
| 平台 | 只提取当前平台条目；`java.io.tmpdir` 不可写会直接失败 |
| 文件锁 | `URLClassLoader` 持有 jar 句柄，Windows 下运行期无法删除/覆盖该文件 |
| 作用域 | 进程级共享（与 `java.store` 一致），跨 `LuaRuntime` 可见 |
| 格式 | 只支持含 `.class` 的 jar，不支持 Android dex |

`java.load` 会执行 JAR 中的代码（含本地库），只应加载可信文件。`java.createProxy` 的接口、`java.runAsync` 的类名同样可以指向已加载 JAR 中的类型。

---

## 3. 创建 Java 对象（调用构造器）

导入的类本身可被当作**构造函数**调用，使用 `类:new(参数...)` 或直接 `类(参数...)` 创建实例。

```lua
-- 两种写法等价
local s1 = String:new("Hello")
local s2 = String("World")          -- 直接调用

local list = ArrayList()
list:add("a")
list:add("b")
```

如果构造器需要多个参数，直接传入即可，Lua 类型会自动转换为对应的 Java 类型（见后文“类型映射”）。

---

## 4. 调用实例方法

通过 `对象:方法名(参数...)` 调用实例方法。

```lua
local s = String("LuaJavaNE")
print(s:length())          -- 输出: 9
print(s:substring(0, 4))   -- 输出: "LuaJ"
print(s:indexOf("Java"))   -- 输出: 3
```

**重载方法**：LuaJavaNE 会根据参数类型和数量自动匹配最合适的重载版本。

---

## 5. 调用静态方法

通过 `类.方法名(参数...)` 调用静态方法，也支持冒号形式 `类:方法名(参数...)`。

```lua
local System = java.import("java.lang.System")
local Math = java.import("java.lang.Math")

-- 获取系统属性（点号或冒号均可）
local version = System.getProperty("java.version")
print(version)

-- 数学函数
local pi = Math.PI              -- 获取常量（静态字段，无需括号）
local maxVal = Math:max(10, 20) -- 冒号形式调用静态方法
```

**注意**：静态方法和静态字段既可用 `类.方法(...)` 也可用 `类:方法(...)`。
冒号形式传入的类本身会被自动识别并剥离，不会作为实参参与签名匹配，因此 `Math:max(10, 20)` 与 `Math.max(10, 20)` 等价。

---

## 6. 访问和修改字段

### 6.1 实例字段

直接使用 `对象.字段名` 读取或赋值。

```lua
local p = java.import("java.awt.Point"):new(10, 20)
print(p.x)   -- 输出 10
p.x = 100
print(p.x)   -- 输出 100
```

### 6.2 静态字段

通过类对象访问。

```lua
local Math = java.import("java.lang.Math")
print(Math.PI)   -- 输出 3.1415926535898
```

同样可赋值（如果字段不是 final）。

> **注意**：对象访问时**方法优先于字段**——当对象同时存在同名方法和字段时，`对象:名字` 会调用方法而非读取字段（如 `BigDecimal.scale()` 调用的是方法，而不是读取其私有 int 字段）。仅当不存在同名方法时才按字段读取。

---

## 7. 创建 Java 数组

使用 `java.newArray(类型名, 长度)` 创建基本类型或对象数组。

支持的 `类型名`（仅以下四种，其他类型名会报 `unsupported array type`）：
- `"int"` / `"java.lang.Integer"`
- `"double"` / `"java.lang.Double"`
- `"boolean"` / `"java.lang.Boolean"`
- `"String"` / `"java.lang.String"`

```lua
-- 创建 int 数组
local intArr = java.newArray("int", 5)
intArr[0] = 10   -- 索引从 0 开始（与 Java 一致）
intArr[1] = 20
print(intArr[0]) -- 输出 10
print(#intArr)   -- 输出 5（数组长度）

-- 创建 String 数组
local strArr = java.newArray("String", 3)
strArr[0] = "a"
strArr[1] = "b"
```

**索引**：数组索引从 **0** 开始（与 Java 一致），越界访问（`idx < 0` 或 `idx >= 长度`）会抛出 `array index out of bounds` 错误；`#arr` 返回数组长度。

**行为统一**：Java 方法返回的数组（如 `String[]`、`int[]`）与 `java.newArray` 创建的数组使用完全相同的 `Java.Array` 包装，同样支持 0 基索引、`#` 长度和元素读写。元素读取时：`int`/`double`/`boolean` 基本类型转为对应的 Lua 值，`String` 转为 Lua 字符串，其他对象元素包装为 Java 对象 userdata。

**错误处理**：`长度` 为负数时返回 `nil` 与 `array size must be >= 0`；不支持的 `类型名` 返回 `nil` 与 `unsupported array type: 类型名`。

---

## 8. Table 双向互调（Lua ↔ Java）

Lua 的 table 与 Java 的容器/引用之间支持**惰性活引用**互调：传递的是原对象的引用而非拷贝，一侧的读写另一侧实时可见。

### 8.1 Lua table → Java（LuaTable 活引用）

Lua 的 table 可直接作为 Java 参数传入，Java 侧以 `com.luajava.LuaTable` 接收。`LuaTable` 持有 Lua 注册表引用，`get`/`put`/`size`/`keys` 每次经 JNI 直接读写原表。

```lua
-- Lua 侧：调用接收 LuaTable 的 Java 方法
local TestBridge = java.import("com.luajava.TestBridge")  -- 测试夹具，见 test/TestBridge.java
local t = { name = "lua", n = 5, x = 5 }
TestBridge.analyze(t)   -- Java 读取字段
TestBridge.touch(t)     -- Java 原地修改（x 变为 10 倍）
print(t.x)              -- 50（Java 写入后 Lua 立即可见）
```

> `TestBridge` 是 `test/` 下的测试夹具，运行 `make test` 后位于 `out/`；后续小节沿用该 import。

```java
// Java 侧（与 test/TestBridge.java 一致）
public static String analyze(LuaTable t) {
    return "name=" + t.get("name") + " size=" + t.size();
}
public static void touch(LuaTable t) { t.put("x", 50); }
public static long countKeys(LuaTable t) {
    return (long) t.keys().length;     // 遍历键
}
```

### 8.2 Java Map/List → Lua（JavaTable 惰性代理）

Java 方法返回（或 `@LuaFunction` 模块方法返回）的 `java.util.Map` / `List`，会包装成带 `__index`/`__newindex`/`__len`/`__pairs` 元表的惰性 userdata，Lua 可像普通表一样读取、遍历、取 `#` 长度、写回。

```lua
local m = TestBridge.makeMap()          -- 返回 Map
print(m.a)                              -- 读取字段
print(#m)                               -- Map 取 entry 数量
for k, v in pairs(m) do print(k, v) end -- 遍历
m.d = 99                                -- 写回，Java 侧 Map 实时更新

local l = TestBridge.makeList()         -- 返回 List
print(l[0])                             -- 读取（下标从 0 开始，与 Java.Array 一致）
print(#l)                               -- 长度（元素个数，等于最大下标 + 1）
for i = 0, #l - 1 do print(i, l[i]) end  -- 遍历用数值 for 或 pairs
for i, v in pairs(l) do print(i, v) end  -- pairs 的键同样是 0 基
l[1] = "changed"                        -- 写回
l[#l] = "y"                             -- 追加（0 基写法）：l[#l] = v 等价 List.add
l[#l + 1] = "z"                         -- 追加（1 基写法，同样等价 add）
table.insert(l, "w")                    -- 追加：table.insert 就是写 l[#l+1]，同样可用
```

写回规则：下标在 `0..#l - 1` 内为**覆盖**（`List.set`），`#l` 与 `#l + 1` 都视为**追加**（`List.add`）——后者是为了兼容 `l[#l+1] = v` 与 `table.insert` 这类 1 基写法。写入 `#l + 1` 之外会明确报错 `list index out of bounds: N (size M)`，非整数键写入报 `list index must be an integer`。读取越界（含负下标、非整数键）返回 `nil`。

> `Java.Array`、`Java.List` 代理以及 `calc` 数组的**下标统一都是 0 基**（与 Java 一致）：有效范围 `0 .. #x - 1`，`#x` 是元素个数。所以遍历请用 `for i = 0, #x - 1` 或 `pairs`——不要用 `ipairs`（它从 1 开始、会跳过第 0 个元素）。追加两种写法都收（`x[#x] = v` 与 `x[#x+1] = v`），因此 `table.insert(x, v)` 也能正常工作。

### 8.3 table 内函数 & 可调用 Java 对象

**Lua 函数可存进 Java 容器，读回仍是可直接调用的 Lua 函数**：存入 `Map` / `List`（或经 `LuaTable.put` 放回表）的 Lua 函数以注册表引用（`LuaFunctionObj`）持有，读回时还原为原函数。

```lua
local m = TestBridge.makeMap()
m.fib = function(n)                      -- 存进 Java Map
    if n < 2 then return n end
    return m.fib(n - 1) + m.fib(n - 2)   -- 读回并调用
end
print(m.fib(10))                         -- 55

local l = TestBridge.makeList()
l[0] = function(a, b) return a * b end   -- 存进 Java List（下标 0 基）
print(l[0](6, 7))                        -- 42
```

**Java 对象可直接调用（`__call`）**：`obj(args...)` 会调用其实例方法 `call(args...)`，例如 `java.util.function.Function` 风格的代理对象；对象没有 `call` 方法时明确报错 `method not found: call`。

```lua
-- 假设 proxy 是实现 Function 的代理（handler 里有 call 函数）
print(proxy(3))      -- 等价 proxy:call(3)
```

### 8.4 类型映射小结
- Lua `table`（作参数/返回值）→ `com.luajava.LuaTable` 惰性引用
- Java `Map` / `List` / `Collection`（作返回值）→ Lua 惰性容器 userdata
- 重载方法评分：table 参数优先匹配 `LuaTable`；容器参数可匹配 `Map` / `Collection` 接口

---

## 9. 动态代理（Lua 表实现 Java 接口）

使用 `java.createProxy({接口名列表}, handler表)` 创建 Java 代理对象，其中 `handler` 表需包含对应接口方法的 Lua 函数。接口方法被调用时派发到 handler 表中**同名（区分大小写）**的 Lua 函数，第一个参数 `self` 为 handler 表。

handler 表未定义某个方法时：接口的 `default` 方法执行 Java 默认实现；`toString`/`hashCode`/`equals` 按代理对象自身语义处理（`LuaProxy@<hash>`、identity hash、引用相等）。若 handler 表定义了同名函数，则仍优先派发到 Lua。

**错误处理**：`接口名列表` 必须是**非空**的字符串数组——列表为空（含误把 `handler` 表当第一个参数传入，即 `java.createProxy(handler, {接口...})`）时返回 `nil` 与 `invalid interface list ...` 错误信息；接口名不是字符串时返回 `interface name at index N is not a string`；接口类不存在时返回 `interface not found: 类名`。以上错误均以 `nil + 错误信息` 的形式返回，不会导致进程崩溃。

```lua
local ran = false
local proxy = java.createProxy({"java.lang.Runnable"}, {
    run = function(self) ran = true end
})

-- 在后台线程中运行
local Thread = java.import("java.lang.Thread")
local t = Thread:new(proxy)
t:start()

-- 注意：不要在持有 Lua 锁期间调用 t:join()——主线程持锁等待，
-- 而后台线程的 run() 回调也需要这把锁，会互相等待导致死锁。
-- 等待期用 java.yield 短暂释放 Lua 锁，子线程才有机会执行回调。
local waited = 0
while not ran and waited < 3000 do
    java.yield(10)
    waited = waited + 10
end
```

**类型转换**：
- 参数：`String`、整数、浮点、布尔、字符转换为对应的 Lua 值；`null` 转为 `nil`；Java 数组包装为 `Java.Array` userdata；其他 Java 对象包装为 Java 对象 userdata（可继续调用其方法）。
- 返回值：`String`、整数、浮点、布尔、`null` 转换为对应的 Lua 值；其他对象包装为 userdata（可继续调用其方法）。

完整可运行示例见 `examples/proxy.lua`。

---

## 10. 异步任务 API（Agent V2）

LuaJavaNE 提供了一套基于 **Promise** 的异步任务系统，可在后台线程池执行 Java 方法，结果通过轮询取回。

### 10.1 创建 Promise

```lua
local id = java.promise()   -- 返回一个整数 ID
```

每个 `id` 关联一个可等待的异步结果。

### 10.2 提交静态方法任务

```lua
java.runAsync(id, "类名", "方法名", 参数1, 参数2, ..., [opts])
```

示例：
```lua
local id = java.promise()
java.runAsync(id, "java.lang.Integer", "parseInt", "123")

-- 5 秒超时（默认 300 秒；timeout=0 表示不超时）
local id2 = java.promise()
java.runAsync(id2, "java.lang.Thread", "sleep", 10000, {timeout=5000})
```

参数可以是标量，也可以是 Java 对象/数组 userdata：对象会登记到参数对象池并以 id 传递，任务结束后自动释放；`function` 与非末尾 `table` 不支持，末尾 `table` 视为任务选项（目前支持 `timeout`，单位毫秒）。超时后 `checkPromise` / `await` / `onComplete` 收到 `Task timeout after N MILLISECONDS`。

### 10.3 提交实例方法任务

```lua
java.runAsyncObj(id, 对象, "方法名", 参数1, 参数2, ..., [opts])
```

`opts` 与 `java.runAsync` 相同，支持 `{timeout=毫秒}`。

示例：
```lua
local s = java.import("java.lang.String")("Hello")
local id = java.promise()
java.runAsyncObj(id, s, "length")
```

### 10.4 构造对象并异步返回

通过 `"new"` 方法名构造对象：
```lua
local id = java.promise()
java.runAsync(id, "java.lang.String", "new", "Hello World")
```

### 10.5 轮询结果

```lua
local done, result1, result2, ... = java.checkPromise(id)
```

- `done`：布尔值，`true` 表示已完成。
- 后续参数是返回值（可能是多个）。

**轮询示例**：
```lua
repeat
    local done, val = java.checkPromise(id)
until done
print(val)   -- 打印 "123"
```

### 10.6 获取异步构造的对象

如果异步任务返回一个 Java 对象（例如构造器返回），`checkPromise` 会返回一个 **对象 ID**（整数），你需要通过 `java.getObject(id)` 将其转换为 Lua 可用的 Java 对象 userdata。

```lua
local id = java.promise()
java.runAsync(id, "java.lang.String", "new", "AsyncString")
repeat
    local done, oid = java.checkPromise(id)
until done
local obj = java.getObject(oid)   -- obj 现在是一个 Java String 对象
print(obj:length())               -- 输出 11
```

### 10.7 错误处理

如果异步任务抛出异常，`checkPromise` 会返回错误字符串（以 `"E:"` 开头，内容为 `类名.方法 -> 异常类型: 消息`，已包含根因）。

```lua
local id = java.promise()
java.runAsync(id, "java.lang.NonExistentClass", "foo")
local done, err = java.checkPromise(id)
if err and string.sub(err, 1, 2) == "E:" then
    print("Error: " .. string.sub(err, 3))
end
```

同步调用（如 `对象:方法()`）抛出 Java 异常时，Lua 侧收到的是包含 `java.lang.异常类: message` 的错误字符串，可用 `pcall` 捕获：

```lua
local ok, err = pcall(function() return obj:riskyMethod() end)
-- err 形如: 文件:行号: Java exception in riskyMethod: java.lang.IllegalStateException: detail
```

### 10.8 回调消费结果（java.onComplete）

除轮询外，也可注册完成回调，任务完成时由后台线程自动调用，无需轮询：

```lua
local id = java.promise()
java.runAsync(id, "java.lang.Integer", "parseInt", "42")
java.onComplete(id, function(err, result)
    if err then
        print("失败:", err)      -- err 为错误信息字符串
    else
        print("结果:", result)   -- 42
    end
end)
```

- 回调签名：`callback(err, result...)`，`err == nil` 表示成功，`result...` 与 `checkPromise` 返回值一致。
- 若任务已完成再注册，会立即触发。
- 回调在后台工作线程执行，应**快速返回**；耗时的重活请再次 `runAsync` 提交。

### 10.9 释放锁等待（java.yield）

主线程轮询等待异步结果或代理回调时，`java.yield(ms)` 会短暂释放 Lua 锁（默认 10ms）再重新获取，让后台工作线程有机会执行回调，避免"主线程持锁等待 → 工作线程无法执行 Lua"的死锁。

```lua
while not done do
    java.yield(10)          -- 默认 10ms
end
```

### 10.10 协程等待（java.await）

在协程内挂起等待 Promise 完成，任务完成后由工作线程恢复协程：

```lua
local co = coroutine.create(function()
    local id = java.promise()
    java.runAsync(id, "java.lang.Thread", "sleep", 200)
    java.await(id)
    print("done")
end)
coroutine.resume(co)
while coroutine.status(co) ~= "dead" do java.yield(5) end
```

- 任务已完成：立即返回，结果语义与 `checkPromise` 一致；
- 任务失败：返回 `E:` 后的错误文本，不抛出异常；
- 非协程环境等待未完成任务会报 `attempt to yield from outside a coroutine`；
- 主线程必须用 `java.yield` 让出 Lua 锁，工作线程才能恢复协程。

---

## 11. 跨 Lua 状态的全局存储（java.store / java.fetch）

`java.store` 和 `java.fetch` 提供了跨多个 `LuaRuntime` 实例共享数据的机制（基于进程内全局哈希表）。

```lua
-- 存储
java.store("myKey", 42)
java.store("greeting", "Hello")

-- 读取
local val = java.fetch("myKey")   -- 返回 42
local msg = java.fetch("greeting") -- 返回 "Hello"

-- 列出所有键值对（返回 key -> value 表）
for k, v in pairs(java.listall()) do
    print(k, v)   -- myKey 42 / greeting Hello
end

-- 删除
java.deleteStore("myKey")

-- 清空整个进程级存储
java.cleanup()
```

支持的类型：`nil`, `number`, `string`, `boolean`。存储的值会在进程生命周期内保留（除非显式删除，或调用 `java.cleanup()` 清空整个全局表）。
`java.listall()` 返回当前进程存储的瞬态快照表，不支持的复杂类型（table/function/userdata 等）存入时会被降级为 `nil` 并在 `listall()` 中跳过。

---

## 12. 类型映射（Lua ↔ Java）

| Lua 类型      | Java 类型                     | 说明                               |
|---------------|-------------------------------|------------------------------------|
| `nil`         | `null`                        | 传递空引用                         |
| `boolean`     | `boolean` / `java.lang.Boolean` | 自动拆装箱                        |
| `number` (整数) | `int`, `long`（视范围）      | Lua 整数若超出 int 范围则用 long   |
| `number` (浮点) | `double` / `float`           | 浮点数优先作为 double，可匹配 float |
| `string`      | `java.lang.String`            | 自动转换                           |
| `string`（单个码点）或整数 | `char` / `Character` | 超出 BMP 的码点取高代理项；空串为 `\0` |
| `table` (用作参数) | `com.luajava.LuaTable`（惰性活引用） | 直接传递，Java 以 `LuaTable` 接收，读写实时生效（见第 8 节） |
| `userdata` (Java 对象) | 对应 Java 对象            | 保持原引用                         |
| `function`    | `com.luajava.LuaFunctionObj` | Java 侧可直接调用（`f.call(...)`）；也可用 `java.createProxy` 包装为接口 |

**返回值转换**：
- Java `void` → Lua `nil`
- Java `String` → Lua `string`
- Java 基本类型（int, double, boolean 等）→ 对应的 Lua 类型
- Java `Map` / `List` / `Collection` → Lua 惰性容器 userdata（`__index`/`__newindex`/`__len`/`__pairs`，见第 8 节）
- 其他 Java 对象 → Lua userdata（可继续调用其方法）

**Java→Lua 传参**（`LuaRuntime.callFunction` / `callFunctionMultiple` 传给 Lua 函数的参数，与返回转换保持一致）：
- Java `null` → Lua `nil`
- Java `String` → Lua `string`
- Java `char` / `Character` → Lua 单字符字符串
- Java `byte` / `short` / `int` / `long` → Lua 整数；`float` / `double` → Lua 浮点数
- Java 布尔 → Lua `boolean`
- Java 数组 → Lua `Java.Array` userdata（0 基索引、`#` 长度、元素读写）
- Java `Map` / `List` / `Collection` → Lua 惰性容器 userdata（见第 8 节）
- Java `LuaTable` → 还原为原 Lua table；`LuaFunctionObj` → 还原为原 Lua 函数（活引用，不复制）
- 其他 Java 对象 → Lua Java 对象 userdata（可继续调用其方法）

> **字符串编码**：双向均按标准 UTF-8 转换。emoji 等增补平面字符（4 字节 UTF-8）可正确往返；非法 UTF-8 字节或孤立 UTF-16 代理项会替换为 `U+FFFD`。Java `char` / `Character` 只能表示 BMP 码点。

---

## 13. 注意事项

1. **线程安全**：异步任务在独立线程池执行，但 Lua 状态本身不是线程安全的。请勿在多个线程中同时操作同一个 `LuaRuntime` 实例（除非外部加锁）；所有 `LuaRuntime` 共享一把递归 `lua_mutex`，长时间执行 Lua 会阻塞其他状态的调用与回调。

2. **方法重载**：LuaJavaNE 会根据参数类型和数量匹配最合适的重载版本。6 个参数以内优先走快速签名匹配；7 个及以上自动回退到 Java 反射（结果正确但性能略低）。**解析结果会被缓存**（见第 15 节），同一“类 + 成员名 + 参数形状”的后续调用不再重复解析。泛型擦除、可变参数或高度动态的重载仍可能选不到预期版本，失败时报 `no matching method: ... (原因)`。

3. **资源释放**：Java 对象由 JVM GC 管理，但 Lua userdata 会持有 JNI 全局引用，应避免大量临时对象造成内存压力。必要时可显式调用 `java.import("java.lang.System"):gc()` 建议 GC。

4. **数组索引**：Java 数组在 Lua 中索引从 0 开始（与 Java 一致），`#arr` 返回数组长度。

5. **异步超时**：默认 300 秒，可在任务参数末尾传 `{timeout=毫秒}` 覆盖（`0` 不超时）；Lua 侧暂未暴露任务取消接口。

6. **异步参数与 await**：Java 对象参数经参数对象池传递并在任务结束后释放；`function` 与非末尾 `table` 不能作为异步参数，末尾 `table` 按任务选项（`{timeout=毫秒}`）处理。`java.await` 必须在协程内等待未完成任务，失败时返回 `E:` 后的错误文本（不抛出）。

7. **Unicode**：字符串按标准 UTF-8 双向转换；非法字节或孤立代理项替换为 `U+FFFD`；Java `char` 只能表示 BMP 字符，无法承载 emoji 等增补平面码点。

8. **全局存储**：`java.store` 是进程级全局表（跨 `LuaRuntime` 共享是设计特性），不会随单个状态关闭而清空；可用 `java.cleanup()` 整体清空。

9. **调试**：可使用 `java.toString(对象)` 获取 Java 对象的字符串表示（等同于 Java 的 `toString()`）。

---

## 14. 完整示例

```lua
local java = require("java")

-- 导入类
local String = java.import("java.lang.String")
local ArrayList = java.import("java.util.ArrayList")
local System = java.import("java.lang.System")

-- 创建对象
local s = String("Hello from Lua!")
print(s:length())   -- 17

-- 静态方法
print(System:currentTimeMillis())

-- 数组（索引从 0 开始，与 Java 一致）
local arr = java.newArray("int", 3)
arr[0] = 10
arr[1] = 20
arr[2] = 30
for i = 0, #arr - 1 do print(arr[i]) end

-- 异步调用
local id = java.promise()
java.runAsync(id, "java.lang.Integer", "parseInt", "42")
local done, result
repeat
    done, result = java.checkPromise(id)
until done
print("Async result:", result)   -- 42

-- 全局存储
java.store("counter", 100)
print(java.fetch("counter"))     -- 100
```

---

## 15. 调用性能与元数据缓存

Lua → Java 的每次方法调用、字段访问都要先确定 JNI 目标（`jmethodID` / `jfieldID`）。LuaJavaNE 把解析结果缓存在进程级表里，因此**首次调用会做完整解析，之后同形状调用直接命中**。

缓存的内容（按 `类名|成员名|参数形状|分派模式` 作键）：

| 缓存 | 缓存什么 | 省掉的成本 |
|---|---|---|
| 方法 / 构造器 | `jmethodID` + 返回类型 + 形参类型 | 最多 8 种返回类型 × 4^参数数 次 `GetMethodID` 枚举 |
| 反射解析 | 选中的 `Method` / `Constructor` 对象 | `getMethods()` / `getConstructors()` 全扫描 + 逐候选打分 |
| 字段 | `jfieldID` + 字段签名 | 依次探测 `String/I/Z/D` 四种签名（每次失败还要清一次 Java 异常） |
| 方法存在性 | “类是否含同名方法” | `java_object_index` 里每次属性访问的 `getMethods()` 扫描 |

使用要点：

- **无需任何开关或预热代码**：第一次访问自动填充，后续调用透明复用；也可以理解为“先把同一个调用跑一遍，路径就已就绪”。
- **参数形状是键的一部分**：`parseInt("42")` 与 `parseInt(42)` 是两条不同的缓存；`max(1, 2)` 与 `max(1.0, 2.0)` 同理。因此同一方法名使用多种参数形态时，各形态首次调用会各做一次解析。
- **命中失败也缓存**：不存在的字段/方法会缓存“确认不存在”的结论，后续访问直接走原有报错路径，行为与之前一致（错误信息不变）；**签名枚举确认无解的形状也会缓存**，这类调用（混合参数形状、返回数组或 `short`/`char` 的方法）首次之后直接进反射兜底，不再每次重跑组合枚举。
- **混合参数形状**：`Math.max(1, 2.5)` 这类“整数 + 浮点”的调用会在快速路径按隐式提升解析到 `max(double, double)`；`Math.max(1.0, 2.0)` 与 `Math.max(1, 2)` 各自独立缓存。
- **容量与清理**：全进程共享一张表，上限 8192 条，超出后整体清空并按需重建；键只含类名，通过 `java.import` 拿到同一个类名即共享条目。
- **返回 `this` 时复用同一个 userdata**：Java 里返回 `this` 的方法（`StringBuilder#append`、`Buffer#flip` 等）返回的是同一个对象，LuaJavaNE 会直接把冒号语法传入的那个 userdata 还给你，而不是再包一层：`rawequal(sb:append("x"), sb)` 为真，链式调用不会堆积包装对象。“这个方法返回的是不是 `this`”按“类名+方法名+参数形状”记在缓存条目上，从上次调用的实际结果反推：已知会返回 `this` 时只做一次身份校验就跳过整条值转换链；万一某次返回的是别的对象，标志自动失效并退回常规路径，结果不受影响。注意 `String`、数字、布尔、`Map`/`List`、数组仍按原规则转换成 Lua 原生值（例如 `String#intern()` 返回 Lua 字符串）。
- **线程安全**：异步任务/回调线程与主线程共用缓存，读写都在互斥锁内完成，命中时返回引用副本。
- **同名类来自不同 ClassLoader 时按同名处理**：缓存键只含类名（与 `java.import` 的按名解析一致），条目会持有首次解析到的类的全局引用，因此 ID 始终有效，但同名类不会各自独立缓存。

x86_64（JDK 25，N=200000 次调用；改前 → 改后）：

| 用例 | 改前 | 改后 | 提升 |
|---|---|---|---|
| 静态 `Integer.parseInt("42")` | 2194.5 ms | ~200 ms | 约 11× |
| 实例 `String#length()` | 894.8 ms | ~163 ms | 约 5.5× |
| 实例字段读 `p.x` | 694.4 ms | ~38 ms | 约 18× |
| 静态字段读 `Integer.MAX_VALUE` | 310.2 ms | ~35 ms | 约 9× |
| 静态字段写 `Point.S = i` | 43.5 ms | ~37 ms | 1.2× |
| 构造对象 `Point:new(1, 2)` | 209.0 ms | ~209 ms | 持平 |
| 反射兜底 `String#split(",")`（N=20000） | 1440.7 ms | ~189 ms | 约 7.6× |

> 构造器一项持平是因为 `Point(int, int)` 原本第一次枚举就命中（只需 1 次 `GetMethodID`）；参数形态更复杂、需要多次枚举的构造器收益更明显。反射兜底剩余耗时主要在 Phase 2 的装箱与 `String#split` 内部的 `Pattern` 编译，属于 Java 侧成本。

混合形状与反射兜底路径（N=200000，`Short.compare`/`split` 为 N/10）：

| 用例 | 改前 | 改后 | 提升 |
|---|---|---|---|
| `Math.max(1, 2.5)`（混合形状 + 隐式提升） | 40611.5 ms | ~188 ms | 约 216×，且结果由错误的 `1` 修正为 `2.5` |
| `Math.max(2.5, 1)` | 7244.9 ms | ~177 ms | 约 41× |
| `StringBuilder#append(int)` | 19234.2 ms | ~1393 ms | 约 14× |
| `Long.compare(1, 2)`（提升到 long） | 7978.5 ms | ~170 ms | 约 47× |
| `Short.compare(1, 2)`（只能反射） | 7028.4 ms | ~124 ms | 约 56× |
| `String#split(",")`（返回数组，只能反射） | 1504.6 ms | ~189 ms | 约 8× |

---

## 16. 更多资料

- 项目主页：https://github.com/npp-zep/LuaJavaNE
- Java 侧 API 文档（LuaRuntime 等）见 `docs/` 目录或源码注释。

---
*本文档对应 LuaJavaNE v2.6.0。*