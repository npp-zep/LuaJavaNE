# LuaJavaNE 内部函数参考

本文档面向维护者与贡献者，按“文件 → 函数”介绍 **LuaJavaNE 内部实现** 中的函数：C 扩展层（`native/lualib/`、`native/jni/`）与 Java 桥接层（`java/src/com/luajava/`）。

对外 API 见 [APIs.md](APIs.md)、[Lua4Java.md](Lua4Java.md)、[Java4Lua.md](Java4Lua.md)、[AgentV2.md](AgentV2.md)；本文档只覆盖文档未列出的内部函数。

---

## 0. 约定与全局规则

### 0.1 共同参数与返回值

C 扩展层的库函数统一签名 `int fn(lua_State* L)`：

- `L` 为当前 Lua 状态，函数从虚拟栈取值（参数 1 = 栈底的第一个实参），并将结果压栈。
- **返回值 = 压入栈的结果个数**（0 表示无结果，1 通常一个值，2 = 结果 + 错误串等）。
  这是 `luaL_newlib` 注册表（`luaL_Reg`）的调用约定，例如 `{"hold", lua_ref_hold}`。
- 取参用 `luaL_checkstring / luaL_checkinteger / luaL_checknumber / luaL_checkudata`；失败即抛 Lua 错误。
- 返回错误用 `luaL_error(L, "fmt", ...)` 或 `lua_pushfstring + lua_error(L)`。
- 压栈：`lua_pushnil / lua_pushinteger / lua_pushnumber / lua_pushboolean / lua_pushstring / lua_push_java_string / lua_pushfstring / lua_pushcfunction`。

### 0.2 本机引用（JNI 全局引用）

Java 对象在 C 层以 `jobject / jclass` 句柄表示，需配对释放：

| 句柄 | 创建 | 释放 | 说明 |
|------|------|------|------|
| 局部引用 | `FindClass`、`GetMethodID`、`CallObjectMethod` 等返回 | `DeleteLocalRef` | `GetObjectArrayElement`、`box_arg_*` 返回值也是局部引用 |
| 全局引用 | `NewGlobalRef` | `DeleteGlobalRef` | 由 userdata（`JavaUserdata.obj`、`JavaArray.arrayObj`…）持有 |
| 弱全局引用 | `NewWeakGlobalRef` | `DeleteWeakGlobalRef` | 保存 `cls` 等类句柄 |

规则：**创建者释放**。函数注释中若写明“调用方须 DeleteLocalRef”必须遵守，否则引用表会泄漏。

### 0.3 模块注册与库入口

| 位置 | 函数 | 作用 |
|------|------|------|
| `native/lualib/lua_custom_init.c` | `lua_open_custom_libs(L)` | 状态初始化时依次 `luaL_requiref` 装载 `java / calc / gc / utils` 四个 C 库，并设置全局 `_VERSION` |
| `lua_custom_init.c` | `custom_libs[]` | 库名 → 打开函数表：`{"java", luaopen_java}` 等 |
| `lualibjava.c` | `luaopen_java(L)` | 建 5 张元表 + 注册 `javalib[]` |
| `lualib_calc.c` | `luaopen_calc(L)` | 建 `Calc.Array` 元表 + 注册 `calclib[]` + 初始化随机种子 |
| `lualib_gc.c` | `luaopen_gc(L)` | 确保 `Java.Object` 元表存在 + 注册 `reflib[]` |
| `lualib_utils.c` | `luaopen_utils(L)` | 注册 `utilslib[]` |
| `lualibjava.c` | `javalib[]` | 对外函数名到 C 函数：`import/load/toString/promize/await/onComplete/yield/createProxy/complete/newArray/store/fetch/listall/deleteStore/cleanup/runAsync/runAsyncObj/getObject/checkPromise` |

---

## 1. `native/lualib/lualibjava.c` —— Java 桥接核心

2733 行，最大模块。负责 Lua userdata ↔ Java 对象转换、方法重载解析与反射调用、元方法、库函数、Promise 注册表、跨状态存储。

### 1.1 内部结构与元表

| 结构 / 宏 | 说明 |
|-----------|------|
| `MethodLookup { obj, methodName, isStatic, clsName }` | 方法查找中间对象；`isStatic`：`1` 显式静态，`0` 实例，`-1` 自动检测（先静态后实例）；`clsName` 为目标类名（属性访问时已解析，调用时直接拼缓存键，可为 NULL） |
| `JavaArray { arrayObj, elementClass, elementType, length }` | `Java.Array` userdata；`elementType`：`I/J/B/S/D/F/Z/C/T/A/O` |
| `ProxyHandler { L, tableRef }` | 代理 handler 的 Lua 表引用 |
| `JavaUserdata { obj, cls, isClass, clsName }`（`lualibjava_internal.h`） | `Java.Object` / `Java.Class` userdata 的公共布局；`clsName` 为惰性缓存的类名 |
| `JavaTable { obj, isList }` | Java `Map`/`List` 惰性容器 userdata |
| `MetaCacheEntry { next, hash, kind, key, mid, ownerRef, isStatic, nparams, ret, params, execRef, execCount, found, fid, fsig, retThis }` | JNI 元数据缓存条目；`kind` 取 `MC_METHOD / MC_REFLECT / MC_FIELD / MC_HASMETHOD`，四类共用一张表（见 1.14）；`retThis` 记录“返回值是否为接收者本身”（见 1.15） |
| `JAVACLASS_META / JAVAOBJECT_META / METHODLOOKUP_META / JAVAARRAY_META / JAVATABLE_META` | 5 张元表名 |
| `JAVA_SIG_BUF_SIZE` (512) | JNI 签名缓冲尺寸 |
| `JAVA_MAX_FAST_ARGS` (6) | 快速签名枚举路径的参数上限；超出直奔反射路径（组合枚举 4^nargs 会爆炸） |
| `META_CACHE_BUCKETS` (1024) / `META_CACHE_LIMIT` (8192) | 元数据缓存桶数与条目上限（超限整体清空） |

### 1.2 元表创建

| 函数 | 说明 |
|------|------|
| `create_metatables(L)` | 创建 5 张元表并挂入 `__index/__newindex/__len/__call/__tostring/__gc/__pairs` 等 C 闭包（见各 userdata 的 `__xxx` 方法） |

| 元表 | 挂入的 C 函数 |
|------|--------------|
| `Java.Class` | `__call`=java_class_call、`__index`=java_class_index、`__newindex`=java_class_newindex、`__tostring`=java_class_tostring |
| `Java.Object` | 同上 + `__gc`=java_object_gc |
| `Java.MethodLookup` | `__call`=method_lookup_call、`__gc`=method_lookup_gc |
| `Java.Array` | `__index`=java_array_index、`__newindex`=java_array_newindex、`__len`=java_array_len、`__tostring`=java_array_tostring、`__gc`=java_array_gc |
| `Java.Table` | `__index`=java_table_index、`__newindex`=java_table_newindex、`__len`=java_table_len、`__pairs`=java_table_pairs、`__gc`=java_table_gc |

### 1.3 类型转换与装箱

| 函数 | 说明 |
|------|------|
| `get_java_type_char(L, idx)` | Lua 栈值 → 单字符类型：`I/D/S/Z/A/O`；超 32 位整数返 `J` |
| `lua_check_jstring(env, L, idx)` | 取 Lua 字符串并转 `jstring` |
| `array_element_type_from_class(env, compCls)` | 数组组件类名 → 元素类型字符（`I/J/B/S/D/F/Z/C/T/A/O`） |
| `get_class_name_from_classobj(env, cls)` | 调 `Class.getName()` 取类名字符串（`strdup` 调用方 free） |
| `ud_class_name(ud)` | userdata 的类名，**首次调用才走 JNI 并缓存在 `ud->clsName`**；后续成员访问/调用直接复用（`Java.Class` 取被代表类的名字，`Java.Object` 取其运行时类名） |
| `java_class_to_type_char(env, cls)` | `Class` → JNI 类型字符；`String`→`'S'`，`short`→`'t'`（与 String 区分），`byte`→`'B'`，`char`→`'C'`，其余引用 `'L'` |
| `jni_sig_from_class(env, c, out, sz)` | `Class` → JNI 签名片段（`I/J/S/B/D/F/Z/C/V/L...;`、`[I`、`[[Ljava/lang/String;`，包名 `.`→`/`） |
| `return_type_char_from_class(env, c)` | 返回类型 `Class` → 类型字符（`V/I/J/D/F/t/B/Z/C/L`） |
| `lua_type_to_jni_sig(L, idx)` | Lua 栈值 → JNI 签名（用于字段赋值类型的单值场景） |
| `get_possible_arg_types(c, &options)` | 按 Lua 值类型返回可尝试的形参类型候选表与个数（`'I'`→`I/D/J/Object`、`'S'`→`String/Object/char`、`'Z'`→`Z/Object`、其余引用 → `Object`）。**返回的是指向不可变静态字符串表的指针，由调用方持有**：枚举是递归的，候选表不能放在共享的 static 指针数组里，否则第 2 个参数的递归会覆盖父层正在遍历的列表（曾导致混合形状 `(int,double)` 枚举不到 `(double,double)`） |
| `lua_score_with_class(env, L, idx, pc)` | **重载打分**：返回 `pc` 与栈值 `idx` 的匹配分（越小越优），`-1` 不兼容。要点：int 不越界得 0、大整数只能落 `long`；小数 `D`→0、`F`→1；引用形参用 `Class.isAssignableFrom` 判定，整数装箱 `Integer` 只承接 `Number/Object`（杜绝 `append(5)` 错配 `StringBuffer` 致 JVM SIGSEGV）；`table` 精配 `LuaTable`（0）> `Object`（4）> `Map/List/Collection`（5） |
| `box_arg_object(env, L, idx)` | 按 Lua 值本身类型装箱成 Java 引用（`Integer/Long/Double/Boolean/valueOf`、字符串、userdata 复用、`table`→构造 `LuaTable`）；返回局部引用，调用方 `DeleteLocalRef` |
| `box_arg_for_class(env, L, idx, pcls)` | 按**目标形参类型**装箱（含 `byte/short/char/float`）；返回局部引用 |
| `push_boxed_object(L, env, val)` / `push_boxed_object_ex(L, env, val, selfIdx)` | Java 对象 → Lua 值压栈；`String/Integer/Long/Double/Float/Boolean/Short/Byte/Character` 解箱，`LuaFunctionObj` 还原为原 Lua 函数，其余走 `java_table_dispatch_ex`（`selfIdx` 用于返回 `this` 时复用接收者，见 1.15） |
| `push_java_result(L, env, result, returnType, selfIdx)` | 按返回类型字符压栈；`Object` 返回走 `push_java_arg_ex`（原生类型/容器/普通 userdata，`selfIdx` > 0 时返回 `this` 会复用接收者 userdata，见 1.15） |
| `take_java_exception_message(env)` | 取出并清除挂起的 Java 异常，返回 `"类名: message"`（调用方 free） |
| `resolve_class(env, className)` | 先 JNI `FindClass`，失败回退 `com/luajava/JarLoader.resolve`（`java.load` 追加的 JAR 中类）；返回局部引用 |

### 1.4 userdata 构造（Lua 侧看到的对象）

| 函数 | 说明 |
|------|------|
| `new_java_class_ud(L, cls)` | 包成 `Java.Class` userdata（`obj` 全局引用 + `cls` 弱引用，`isClass=1`） |
| `new_java_object_ud(L, obj)` | 包成 `Java.Object` userdata；**若 obj 是数组则转交 `new_java_array_ud`**，保证 `java.newArray` 与 Java 方法返回的数组行为一致 |
| `new_java_array_ud(L, env, arrayObj, arrCls)` | 包成 `Java.Array` userdata；`GetArrayLength` 填 `length`，`GetComponentType` 取元素类；`arrCls` 非 NULL 时由本函数负责释放 |
| `java_table_dispatch(L, obj)` / `java_table_dispatch_ex(L, obj, selfIdx)` | 若 `obj` 是 `Map`/`List` 实例则建 `Java.Table` userdata（`isList` 标记），否则退回 `new_java_object_ud`；`_ex` 版本在此前多一步“是否就是接收者本身”的身份比对（见 1.15） |
| `new_method_lookup(L, obj, name, isStatic, clsName)` | 建 `Java.MethodLookup` userdata（延迟查找）；`clsName` 为目标类名（调用方通常已由 `ud_class_name` 拿到，可传 NULL，调用时再解析） |

### 1.5 方法查找与调用

#### 快速路径（≤6 参，签名枚举）

| 函数 | 说明 |
|------|------|
| `try_find_method(env, cls, name, L, startIdx, nargs, &outReturnType, outParamTypes, isStatic)` | 依次尝试返回类型 `S/I/Z/D/F/J/V/O` 的签名枚举；命中即返回 `jmethodID` 并写出 `outReturnType`、`outParamTypes[]` |
| `try_method_combinations(...)` | 递归枚举形参类型组合（候选表由 `get_possible_arg_types` 逐层取到调用方局部变量，互不干扰），拼 `(...)RetSig` 后 `GetMethodID/GetStaticMethodID`；缓冲放不下或找不到返回 NULL |
| `push_jni_args(L, env, startIdx, nargs, args, targetTypes, boxed)` | 按 `outParamTypes` 打包 `jvalue args[]`；引用形参遇标量自动装箱并置 `boxed[i]=1`（调用方须 `DeleteLocalRef`） |

快速路径解析成功后，`jmethodID` 与返回/形参类型字符会写入元数据缓存（见 1.14），后续同“类名 + 方法名 + 参数形状 + 分派模式”的调用直接命中，不再做签名枚举。

#### 反射路径（兜底，任意返回类型/任意参数数）

| 函数 | 说明 |
|------|------|
| `invoke_reflective_core(L, env, cls, obj, name, wantStatic, isCtor, startIdx, nargs)` | 核心。**先查反射解析缓存**（键 `R|类名|方法名|值形状|静态·构造标志`，`reflect_shape` 生成），命中则直接复用上次选出的 `Method`/`Constructor` 跳过 Phase 1。**Phase 1**：遍历 `getMethods()`/`getConstructors()`，按名字、静态性、参数个数与 `lua_score_with_class` 总分选最佳候选。**Phase 2**：用 `jni_sig_from_class` 拼 JNI 签名、`box_arg_for_class` 装箱、用 `NewObjectA` / `Call*MethodA` 调用并按 `return_type_char_from_class` 压栈；解析出有效 `jmethodID` 时把候选对象写回缓存。返回 1 成功 / -1 无匹配 / -2 调用抛异常（信息已压栈） |
| `invoke_reflective(...)` | `invoke_reflective_core(..., isCtor=0)` 的薄包（实例/静态方法），透传 `selfIdx` |
| `invoke_reflective_ctor(...)` | `isCtor=1` 薄包（构造器，成功时已压栈 new 出的对象） |
| `class_has_method(env, cls, name)` | 查类（含继承）public 方法中是否存在 `name`；供 `java_object_index` 实现“**方法优先于字段**”（如 `BigDecimal.scale()` 调用方法而非读私有字段） |
| `method_lookup_call(L)` | `Java.MethodLookup` 的 `__call`。流程：剥离冒号传入的 self（实例）或类（`isStatic` 为 `1/-1`），实例 self 的栈位置记入 `selfIdx`（返回值是 this 时复用，见 1.15）；按 `M|类名|方法名|参数形状|分派模式` 查元数据缓存，**命中则直接 `invoke_with_mid` 调用**（实例调用连 `GetObjectClass` 都不做，也不取目标类引用）；未命中走快速路径 `try_find_method`，成功后写回缓存并用 `invoke_with_mid` 调用；仍失败走 `invoke_reflective`（`-1` 时静态与实例各试一次）；最后 `method not found: <名>`。清除失败/异常路径上临时 `cls` 局部引用 |
| `invoke_with_mid(L, env, target, owner, mid, isStatic, ret, params, firstArgIdx, nargs, name, selfIdx, retThisHint, int* reused)` | 用已解析的 `jmethodID` 调用：按 `params` 打包/装箱参数、按 `ret` 选 `Call*MethodA`、结果交 `push_java_result`。返回压栈个数，Java 异常时压错误串返回 `-2`（调用方 `lua_error`）。快速路径与缓存命中共用，避免两套调用代码行为漂移；`selfIdx` 为接收者 userdata 的栈位置，`retThisHint == 1` 时只做一次 `IsSameObject` 就复用并跳过值转换链，`reused` 回报本次是否复用（见 1.15） |

复查要点（改动 `method_lookup_call` 时）：
- 缓存键的“类名”必须与未命中时解析用的类一致：实例方法取目标对象的类，静态方法取 `ml->obj`（`isStatic==-1` 时键按第一次分派前的类生成，条目里记录真正的 `actualIsStatic`）。
- 缓存里存的是 `jmethodID` + 形参类型字符，形参类型必须原样写回，否则 `push_jni_args` 装箱会错（例如整数落 `Object` 形参要装箱成 `Integer`）。
- `isStatic==-1` 时 `cls` 会被重赋值为 `Class` 对象的类，走反射静态查找时须用原类 `(jclass)ml->obj`。
- 方法调用抛 Java 异常时压入 `Java exception in <方法>: <消息>` 并用 `lua_error(L)` 报错（Lua `pcall` 可捕）。
- 快速路径与反射路径结果须一致；6 参以内优先快速路径。

### 1.6 userdata 元方法（Lua 侧访问入口）

| 函数 | 说明 |
|------|------|
| `java_class_call(L)` | `类(...)` / `类:new(...)`：构造器调用。先查 `<init>` 的元数据缓存（键 `M|类名|<init>|参数形状`），未命中再快速枚举 `<init>`，然后特判单参 userdata 匹配 `Runnable`/`Object` 构造器（命中同样写回缓存），最后 `invoke_reflective_ctor`。成功 `new_java_object_ud` 并返回 1；构造失败压 `nil` + `failed to create object: ...` 返回 2 |
| `java_class_index(L)` | `类.字段` / `类.方法`：`"new"` 返回 `java_class_call` C 闭包；先查静态字段缓存（键 `GR|类名|字段名`，负命中直接转方法查找），未命中依次探测静态字段 `String/I/Z/D` 并写回；都不中则返回 `Java.MethodLookup(isStatic=-1)` |
| `java_class_newindex(L)` | 写静态字段（`String/I/Z/D`）：先查 `GW|类名|字段名|签名` 缓存，未命中 `GetStaticFieldID` 后写回；失败报 `static field not found` |
| `java_class_tostring(L)` | `Java.Class[类名]` |
| `java_object_call(L)` | `obj(...)`（`__call`）：等价实例方法 `call(...)`；栈重排 `[lookup, obj, args...]` 后交 `method_lookup_call`；nil 对象报 `attempt to call a nil Java object` |
| `java_object_index(L)` | `obj.名`：**方法优先**（`H|类名|方法名` 缓存 `class_has_method` 结果，含负结果）→ 字段 `String/I/Z/D`（`FR|类名|字段名` 缓存，负命中直接转方法查找）→ 返回 `MethodLookup(isStatic=0)` |
| `java_object_newindex(L)` | 写实例字段（含其他 userdata 引用）：先查 `FW|类名|字段名|签名` 缓存，未命中 `GetFieldID` 后写回；失败报 `field not found` |
| `java_object_tostring(L)` | 调 Java `toString()`；已释放对象返回 `Java.Object (released)` |
| `java_object_gc(L)` | `__gc`：释放 `obj` 全局引用、`cls` 弱引用，并 `free(clsName)` |
| `method_lookup_gc(L)` | `__gc`：释放 `obj` + `free(methodName)` + `free(clsName)` |

### 1.7 `Java.Array` 元方法

| 函数 | 说明 |
|------|------|
| `java_array_index(L)` | 读元素。0 基索引，越界 `array index out of bounds: N (size M)`；按 `elementType` 解箱（`I/D/Z` 基本类型转换，`S` 字符串，其余 `java_table_dispatch`） |
| `java_array_newindex(L)` | 写元素。越界压错误串并 `lua_error`；`I/D/Z/S` 走 `reflect.Array.setInt/setDouble/setBoolean/set`；其他对象取 `Java.Object` userdata 写 |
| `java_array_len(L)` | `#arr` → `arr->length` |
| `java_array_tostring(L)` | `Java.Array[type](len)` |
| `java_array_gc(L)` | 释放 `arrayObj` 全局引用与 `elementClass` 弱引用 |

### 1.8 `Java.Table`（Java Map/List 惰性容器）元方法

| 函数 | 说明 |
|------|------|
| `check_java_table(L, idx)` | 校验栈值 `idx` 是 `Java.Table` userdata |
| `java_table_size(env, obj)` | 调容器 `size()` |
| `java_table_index(L)` | `t[k]`。List：**0 基**，越界/非整数键返回 nil（供 `for i = 0, #t-1` 与 `pairs` 使用）；Map：调 `get(key)`。结果一律 `push_boxed_object`（嵌套容器自动再包 `Java.Table`） |
| `java_table_newindex(L)` | 写回容器。List：整数下标 `0 .. #t-1` 走 `List.set`；`#t`（0 基追加）与 `#t+1`（1 基兼容，`table.insert`/`t[#t+1]=v` 走这条）都走 `List.add(size, v)`；其余报 `list index out of bounds`，非整数键报 `list index must be an integer`；Map：`put(key, val)` |
| `java_table_len(L)` | `#t` → `size()`（元素个数 = 最大合法下标 + 1） |
| `java_table_pairs(L)` | `pairs(t)`：返回 `(next 闭包, t, 0)`；next 闭包含 3 个 upvalue（序号游标、键数、是否 List） |
| `java_table_pairs_next(L)` | 泛型 for 的 next 闭包：依靠 upvalue 游标递推键值，**不依赖 control 参数**（control 可能是任意类型的键）；闭包实例在 for 循环内复用可安全增量；List 压 `(i-1, v)`（键 0 基，与下标一致），Map 压 `(k, v)` |
| `java_table_gc(L)` | 释放 `obj` 全局引用 |

### 1.9 库函数（`javalib[]` 目标）

| 函数 | Lua 入口 | 说明 |
|------|----------|------|
| `java_import(L)` | `java.import(类名)` | `resolve_class` → `new_java_class_ud`；失败报 `class not found: 名 (if it lives in a jar, call java.load first)` |
| `java_load(L)` | `java.load(path..., {natives=...})` | 选项表必须是末参；先 `JarLoader.drainWarnings` 丢弃旧告警，再逐个 `JarLoader.load(path, natives)` 累加新增数；异常转 `java.load failed: 消息` + `lua_error`；结果 `(新增数, 告警 table)` 返回 2 |
| `java_newArray(L)` | `java.newArray(类型, 大小)` | 负大小返回 `nil` + `array size must be >= 0`；仅支持 `int/Integer`、`double/Double`、`boolean/Boolean`、`String`，否则 `nil` + `unsupported array type: 名` |
| `java_createProxy(L)` | `java.createProxy({接口...}, handler表)` | 见 v1.10 |
| `java_toString(L)` | `java.toString(obj)` | 等同 `java_object_tostring` |
| `java_promise(L)` | `java.promise()` | 建 Promise 条目（`promise_mutex` 保护） |
| `java_await(L)` | `java.await(id)` | 已完成直接按 `checkPromise` 语义返回；未完成设 `entry->co=L` 并 `lua_yield(L, 0)` 挂起协程 |
| `java_onComplete(L)` | `java.onComplete(id, cb)` | 注册回调；重复注册覆盖旧回调引用；任务已完成则立即 `dispatch_callback` 并移除条目 |
| `java_yield(L)` | `java.yield(ms)` | 释放递归 `lua_mutex` → `nanosleep` → 重获锁；`ms` 缺省 10，负值归 0。**等待循环须用它替换 `Thread.sleep`** |
| `java_complete(L)` | `java.complete(id, val)` | 手工完成：按 `lua_type` 写结果前缀（`I:/N:/B:/S:/O:`，与 `AsyncRunner.serializeScalar` 对齐）、置 `done`；不持 `promise_mutex` 恢复协程；有回调则 `dispatch_callback` 后 `promise_remove` |
| `java_store / java_fetch / java_listall / java_deleteStore / java_cleanup` | 见 1.11 |
| `java_runAsync / java_runAsyncObj / java_checkPromise / java_getObject` | 定义在 `lualib_async.c`，注册在本表 |

### 1.10 `java_createProxy` 内部流程

`java_createProxy(L)` 逐步：

1. 校验参数 1、2 为 table；取 `statePtr`（注册表里的 `luajava_stateptr`）。
2. 校验接口数组非空——**空列表直接返回 `nil` + `invalid interface list ...`**（常见误用是把 handler 与接口列表传反；否则后续 `GetObjectArrayElement(arr,0)` 会解引用 NULL 段错误）。
3. 逐项校验为字符串并 `resolve_class` 解析接口；失败分别报 `interface name at index N is not a string` / `interface not found: 名`。
4. 保存 handler 表到注册表得 `tableRef`，`lua_state_add_ref(L)` 防止状态被提前 `lua_close`。
5. 构造 `com/luajava/LuaInvocationHandler(statePtr, tableRef)`。
6. 取第一个接口的 `getClassLoader()`，调 `java/lang/reflect/Proxy.newProxyInstance(classLoader, ifaceArray, handler)`。
7. 成功 `new_java_object_ud(L, proxy)` 返回 1；任一步失败释放引用表引用、`lua_state_release_ref`，返回 `nil` + 错误串（2）。

### 1.11 跨状态存储（`store` 系列）

进程级全局哈希表（设计上是跨 `LuaRuntime` 共享）：

| 符号 / 函数 | 说明 |
|-------------|------|
| `StoreEntry { key, type, value(num/int/str/bool), isInteger, next }` | 链式桶条目 |
| `store_hash / bucket_count / total_entries` | 桶数组、大小（初始 `INITIAL_BUCKETS`=1024）、条目数 |
| `hash_key(key)` | 哈希函数 |
| `find_or_create_entry(L, key, create)` | 查找或新建；**负载 >0.75 时翻倍扩容重插**；`create=0` 仅查找返回 NULL |
| `java_store(L)` | 写键值（`nil/boolean/number/string`；其他类型降级为 nil）；覆盖前释放旧字符串 |
| `java_fetch(L)` | 读键值，键不存在压 nil |
| `java_listall(L)` | 返回 `key -> value` 瞬态快照表；跳过 `LUA_TNIL` 条目 |
| `java_deleteStore(L)` | 删除单键并 `free` |
| `java_cleanup(L)` | 清空全部条目并释放 `store_hash`，`total_entries=0` |

### 1.12 Promise 表工具

| 函数 | 说明 |
|------|------|
| `promise_registry / promise_next_id` | Promise 链表（清理遍历用）与自增 id（源码拼写为 `promise`） |
| `promose_hash / promose_bucket_count / promose_count` | id 取模的哈希桶；`promise_find` / `promise_remove` 走 O(1)，`promose_hash_grow` 在负载 > 0.75 时扩容 |
| `promise_find(id)` | O(1) 查找条目（哈希桶 + `hnext` 链）；**调用方须持 `promise_mutex`** |
| `promise_remove(target)` | 从链表与哈希桶摘除并释放（含 `result`）；**调用方须持 `promise_mutex`** |

### 1.13 导出给其它 C 文件的辅助

| 函数 | 说明 |
|------|------|
| `java_get_obj(L, idx)` | 取栈值 `idx` 的 `Java.Object` 底层 `jobject`（不新建引用） |
| `java_ud_to_object(L, idx)` | 任意 Java 类 userdata（Object/Class/Array/Table）→ 新的局部引用，调用方 `DeleteLocalRef`；非 Java userdata（如 calc 数组）返回 NULL |

### 1.14 JNI 元数据缓存

四类条目共用一张进程级哈希表（`META_CACHE_BUCKETS`=1024 桶 FNV-1a，`META_CACHE_LIMIT`=8192 条），全部经 `meta_mutex` 保护——异步回调线程也会走这些入口。**条目只增不减，达到上限整体清空并释放 global ref**。

键格式（`|` 分隔，`meta_key` 直接拼接、不走 `snprintf`；末尾固定再追加一个整数，下表中省略）：

| 条目 | `kind` | 键 | 值 |
|------|--------|----|----|
| 方法 | `MC_METHOD` | `M\|类名\|方法名\|参数形状\|分派模式`，构造器为 `M\|类名\|<init>\|参数形状\|0` | `jmethodID` + 返回/形参类型字符 + 目标类 global ref（静态调用需要）；`mid==NULL` 为**负条目**，表示快路径已确认无解 |
| 反射 | `MC_REFLECT` | `R\|类名\|方法名\|值形状\|wantStatic*2+isCtor` | `java.lang.reflect.Method` / `Constructor` global ref + 参数个数 |
| 字段 | `MC_FIELD` | 读 `GR\|类名\|字段名`、`FR\|类名\|字段名`；写 `GW/FW\|类名\|字段名\|签名` | `jfieldID` + 写入用签名 + 所属类 global ref；`fid==NULL` 表示“已确认不存在” |
| hasMethod | `MC_HASMETHOD` | `H\|类名\|方法名` | `class_has_method` 的布尔结果（含负结果） |

| 函数 | 说明 |
|------|------|
| `meta_hash(key)` | FNV-1a 64 位 |
| `meta_key(buf, cap, parts, nparts, num)` | 快速拼键：依次 `memcpy` 各段，末尾追加 `num`（无意义传 0）；超容量返回 0（调用方降级为不缓存） |
| `fast_shape(L, start, nargs, out, cap)` | **快路径**参数形状：只按 Lua 类型取 `I/J/D/S/Z/A/O`，与 `get_java_type_char` 一致（重载组合只取决于这些字符，与具体值无关） |
| `reflect_shape(env, L, start, nargs, out, cap)` | **反射路径**参数形状：打分依赖取值，故整数用 4 位值域掩码（`'a'+mask`：byte/short/int/char），userdata 记为 `o<长度>:<类名>` |
| `meta_get_method / meta_put_method / meta_put_method_none` | 方法缓存读写；`owner` 传 NULL 表示不需要目标类引用（实例调用可省一次 `NewLocalRef/DeleteLocalRef`）；`meta_put_method_none` 写入 `mid==NULL` 的负条目（快路径枚举无解，下次直接跳反射兜底，不再重跑 `4^nargs` 组合）；`meta_get_method` 顺带回传 `retThis` 标志（见 1.15） |
| `meta_get_reflect / meta_put_reflect` | 反射缓存读写；命中返回 `NewGlobalRef` 副本，调用方按原有逻辑 `DeleteGlobalRef`；同样回传 `retThis` 标志 |
| `meta_get_field / meta_put_field` | 字段缓存读写；`owner` 为字段所属类，缓存持其 global ref 以免类卸载后 `jfieldID` 失效 |
| `meta_get_hasmethod / meta_put_hasmethod` | “类是否含某方法”的布尔缓存 |
| `meta_release / meta_clear_locked / meta_find_locked / meta_insert_locked` | 释放条目（global ref + key）、清空全表、查找、插入（超限先清空） |

复查要点：
- **形状编码不能混用**：快路径结果只由 Lua 类型决定，反射打分还依赖数值范围与 userdata 运行时类，所以两者键名分开（`fast_shape` vs `reflect_shape`），否则会命中到另一套分派语义。
- **负条目只在快路径真的试过时写入**（`useFastPath` 且 `cacheable`）：命中负条目会跳过签名枚举直接进反射兜底，与未命中时的最终行为一致，但省掉每轮 `4^nargs` 次失败 `GetMethodID`（每次还带一次 Java 异常抛出与清除）。
- **形参类型必须随条目一起存**（`params[16]`），否则 `push_jni_args` 无法把标量装箱到 `Object` 形参。
- 命中路径只能在锁内取引用副本（`NewLocalRef`/`NewGlobalRef`），不能把条目里的 `jobject` 直接交给调用方，否则条目被清空后会悬垂。
- 键只含类名，同一二进制类名经不同 ClassLoader 加载时会被视为同一条目（与 `java.import` 的按名解析一致）；缓存条目持有首个类的 global ref，故对应的 `jmethodID/jfieldID` 始终有效。
- 增删缓存点位时同步检查 `meta_put_*` 的写入条件：解析失败（如签名枚举未命中、`jm == NULL`）不写缓存，避免把失败永久固定下来。

### 1.15 返回 this 时的 userdata 复用（selfIdx 链路）

Java 里 `return this` 的方法（`StringBuilder#append`、`Buffer#flip` 等）返回的是同一个对象。若照常包装，每次调用都会新建 userdata + global ref + 弱引用，且 `sb:append(x) ~= sb`。实现方式：把“接收者 userdata 在哪个栈位置”一路传下去，在**值转换的最后一环**比对对象身份。

| 环节 | 作用 |
|------|------|
| `method_lookup_call` | 冒号语法剥离实例 self 时记下 `selfIdx = firstArgIdx`（通常 2）；`Java.Class` 剥离的 self 不记录（类 ud 不是 `Java.Object`） |
| `invoke_with_mid(..., selfIdx)` / `push_java_result(..., selfIdx)` | 透传；仅 `default`（引用返回）分支使用 |
| `invoke_reflective_core(..., selfIdx)` → `push_boxed_object_ex(..., selfIdx)` | 反射兜底同样的透传（`StringBuilder` 这类返回具体类型的方法走这里）；构造器传 `-1` |
| `push_java_arg_ex(L, env, arg, selfIdx, int* reused)`（`luajava.c`） | `push_java_arg` 的实现体，末尾交 `java_table_dispatch_ex`；`reused` 上报是否真的复用了接收者 |
| `java_table_dispatch_ex(L, obj, selfIdx, int* reused)` | `Map`/`List` 判定之后、`new_java_object_ud` 之前比对 `IsSameObject(self->obj, obj)`，相同则 `lua_pushvalue(L, selfIdx)` 并置 `*reused = 1` |
| `meta_get_method(..., int* retThis)` / `meta_get_reflect(..., int* retThis)` | 取出条目上记录的“返回 this”标志（`0` 未知 / `1` 上次复用了接收者 / `-1` 上次不是） |
| `meta_set_ret_this(key, kind, v)` | 回写标志。**只在值变化时调用**（否则每次调用都多一次哈希查找）；条目不存在时静默忽略（如参数过多没有缓存） |

**标志的语义与不变式**（`MetaCacheEntry.retThis`）：
- `1` 只在该次调用**真的走了复用分支**时写入，因此它一定意味着“这个返回值不会被转成 `String`/数字/布尔/容器”，可以直接跳过 `push_java_arg_ex` / `push_boxed_object_ex` 的整条转换链（约 20 次 JNI 调用），只留一次 `IsSameObject` 校验。
- 命中 `1` 时仍要做 `IsSameObject`：方法可能这次返回的是别的对象。校验失败就落回常规转换链，并把标志降级为 `-1`。
- `-1` 不省任何工作，只是让后续调用不再重复做“是否复用”的推断。
- 快速路径（`invoke_with_mid`，返回 `Object` 签名）与反射兜底（`invoke_reflective_core`，返回具体类型如 `StringBuilder`）各自在自己的缓存条目上记这个标志，互不影响。
- **两个条目互相镜像**：快路径负条目（`mid == NULL`，表示只能走反射）上记的是反射结果的镜像。命中负条目时 `method_lookup_call` 把它作为 `retThisHint` 传给 `invoke_reflective`，反射条目存在时仍以反射条目为准；反射调用结束后再把结果镜像回负条目。这样即使反射条目拿不到（例如 `rkey` 因长度超限没建），负条目上的结论依然能让复用生效。
- **回写时机**：反射侧的 `meta_set_ret_this` 必须放在 `meta_put_reflect` **之后**——首次调用时条目是在函数末尾才建立的，写在结果压栈处会静默丢失，标志要晚一轮才生效（这一条曾经踩过）。

复查要点：
- **必须放在转换链末端**：`String`/数字/布尔/`Character`/`Map`/`List`/数组要按原规则转成 Lua 原生值（`String#intern()` 返回自身时仍得是 Lua 字符串），所以复用判定只能在“确认要包成普通对象 userdata”的那一步做。
- 接收者位置只在冒号语法剥离成功时才有效（点号 `sb.append(x)` 没有 self 在栈上，`selfIdx` 为 `-1`，退化为原行为）。
- 复用只是多压一份同一个 userdata 的引用，原有的 `__gc` 与引用语义不变；不要为此额外 `NewGlobalRef`。
- **标志与复用判定必须按接收者分离**：`retThis` 是“按方法+形状”记的，但复用始终是 `IsSameObject(接收者, 返回值)`，两个实例交替调用不会串（`TestBridgeTest#luaReusesUserdataWhenJavaReturnsThis` 覆盖）。新增值转换入口时，别忘了把 `reused` 上报出来，否则标志学不到东西（不会错误复用，只是白跑一遍转换链）。

---

## 2. `native/lualib/lualib_async.c` —— 异步任务桥（Promise 侧）

| 函数 | 说明 |
|------|------|
| `java_push_parsed_result(L, r)` | **共享结果解析器**（checkPromise 与回调共用）：解析序列化结果串压栈并返回压入个数。格式：`M:<count>\|<type>:<len>:<payload>...`（类型 `S/I/N/B/O/X`，带长度前缀，字符串可含 `:`/`\|`）或单值前缀 `S:/I:/N:/B:/O:/E:`（`E:` = 错误串） |
| `dispatch_callback(owner, cbRef, result)` | 工作线程上派发 `onComplete` 回调。锁序：只持递归 `lua_mutex`，**不持 `promise_mutex`**；`result` 为 `E:` 错误串 → `callback(err)`；成功 → `callback(nil, result...)`；`lua_pcall` 失败打印 `java.onComplete callback error:`；调用后释放 `cbRef` 引用 |
| `java_promise_cleanup_state(L)` | 状态关闭时清理其所有回调引用并移除条目，避免悬空 `owner` |
| `get_type_hint(L, idx)` | Lua 值 → 异步参数类型提示字符 `I/D/S/Z` |
| `arg_to_string(L, idx, buf, bufsz)` | 异步参数序列化：整数 `%lld`、浮点 `%.17g`、布尔 `"true"/"false"`；**仅真 Lua number 按数值渲染**（`lua_isnumber` 会把数字串当数字而丢精度） |
| `fill_task_args(L, env, firstIdx, argCount, jargs)` | 构造 `[value, hint]` 参数对数组；userdata 经 `LuaAgent.registerArgumentObject` 传对象 id（hint `'O'`） |
| `task_option_timeout(L, idx, &timeout_ms)` | 识别末尾 `{timeout=毫秒}` 选项表 |
| `submit_agent_task(env, task, has_timeout, timeout_ms)` | 无 timeout 调 `LuaAgent.submitTask(task)`；有则 `LuaAgent.submitTaskFuture(task, timeout, MILLISECONDS)`（0 = 不超时） |
| `java_runAsync(L)` | `java.runAsync(id, 类名, 方法名, args..., [opts])`：建 `AgentTask(pid, cls, mtd, jargs, expand)` 提交 |
| `java_runAsyncObj(L)` | `java.runAsyncObj(id, 对象, 方法名, args..., [opts])`：同上但带实例对象 |
| `java_checkPromise(L)` | 轮询：压 `(done, result...)`；完成且无回调则 `promise_remove` 防泄漏 |
| `java_getObject(L)` | 异步对象 id → `new_java_object_ud`；对象池不存在时区分“已被取走”与“池溢出淘汰”（`LuaAgent.wasEvicted`），后者报 `async result %d was discarded: async result pool exceeded its capacity ...` 而非静默 nil |
| `Java_com_luajava_LuaAgent_complete(...)` | JNI 导出：Java `LuaAgent.complete` 的 C 侧入口。置结果、取 `co`/`cbRef`/`owner`、**先释放 `promise_mutex` 再进 Lua**（锁序），协程存在时校验 `promise_find(pid)` 仍存再 `lua_resume`（`rc == LUA_OK && nres > 0` 时 `lua_pop(co, nres)` 取走留在协程栈上的返回值，否则 `coroutine.status()` 会永远 `suspended`），最后 `dispatch_callback` |

锁序约定：`promise_mutex → 释放 → lua_mutex`。协程恢复在未持 `promise_mutex` 时进行，避免协程内再调 `java.*` 死锁。

---

## 3. `native/lualib/lualib_gc.c` —— `gc` 库（跨语言引用管理）

| 结构 / 函数 | 说明 |
|-------------|------|
| `RefEntry { id, obj, isWeak, next }`、`ref_list`、`next_ref_id` | 引用条目单链表 |
| `lua_ref_hold(L)` | `gc.hold(obj)`：校验 `Java.Object` userdata → `NewGlobalRef` 建强引用；失败压 nil |
| `lua_ref_holdWeak(L)` | `gc.holdWeak(obj)`：`NewWeakGlobalRef` 建弱引用（不阻止 Java GC） |
| `lua_ref_get(L)` | `gc.get(id)`：弱引用用 `IsSameObject(obj,NULL)` 判存活，已回收压 nil；存活则 `new_java_object_ud` |
| `lua_ref_release(L)` | `gc.release(id)`：按强弱 `DeleteGlobalRef/DeleteWeakGlobalRef` 并摘链 `free`；返回 boolean |
| `lua_ref_exists(L)` | `gc.exists(id)`：弱引用检查存活，强引用恒 true |
| `lua_ref_count(L)` | `gc.count()` |
| `lua_ref_list(L)` | `gc.list()`：返回 id 表 |
| `lua_ref_clear(L)` | `gc.clear()`：释放全部条目并 `next_ref_id=1` |
| `reflib[]` / `luaopen_gc(L)` | 注册表与入口；入口确保 `Java.Object` 元表存在（不存在则建简版） |

---

## 4. `native/lualib/lualib_utils.c` —— `utils` 库（时间与休眠）

| 函数 | 说明 |
|------|------|
| `get_precise_time()` | 高精度当前时间（秒，double）；Windows 走 `QueryPerformanceFrequency/Counter`，POSIX 走 `clock_gettime(CLOCK_MONOTONIC)`，失败回退 `gettimeofday` |
| `utils_timer_elapsed(L)` | `t:elapsed()`：`now - start_time`（读 `self.start_time` 字段） |
| `utils_timer_lap(L)` | `t:lap()`：距上次 lap 的时间并更新 `last_time` |
| `utils_timer_reset(L)` | `t:reset()`：重置 `start_time`/`last_time` |
| `utils_timer(L)` | `utils.timer()`：建表并挂 `elapsed/lap/reset` C 闭包与 `start_time`/`last_time` 字段 |
| `utils_ns_time(L)` | `utils.ns_time()`：纳秒级时间（秒，浮点） |
| `utils_monotonic_time(L)` | `utils.monotonic_time()`：单调时间 |
| `utils_timestamp(L)` / `utils_timestamp_ms(L)` | Unix 时间戳（秒 / 毫秒，整数） |
| `utils_sleep_ns(L)` | `utils.sleep_ns(ns)`：Windows 短睡（<100μs）忙等待保精度；POSIX `nanosleep` |
| `utils_sleep_us / utils_sleep_ms / utils_sleep(L)` | 微/毫/秒休眠（秒支持小数） |
| `utilslib[]` / `luaopen_utils(L)` | 注册表与入口 |

---

## 5. `native/lualib/lualib_calc.c` —— `calc` 库（数学与批量运算）

### 5.1 加速开关（宏）

| 宏 | 说明 |
|----|------|
| `CALC_USE_SLEEF` | Sleef 标量/向量函数启用；未提供标量版的函数（`fabs/floor/.../logb`、`copysign/fmod/fdim` 等）显式回退 `<math.h>` |
| `CALC_SLEEF_VECTOR` | `CALC_USE_SLEEF && CALC_SIMD_AVX` 时为 1，批量一元/二元走 `Sleef_*d4_u*avx2` 4 宽向量，尾部元素标量回退 |
| `CALC_OMP_PARALLEL_FOR` | OpenMP 并行 for 评注宏；仅 `n >= 4096` 启用多线程 |
| `CALC_SIMD_AVX / CALC_SIMD_SSE2` | 手工 SIMD 特性检测（四则 `batch_add/sub/mul/div`） |
| `MATH_FUNC_UNARY / MATH_FUNC_BINARY` | 标量调用分发：Sleef 版本或原 `<math.h>` |
| `BATCH_UNARY_VEC / BATCH_BINARY_VEC / BATCH_BINARY` | 生成批量函数体的宏：校验尺寸→新建结果 `CalcArray`→循环（向量或标量）→返回 1 |
| `CALC_ARRAY_SIZE(n)` | `sizeof(CalcArray) + n*sizeof(double)`（柔性数组成员） |
| `CALC_ARRAY_META` | `"Calc.Array"` 元表名 |

### 5.2 `Calc.Array` 元方法

| 函数 | 说明 |
|------|------|
| `calc_array(L)` | `calc.array(n)`：分配柔性数组并清零；负大小报 `size must be non-negative` |
| `calc_array_index(L)` / `calc_array_newindex(L)` | 读/写元素，**0 基**（有效范围 `0 .. #arr-1`）；越界报 `array index out of bounds: N (size M)`，与 `Java.Array` 的报错形式一致 |
| `calc_array_len(L)` | `#a` |
| `calc_array_gc(L)` | 空操作（柔性数组随 userdata 自动回收） |

### 5.3 批量运算

| 函数 | 说明 |
|------|------|
| `PREFARE_BATCH_RESULT` | 宏：校验两数组等长（否则 `size mismatch`）、建结果数组、取 `double*` 指针与 `n`（源码中拼写为 `PREPARE_BATCH_RESULT`） |
| `calc_batch_add/sub/mul/div` | 手工 SIMD 四则（`CALC_OMP_PARALLEL_FOR` 可并行） |
| `calc_batch_<name>`（由 `BATCH_UNARY_VEC/ BATCH_BINARY_VEC` 生成） | 一元/二元批量函数；全部在 `calclib[]` 中用 `batch_*` 注册 |
| `calc_batch_deg / calc_batch_rad` | 角度转换批量（内部用 `calc_deg_impl/calc_rad_impl`） |
| `calc_deg_impl / calc_rad_impl` | 角度转换内联实现 |

### 5.4 标量函数

- 四则：`CALC_OP(name, op)` 宏生成 `calc_add/sub/mul/div`。
- 取整/绝对值：`calc_abs/fabs/floor/ceil/round/trunc/rint/nearbyint/lrint/llrint`。
- 极值：`calc_min/calc_max`（可变参扫描）、`calc_fmax/fmin`。
- 幂指对：`calc_pow/sqrt/cbrt/hypot/exp/exp2/expm1/log`（`log(x)` 或 `log(x, base)`）/`log10/log2/log1p/ilogb/logb`。
- 三角/双曲/特殊：`calc_sin/cos/tan/asin/acos/atan/atan2`、`calc_sinh/cosh/tanh/asinh/acosh/atanh`、`calc_erf/erfc/tgamma/lgamma`。
- 浮点操作：`calc_copysign/fmod/remainder/nextafter/fma/fmax/fmin/fdim/nan/modf/frexp/ldexp/scalbn/remquo`（`modf`/`frexp`/`remquo` 返回两个值）。
- 分类：`calc_isfinite/isinf/isnan/isnormal/signbit`。
- 常量：`calc_pi/calc_e`；角度：`calc_deg/calc_rad`。

### 5.5 随机数（xoshiro256）

| 函数 | 说明 |
|------|------|
| `xoshiro_state[4]` | 256 位状态 |
| `rotl(x, k)` | 64 位左环转 |
| `xoshiro_next()` | 状态推进并返 64 位随机数 |
| `splitmix64(uint64_t*)` | 混合函数（种子扩散） |
| `xoshiro_seed(seed)` | 用种子初始化 4 状态（`luaopen_calc` 与 `calc.seed()` 都用时间做种子） |
| `xoshiro_double()` | 64 位随机数 → [0,1) double（`>> 11` × `2^-53`） |
| `calc_random(L)` | `calc.random()` / `random(max)`（[1,max] 整数，`max<1` 报错）/ `random(min,max)`（`min>max` 报错） |
| `calc_seed(L)` | `calc.seed()` 重新播种 |

| `calclib[]` / `luaopen_calc(L)` | 注册全部标量+批量函数，建 `Calc.Array` 元表并播种 |

---

## 6. `native/lualib/utf8_utils.h` —— UTF-8 ⇄ Java 字符串

| 函数 | 说明 |
|------|------|
| `java_string_to_utf8(env, js, out_len)` | Java `String` → UTF-8 `char*`（调用方 free）；增补平面字符为 4 字节；非法序列/孤立代理项替换 `U+FFFD` |
| `utf8_to_jstring(env, s, len)` | UTF-8 → Java `String`（`jstring`）；4 字节序列还原为 UTF-16 代理对 |
| `lua_push_java_string(L, env, js)` | Java 字符串压为 Lua 字符串（空/NULL 压 nil） |
| `lua_to_java_string(env, L, idx)` | 程序用栈值 → `jstring` 包装 |
| `lua_push_java_char(L, ch)` | Java `char` → Lua 单字符字符串（BMP 码点） |
| `lua_to_java_char(L, idx)` | Lua 单字符/整数 → Java `char`（超 BMP 取高代理项） |

---

## 7. `native/jni/luajava.c` —— JNI 桥接（Java 侧 native 方法的实现）

### 7.1 状态与锁

| 符号 / 函数 | 说明 |
|-------------|------|
| `g_jvm` | 当前 JavaVM 句柄 |
| `lua_mutex` | 全局**递归**互斥锁：所有 `LuaRuntime` 共享；执行 Lua 代码 / 回调派发 / `java.yield` 均涉及 |
| `LUA_LOCK() / LUA_UNLOCK()` | 锁宏 |
| `LuaStateEntry { L, refs, next }`、`g_state_list` | `lua_State` 引用计数表 |
| `lua_state_find(L)` | 查条目 |
| `lua_state_add_ref(L)` | 引用 +1（`LuaRuntime` 创建、`LuaFunctionObj`/`LuaInvocationHandler`/`LuaTable` 持注册表引用时调用） |
| `lua_state_release_ref(L)` | 引用 -1；返回 1 表示应真正 `lua_close`（避免“先关 LuaRuntime 后销毁函数对象”的 use-after-free） |
| `JNI_OnLoad(vm, reserved)` | 库加载钩子：记 `g_jvm`、初始化递归 `lua_mutex` |
| `getEnv()` | 取（必要时附加）当前线程 JNI 环境 |
| `throwJavaException(env, className, msg)` | 抛指定类 Java 异常（类不在 classpath 回退 `RuntimeException`） |
| `throwLuaError(env, L, errCode)` | `errCode != LUA_OK` 时将 Lua 错误转为 Java 异常 |

### 7.2 类型转换

| 函数 | 说明 |
|------|------|
| `push_java_arg(L, env, arg)` | Java 对象 → Lua 值：`LuaTable`→还原为原表、`LuaFunctionObj`→还原为原函数、`String/Integer/Long/Double/Boolean/Character/...`→Lua 原生、数组/容器/其他→userdata |
| `lua_to_java_object(L, env, idx)` | Lua 栈值 → Java 对象：整数在 `INT_MIN..INT_MAX` 内箱 `Integer`，否则箱 `Long`（否则 `(jint)` 静默截断）、浮点 `Double`、布尔 `Boolean`、字符串、userdata 解包等 |
| `push_luafunc_to_lua(L, env, obj)` | `LuaFunctionObj` 经 `statePtr`/`ref` 字段还原为注册表中的 Lua 函数 |
| `push_luatable_to_lua(L, env, obj)` | `LuaTable` 还原为原 Lua 表（`setGlobal` / 调用参数 / 写回容器用） |

### 7.3 `LuaTable` native 方法

| 函数 | 说明 |
|------|------|
| `luatable_get_refs(env, obj, &L, &ref)` | 从 `LuaTable` 对象取 `statePtr`/`ref` 字段，校验有效 |
| `Java_com_luajava_LuaTable_getNative` | `get(key)`：`LUA_LOCK` → `table[key]` → `lua_to_java_object` |
| `Java_com_luajava_LuaTable_putNative` | `put(key, value)`：`LUA_LOCK` → `table[key]=value` → 释放栈 |
| `Java_com_luajava_LuaTable_sizeNative` | `#`（`rawlen`） |
| `Java_com_luajava_LuaTable_keysNative` | 遍历全部键到 Java 数组 |
| `Java_com_luajava_LuaTable_releaseNative` | 释放注册表引用与状态引用（必要时 `lua_close`） |

### 7.4 `LuaRuntime` / `LuaFunctionObj` / 代理 native 入口

| 函数 | 说明 |
|------|------|
| `Java_com_luajava_LuaRuntime__1newState` | 新建 `lua_State` 并 `lua_state_add_ref` |
| `Java_com_luajava_LuaRuntime__1doString` | 执行代码串，错误经 `throwLuaError` |
| `Java_com_luajava_LuaRuntime__1doFile` | 执行脚本文件 |
| `Java_com_luajava_LuaRuntime__1close` | 引用 -1，归零时 `lua_close` |
| `Java_com_luajava_LuaRuntime__1setGlobal` | 写全局（任意 Java 值，`push_java_arg` 规则） |
| `Java_com_luajava_LuaRuntime__1getGlobalObject` | 读全局原始类型（`LuaTable`/`LuaFunctionObj` 活引用） |
| `Java_com_luajava_LuaRuntime__1compile` | 编译 chunk 为 `LuaFunctionObj`；语法错抛 `LuaSyntaxError` |
| `Java_com_luajava_LuaRuntime_callFunctionMultiple` | 调全局函数取全部返回值 |
| `Java_com_luajava_LuaFunctionObj_callMultipleNative` | 调 `LuaFunctionObj` 取全部返回值 |
| `Java_com_luajava_LuaFunctionObj_releaseNative` | 释放 `LuaFunctionObj` |
| `Java_com_luajava_LuaInvocationHandler_invokeNative` | 动态代理方法被调用时的 C 入口：将 Java 实参压栈、调用 handler 表中同名 Lua 函数、返回值回 Java |
| `Java_com_luajava_LuaInvocationHandler_destroyNative__JI` | 释放代理（状态引用计数 -1） |
| `lua_java_callback_entry(L)` | 回调分发入口（`Java_com_luajava_LuaRuntime__1registerCallback` 注册的回调经此进入） |
| `Java_com_luajava_LuaRuntime__1registerCallback` | 注册 Java 侧回调 |

> `native/jni/com_luajava_*.h` 为机器生成的类头（`DO NOT EDIT`），只含 `JNIEXPORT` 声明。

---

## 8. Java 层内部函数

### 8.1 `java/src/com/luajava/LuaAgent.java` —— 全局线程池与对象池

| 成员 / 函数 | 说明 |
|------------|------|
| `objectRegistry`、`objectIdCounter` | 异步结果/参数对象池（id → 弱引用） |
| `totalEvictedObjects`、`wasEvicted(id)`、`recordEviction` | 池淘汰记录；`java.getObject` 用它区分“已取走”与“池溢出淘汰” |
| `totalTasksSubmitted/Completed/Failed/Timeout/Cancelled` | 任务统计 |
| `taskFutures`、`taskStartTimes`、`timedOutTasks` | 任务表与超时跟踪集合 |
| `init()` | 初始化线程池（首次提交时懒初始化，`initLock` 保护） |
| `submitTask(task)` / `submitTaskFuture(task)` / `submitTaskFuture(task, timeout, unit)` | 提交任务：无超时 / 默认 300s / 指定超时 |
| `submitTaskInternal(task, timeout, unit)` | 实际投递：跑 `AsyncRunner`、登记 future 与起始时间、必要时挂超时检查 |
| `scheduleTimeoutCheck(pid, future, ...)` | 安排超时检查（超时后给结果 `Task timeout after N MILLISECONDS`） |
| `cancelTask(pid, ...)` | 取消任务 |
| `awaitTask(pid, timeout, unit)` | 等待任务结果（供 Java 侧） |
| `getTaskStats / getRunningTaskCount / getExecutorStats / resetStats` | 统计接口 |
| `registerObject / registerObjectStrong / registerArgumentObject / releaseArgumentObject` | 对象池登记（参数对象经此传 id） |
| `peekArgumentObject / getObject(id) / unregisterObject / unregisterStrongObject` | 对象池取回与释放 |
| `cleanupStaleReferences / clearRegistry / getRegistryStats` | 清理残留引用与池统计 |
| `shutdown / shutdownNow / isShutdown / isTerminated / getState` | 关闭池（JVM 退出时自动调用） |
| `native complete(int pid, String result)` | 回调到 C（`Java_com_luajava_LuaAgent_complete`） |

### 8.2 `java/src/com/luajava/AsyncRunner.java` —— 任务执行体

| 函数 | 说明 |
|------|------|
| `invokeInstance(obj, methodName, args[, expandArrays])` | 执行实例方法任务，返回序列化结果串 |
| `runStatic(className, methodName, args[, expandArrays])` | 执行静态方法任务 |
| `runInstance(instance, methodName, args[, expandArrays])` | 实例方法统一入口 |
| `callConstructor(cls, pairs)` / `callMethod(cls, obj, name, pairs, expandArrays)` | 构造器/方法调用实现（反射） |
| `scoreMethodMatch(pts, args)` | 重载打分（精确基本类型 8 分、String 5 分等） |
| `matchArgs(pt, pairs)` | 按形参类型匹配与转换实参 |
| `convert(v, hint, t)` / `hintedValue(v, h)` / `integralInRange(...)` / `enumValue(...)` / `integralFromDouble(...)` | 字符串参数 → 目标 Java 类型转换（按 hint 字符） |
| `releaseObjectArgs(pairs)` | 任务结束后释放参数对象池引用 |
| `serialize(obj[, expandArrays])` / `serializeScalar(obj)` | 结果序列化为 C 侧解析器格式（`M:/S:/I:/N:/B:/O:`） |
| `describeError(t)` / `detail()` | 异常 → `类名.方法 -> 异常类型: 消息` 错误串 |
| `heavyCalc(countStr)` | 基准测试辅助：`countStr` 次 × 100 项 `sin(j)*cos(j)` 求和并返回字符串 |
| `isInstance(obj, className)` | 类型判断辅助 |

### 8.3 `java/src/com/luajava/JarLoader.java` —— 运行期 JAR/本地库加载

| 函数 | 说明 |
|------|------|
| `load(path)` / `load(path, natives)` | 进程级加载：去重、附加 `URLClassLoader`、`natives=true` 时提取当前平台本地库并注册 `findLibrary`；返回新增条目数（0 = 已加载过）；失败抛 `IOException` |
| `resolve(binaryName)` | 经运行期加载器解析类；找不到返回 null（不初始化类） |
| `loader()` | 返回运行期 `ClassLoader`（供 `Proxy`、`ServiceLoader` 等） |
| `loadedPaths()` | 已加载路径快照 |
| `drainWarnings()` | 取出并清空告警（最多 `WARN_LIMIT`=10 条，其余汇总 `further warnings suppressed`）；告警类型：classpath 遮蔽、跨 JAR 重名类、无匹配平台本地库、重复库名 |
| `indexJar(jar, natives)` / `indexDirectory(dir)` | 索引 JAR 条目 / class 目录 |
| `parentHas(resource)` | classpath（父加载器）是否已提供同名类（决定 `shadowed` 告警） |
| `toBinaryName(entry)` | 条目路径 → 二进制类名 |
| `isNativeEntry(entry)` / `matchesPlatform(entry)` / `matchesOs(marker, os)` / `matchesArch(marker, arch)` | 本地库判定与平台匹配（`linux-x86_64` 等标记） |
| `libraryName(entry)` | 文件名 → 库名（`libcalc.so` → `calc`，供 `System.loadLibrary` 绑定） |
| `nativeDir(jar)` | 本地库解压目录（`java.io.tmpdir/luajavane-natives/<指纹>`，指纹含路径、大小、mtime） |
| `loaded / classOwner / nativeLibs / warnings / warned` | 内部状态表 |

### 8.4 `java/src/com/luajava/LuaInvocationHandler.java` —— 动态代理回调

| 成员 / 函数 | 说明 |
|------------|------|
| `statePtr / tableRef / destroyed` | 代理持有的 Lua 状态与 handler 表注册表引用 |
| `Cleanable / CleanupTask` | `Cleaner` 兜底释放：对象被 GC 时仍释放注册表引用与状态引用 |
| `LuaInvocationHandler(long statePtr, int tableRef)` | 由 `java_createProxy` 构造 |
| `invoke(proxy, method, args)` | 接口方法被调用：`default` 方法走 `InvocationHandler.invokeDefault`，其余进 `invokeNative`（C 侧调 handler 表同名 Lua 函数） |
| `destroy()` | 显式释放（幂等） |
| `native invokeNative(proxy, method, args)` | C 侧入口（`Java_com_luajava_LuaInvocationHandler_invokeNative`） |
| `native destroyNative(statePtr, tableRef)` | C 侧释放 |

### 8.5 `java/src/com/luajava/LuaRuntime.java` —— Java 侧入口

| 成员 / 函数 | 说明 |
|------------|------|
| `loadLibrary()` / `tryLoad(path)` | 类初始化时装载本机库（`luajava.so` / `.dylib`） |
| `CLEANER` | `Cleaner` 兜底释放 `lua_State` |
| `native _newState()` / `_doString(L, s)` / `_doFile(L, path)` / `_close(L)` | 对应 `luajava.c` 中 `_1newState/_1doString/_1doFile/_1close`；`close()` 后任何访问经 `okState()` 抛 `LuaRuntimeError`（JNI 入口另有 `Lptr == 0` 守卫） |
| `native _setGlobal(L, n, v)` / `_getGlobalObject(L, n)` / `_compile(L, code)` | 全局变量与编译 |
| `native callFunctionMultiple(name, args...)` | 全局函数调用（全部返回值） |
| `native _registerCallback(L, name, cb)` | 注册 Java 回调 |
| `newTable()` 等 | 见 [Java4Lua.md](Java4Lua.md) |

### 8.6 `java/src/com/luajava/LuaTable.java` —— Lua 表活引用

| 成员 / 函数 | 说明 |
|------------|------|
| `statePtr / ref / destroyed` | 目标状态与注册表引用（-1 已释放） |
| `CLEANER / cleanable` | 析构兜底释放（只捕获 `statePtr`+`ref`，不引用本对象） |
| `LuaTable(long statePtr, int ref)` | 构造；`ref` 由 C 侧经构造器 `(JI)V` 传入 |
| `get(key)` / `put(key, val)` / `size()` / `keys()` | 经 native 读写原表；`destroyed` 后抛 `IllegalStateException` |
| `destroy()` / `close()` | 释放（幂等，`AutoCloseable`） |
| `native getNative / putNative / sizeNative / keysNative / releaseNative` | 对应 `luajava.c` 中 `Java_com_luajava_LuaTable_*Native` |

---

## 9. 修改内部代码时的检查清单

- **引用配对**：每个 `FindClass/GetMethodID/Call*Method/GetObjectArrayElement/box_arg_*` 返回值都 `DeleteLocalRef`；全局引用用 `DeleteGlobalRef`。
- **压栈个数**：库函数返回的是“压入值个数”，多压少压会破坏 Lua 栈。
- **快速路径与反射路径一致**：改 `try_method_combinations`/`lua_score_with_class` 时同步验证 `invoke_reflective_core`（7+ 参数也自动落这里）。
- **缓存键与写入条件**：改调用/访问路径时同步更新缓存键（见 1.14）；键里必须包含影响结果的全部输入（类名、成员名、参数形状/值形状、`isStatic` 分派模式），解析失败不写缓存。
- **`isStatic==-1` 的 `cls` 重赋值**：走反射静态查找必须用 `(jclass)ml->obj`。
- **锁序**：不持 `promise_mutex` 进 Lua；不持 `lua_mutex` 回调 `promise_find`；等待循环用 `java.yield`。
- **`lua_State` 引用计数**：新建 `LuaFunctionObj`/`LuaInvocationHandler`/`LuaTable` 时 `lua_state_add_ref`，释放时 `lua_state_release_ref` 并据返回值决定 `lua_close`。
- **边界防御**：`createProxy` 空接口列表、`newArray` 负长度、List 写越界、空指针均须返回明确错误串而不是解引用 NULL。
- **UTF-8**：跨语言字符串只经 `utf8_utils.h` 的 4 个转换函数，非法序列替换 `U+FFFD`。

---
*本文档覆盖 `native/lualib/`、`native/jni/` 与 `java/src/com/luajava/` 的内部函数；对外 API 见 `docs/` 其它文档。*
