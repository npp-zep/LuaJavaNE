package com.luajava;

import org.junit.jupiter.api.BeforeEach;
import org.junit.jupiter.api.Test;
import static org.junit.jupiter.api.Assertions.*;

/**
 * table 双向互调的 import 路径测试。
 *
 * <p>与 {@link TableBridgeTest}（{@code registerModule} 注解路径）互补：这里通过
 * {@code java.import("com.luajava.TestBridge")} 调用测试夹具的静态方法，验证普通方法派发下的
 * LuaTable / Map / List 行为。
 */
public class TestBridgeTest extends BaseTest {

    @BeforeEach
    void importBridge() {
        L.doString("TestBridge = java.import('com.luajava.TestBridge')");
    }

    // ========== 方向 A：Lua table -> Java (LuaTable 活引用) ==========

    @Test
    void javaReadsLuaTableFields() {
        L.doString("t = { name='world', n=42, ok=true, 10, 20, 30 }");
        L.doString("function ana() return TestBridge.analyze(t) end");
        assertEquals("name=world n=42 ok=true size=3", L.callFunction("ana"));
    }

    @Test
    void javaCountsLuaTableKeys() {
        L.doString("t = { name='world', n=42, ok=true, 10, 20, 30 }");
        L.doString("function ck() return TestBridge.countKeys(t) end");
        assertEquals(6, ((Number) L.callFunction("ck")).intValue());
    }

    @Test
    void javaWritesLuaTableLiveRef() {
        // Java 写回 Lua table，Lua 侧立即可见（活引用，不复制）
        L.doString("t = { x = 5 }");
        L.doString("function tk() TestBridge.touch(t); return t.x, t.fromJava end");
        Object[] r = L.callFunctionMultiple("tk");
        assertEquals(50, ((Number) r[0]).intValue());
        assertEquals("touched", r[1]);
    }

    // ========== 方向 B：Java Map/List -> Lua (JavaTable 惰性代理) ==========

    @Test
    void luaReadsJavaMapFields() {
        L.doString("m = TestBridge.makeMap()");
        L.doString("function ga() return m.a end; function gb() return m.b end;"
                + " function gc() return m.c end; function ml() return #m end");
        assertEquals(10, ((Number) L.callFunction("ga")).intValue());
        assertEquals(20, ((Number) L.callFunction("gb")).intValue());
        assertEquals(30, ((Number) L.callFunction("gc")).intValue());
        assertEquals(3, ((Number) L.callFunction("ml")).intValue());
    }

    @Test
    void luaIteratesJavaMap() {
        L.doString("m = TestBridge.makeMap()");
        L.doString("function msum() local s=0 for _,v in pairs(m) do s=s+v end return s end");
        assertEquals(60, ((Number) L.callFunction("msum")).intValue());
    }

    @Test
    void luaWritesJavaMap() {
        L.doString("m = TestBridge.makeMap()");
        L.doString("function mw() m.d=99; return m.d end");
        assertEquals(99, ((Number) L.callFunction("mw")).intValue());
    }

    @Test
    void luaReadsAndIteratesJavaList() {
        L.doString("l = TestBridge.makeList()");
        // List 下标 0 基（与 Java.Array 一致）
        L.doString("function lg() return l[0] .. l[1] .. l[2], #l end");
        Object[] r = L.callFunctionMultiple("lg");
        assertEquals("xyz", r[0]);
        assertEquals(3, ((Number) r[1]).intValue());
        // 越界读返回 nil；非整数键不当下标
        L.doString("function lout() return l[3], l[-1], l.foo end");
        Object[] o = L.callFunctionMultiple("lout");
        assertNull(o[0]);
        assertNull(o[1]);
        assertNull(o[2]);
        // pairs 的键同样是 0 基
        L.doString("function ljoin() local r='' for i,v in pairs(l) do r=r..i..':'..v..' ' end return r end");
        assertEquals("0:x 1:y 2:z ", L.callFunction("ljoin"));
    }

    @Test
    void luaWritesJavaList() {
        L.doString("l = TestBridge.makeList()");
        L.doString("function lw() l[1]='B'; return l[1] end");
        assertEquals("B", L.callFunction("lw"));
        // i == #l 是 0 基追加；i == #l+1 兼容 1 基写法（table.insert 走这条）
        L.doString("function lapp() l[3]='D' l[#l+1]='E' return #l, l[3], l[4] end");
        Object[] r = L.callFunctionMultiple("lapp");
        assertEquals(5, ((Number) r[0]).intValue());
        assertEquals("D", r[1]);
        assertEquals("E", r[2]);
        L.doString("function lins() table.insert(l, 'F') return #l, l[#l - 1] end");
        Object[] r2 = L.callFunctionMultiple("lins");
        assertEquals(6, ((Number) r2[0]).intValue());
        assertEquals("F", r2[1]);
        assertThrows(RuntimeException.class, () -> L.doString("l[9] = 'x'"));
        assertThrows(RuntimeException.class, () -> L.doString("l.foo = 'x'"));
    }

    // ========== 方向 A：Java 对象 -> Lua（返回 this 时复用 userdata） ==========

    @Test
    void luaReusesUserdataWhenJavaReturnsThis() {
        // StringBuilder.append 返回 this：应复用调用方已有的 userdata，而不是每次新建包装
        L.doString("sb = java.import('java.lang.StringBuilder'):new()");
        L.doString("function chained() local r = sb:append('a') return rawequal(r, sb) end");
        assertEquals(Boolean.TRUE, L.callFunction("chained"));
        // 链式调用照常工作，且串起来的就是同一个对象
        assertEquals("a1true", L.eval("local b = java.import('java.lang.StringBuilder'):new(); "
                + "return b:append('a'):append(1):append(true):toString()")[0]);
        // 返回非 this 的对象仍是新的包装（subList 返回新的 List 视图）
        L.doString("l = java.import('java.util.ArrayList'):new(); l:add('a'); l:add('b')");
        L.doString("function sub() return rawequal(l, l:subList(0, 1)) end");
        assertEquals(Boolean.FALSE, L.callFunction("sub"));
        // 返回 String 的方法仍按原规则转成 Lua 字符串（intern 返回自身也不能变成 userdata）
        assertEquals("string", L.eval("return type(java.import('java.lang.String'):new('x'):intern())")[0]);
        // “返回 this”标志是按方法+形状缓存、由上次调用结果反推的，但每次复用都必须按
        // 接收者本身判定：两个实例交替调用不能串，标志也不能把结果固定成某一种
        L.doString("sb2 = java.import('java.lang.StringBuilder'):new()");
        L.doString("function two() sb:append('x'); sb2:append('y'); "
                + "return rawequal(sb2:append('z'), sb2) and not rawequal(sb2:append('w'), sb) end");
        assertEquals(Boolean.TRUE, L.callFunction("two"));
    }
}
