package com.luajava;

import java.io.File;
import java.lang.ref.Cleaner;
import java.lang.reflect.Method;
import com.luajava.exception.LuaRuntimeError;
import java.util.concurrent.ConcurrentHashMap;
import java.util.logging.Level;
import java.util.logging.Logger;

/**
 * Lua 运行时环境，封装一个 lua_State*。
 * 实现 AutoCloseable 以支持 try-with-resources 自动释放资源。
 * 注意：多个 LuaRuntime 共享同一个全局线程池（LuaAgent），
 * 但关闭单个实例不会关闭线程池，线程池需在程序退出时显式关闭。
 */
public class LuaRuntime implements AutoCloseable {
    private static final Logger LOGGER = Logger.getLogger(LuaRuntime.class.getName());
    private static boolean loaded = false;

    static {
        loadLibrary();
    }

    private static void loadLibrary() {
        if (loaded) return;
        
        // 1. 从系统属性获取库路径
        String propPath = System.getProperty("luajava.library.path");
        if (propPath != null && tryLoad(propPath)) return;
        
        // 2. 从环境变量获取库路径
        String envPath = System.getenv("LUAJAVA_LIBRARY_PATH");
        if (envPath != null && tryLoad(envPath)) return;
        
        // 3. 尝试系统库路径
        try {
            System.loadLibrary("luajava");
            loaded = true;
            return;
        } catch (UnsatisfiedLinkError e) {
            // 继续尝试
        }
        
        // 4. 在当前目录和 build 目录查找（支持 .so / .dylib / .dll）
        String cwd = System.getProperty("user.dir");
        String osName = System.getProperty("os.name").toLowerCase();
        String libExt = osName.contains("win") ? "dll"
                      : (osName.contains("mac") ? "dylib" : "so");

        String[] searchPaths = {
            cwd + "/build/luajava." + libExt,
            cwd + "/luajava." + libExt,
            cwd + "/libluajava." + libExt,
            // MSVC 多配置生成器把产物放在 build/Release 或 build/Debug
            cwd + "/build/Release/luajava." + libExt,
            cwd + "/build/Debug/luajava." + libExt,
            cwd + "/build/luajava.so",
            cwd + "/luajava.so",
            cwd + "/build/luajava.dylib",
            cwd + "/luajava.dylib",
            cwd + "/build/luajava.dll",
            cwd + "/luajava.dll"
        };
        
        for (String path : searchPaths) {
            if (tryLoad(path)) return;
        }
        
        throw new UnsatisfiedLinkError(
            "Cannot find luajava library. Tried:\n" +
            String.join("\n  ", searchPaths) +
            "\nSet -Dluajava.library.path=... or LUAJAVA_LIBRARY_PATH env var"
        );
    }

    private static boolean tryLoad(String path) {
        try {
            File file = new File(path);
            if (file.exists()) {
                System.load(file.getAbsolutePath());
                loaded = true;
                LOGGER.info("Loaded luajava library from: " + path);
                return true;
            }
        } catch (UnsatisfiedLinkError e) {
            LOGGER.fine("Failed to load from " + path + ": " + e.getMessage());
        }
        return false;
    }

    long statePtr; // 包访问，供 JNI 使用
    private final Cleaner.Cleanable cleanable;
    private static final Cleaner CLEANER = Cleaner.create();

    public LuaRuntime() {
        LuaAgent.init(); // 确保线程池已初始化（共享）
        statePtr = _newState();
        long createdState = statePtr;
        // Cleaner 只捕获状态指针，不引用 LuaRuntime 自身，避免阻止回收
        cleanable = CLEANER.register(this, () -> _close(createdState));
    }

    /**
     * 确认状态仍有效；若已 close 则抛出 {@link LuaRuntimeError}。
     * 关闭后 native 侧没有状态可解引用，若无此守卫会直接段错误。
     */
    private long okState() {
        if (statePtr == 0) {
            throw new LuaRuntimeError("LuaRuntime has been closed");
        }
        return statePtr;
    }

    public void doString(String script) {
        _doString(okState(), script);
    }

    /**
     * 关闭 Lua 状态，释放本机资源。
     * 多次调用无害。关闭后任何访问都会抛出 {@link LuaRuntimeError}。
     */
    @Override
    public void close() {
        if (statePtr != 0) {
            statePtr = 0;
            cleanable.clean(); // 显式 close 与 GC 清理共用同一个 Cleanable，最多执行一次
        }
    }

    public void setGlobal(String name, Object value) {
        _setGlobal(okState(), name, value);
    }

    public String getGlobal(String name) {
        Object v = _getGlobalObject(okState(), name);
        return v == null ? null : String.valueOf(v);
    }

    public Object getGlobalObject(String name) {
        return _getGlobalObject(okState(), name);
    }

    /**
     * 读取全局函数；不存在或不是函数时返回 null。
     */
    public LuaFunctionObj getFunction(String name) {
        Object v = _getGlobalObject(okState(), name);
        return v instanceof LuaFunctionObj ? (LuaFunctionObj) v : null;
    }

    /**
     * 新建一个空 Lua table（活引用），用完调用 {@link LuaTable#destroy()}。
     */
    public LuaTable newTable() {
        LuaFunctionObj chunk = compile("return {}");
        if (chunk == null) {
            return null;
        }
        try {
            Object v = chunk.call();
            return v instanceof LuaTable ? (LuaTable) v : null;
        } finally {
            chunk.destroy();
        }
    }

    /**
     * 执行一段 Lua 代码（chunk），返回全部返回值。
     * 参数通过 {@code ...} 传入 chunk，例如 {@code eval("local a,b = ...; return a+b", 1, 2)}。
     *
     * @throws com.luajava.exception.LuaSyntaxError 编译失败
     * @throws com.luajava.exception.LuaRuntimeError 执行失败
     */
    public Object[] eval(String code, Object... args) {
        LuaFunctionObj chunk = compile(code);
        if (chunk == null) {
            return new Object[0];
        }
        try {
            return chunk.callMultiple(args);
        } finally {
            chunk.destroy();
        }
    }

    public Object callFunction(String name, Object... args) {
        Object[] r = callFunctionMultiple(name, args);
        return (r != null && r.length > 0) ? r[0] : null;
    }

    public Object[] callFunctionMultiple(String name, Object... args) {
        return callFunctionMultipleNative(okState(), name, args);
    }

    private native Object[] callFunctionMultipleNative(long L, String name, Object... args);

    public LuaFunctionObj compile(String code) {
        long L = okState();
        int ref = _compile(L, code);
        return ref < 0 ? null : new LuaFunctionObj(L, ref);
    }

    public void doFile(String path) {
        _doFile(okState(), path);
    }

    /**
     * 注册一个带有 @LuaModule 和 @LuaFunction 注解的 Java 对象。
     * 方法将被注册为 Lua 全局函数，前缀为模块名（若指定）。
     */
    public void registerModule(Object module) {
        Class<?> clazz = module.getClass();
        LuaModule modAnn = clazz.getAnnotation(LuaModule.class);
        String prefix = (modAnn != null && !modAnn.value().isEmpty()) ? modAnn.value() + "_" : "";
        for (Method m : clazz.getDeclaredMethods()) {
            LuaFunction ann = m.getAnnotation(LuaFunction.class);
            if (ann != null) {
                String name = ann.value().isEmpty() ? m.getName() : ann.value();
                _registerCallback(okState(), prefix + name, new LuaJavaCallback(module, m));
            }
        }
    }

    // ---------- native methods ----------
    private native long _newState();
    private native void _doString(long L, String s);
    private static native void _close(long L);
    private native void _setGlobal(long L, String n, Object v);
    private native Object _getGlobalObject(long L, String n);
    private native int _compile(long L, String code);
    private native void _doFile(long L, String path);
    private native void _registerCallback(long L, String name, LuaJavaCallback cb);
}