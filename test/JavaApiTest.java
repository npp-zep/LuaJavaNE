package com.luajava;

import org.junit.jupiter.api.Test;
import static org.junit.jupiter.api.Assertions.*;

/** Java 侧调用接口（eval / getFunction / newTable / try-with-resources）测试。 */
public class JavaApiTest extends BaseTest {

    @Test
    void evalReturnsAllValues() {
        Object[] r = L.eval("return 1 + 2, 'ok'");
        assertEquals(2, r.length);
        assertEquals(3, ((Number) r[0]).intValue());
        assertEquals("ok", r[1]);
    }

    @Test
    void evalAcceptsArguments() {
        Object[] r = L.eval("local a, b = ...; return a * b", 6, 7);
        assertEquals(42, ((Number) r[0]).intValue());
    }

    @Test
    void evalPropagatesSyntaxError() {
        assertThrows(com.luajava.exception.LuaSyntaxError.class, () -> L.eval("function ("));
    }

    @Test
    void getFunctionReturnsCallable() {
        L.doString("function add(a, b) return a + b end");
        try (LuaFunctionObj fn = L.getFunction("add")) {
            assertNotNull(fn);
            assertEquals(5, ((Number) fn.call(2, 3)).intValue());
        }
    }

    @Test
    void getFunctionMissingOrNotFunctionReturnsNull() {
        L.doString("x = 42");
        assertNull(L.getFunction("missing"));
        assertNull(L.getFunction("x"));
    }

    @Test
    void newTableIsLiveReference() {
        try (LuaTable t = L.newTable()) {
            assertNotNull(t);
            t.put("x", 7);
            L.setGlobal("t", t);   // LuaTable 传回 Lua 应还原为原 table，而不是 Java userdata
            L.doString("function bump() t.x = t.x + 1; return t.x end");
            assertEquals(8, ((Number) L.callFunction("bump")).intValue());
            assertEquals(8, ((Number) t.get("x")).intValue());
        }
    }

    @Test
    void closeIsIdempotentAndDestroys() {
        LuaTable t = L.newTable();
        t.close();
        t.close();
        assertThrows(IllegalStateException.class, () -> t.get("x"));
    }
}
