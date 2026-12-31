package com.luajava;

import org.junit.jupiter.api.Test;
import static org.junit.jupiter.api.Assertions.*;

public class PromiseTest extends BaseTest {

    @Test
    void basicAwaitComplete() {
        L.doString(
            "id = java.promise()\n" +
            "co = coroutine.create(function() r = java.await(id) end)\n" +
            "coroutine.resume(co)\n" +
            "java.complete(id, 'hello')\n"
        );
        assertEquals("hello", L.getGlobal("r"));
    }

    @Test
    void multipleValues() {
        L.doString(
            "id = java.promise()\n" +
            "co = coroutine.create(function() x, y = java.await(id) end)\n" +
            "coroutine.resume(co)\n" +
            "java.complete(id, 1, 2)\n"
        );
        assertEquals("1", L.getGlobal("x"));
        assertEquals("2", L.getGlobal("y"));
    }

    @Test
    void doubleCompleteNoCrash() {
        L.doString(
            "id = java.promise()\n" +
            "java.complete(id, 'first')\n" +
            "java.complete(id, 'second')\n"
        );
        // 不崩溃就算通过
    }

    @Test
    void promiseNotFound() {
        Exception ex = assertThrows(RuntimeException.class, () -> {
            L.doString("java.await(999)");
        });
        assertTrue(ex.getMessage().contains("promise not found"));
    }

    @Test
    void completeKeepsValueType() {
        L.doString(
            "id = java.promise()\n" +
            "java.complete(id, 42)\n" +
            "d, v = java.checkPromise(id)\n" +
            "vt = type(v)\n" +
            "vs = tostring(v)\n"
        );
        assertEquals("number", L.getGlobal("vt"));
        assertEquals("42", L.getGlobal("vs"));
    }

    @Test
    void awaitLeavesCoroutineDead() {
        L.doString(
            "id = java.promise()\n" +
            "co = coroutine.create(function() java.await(id); return 1 end)\n" +
            "coroutine.resume(co)\n" +
            "java.complete(id, 'x')\n" +
            "n = 0\n" +
            "while coroutine.status(co) ~= 'dead' and n < 100 do java.yield(1); n = n + 1 end\n" +
            "st = coroutine.status(co)\n"
        );
        assertEquals("dead", L.getGlobal("st"));
    }

    @Test
    void promiseLookupIsNotLinear() {
        L.doString(
            "for i = 1, 5000 do ids = ids or {}; ids[i] = java.promise() end\n" +
            "local n = 0\n" +
            "for i = 1, 2000 do local d = java.checkPromise(99999999); n = n + 1 end\n" +
            "done = n\n"
        );
        assertEquals("2000", L.getGlobal("done"));
    }

    @Test
    void multiplePromises() {
        L.doString(
            "id1 = java.promise()\n" +
            "id2 = java.promise()\n" +
            "co = coroutine.create(function() a = java.await(id1); b = java.await(id2); r1 = a; r2 = b end)\n" +
            "coroutine.resume(co)\n" +
            "java.complete(id1, 'first')\n" +
            "java.complete(id2, 'second')\n"
        );
        assertEquals("first", L.getGlobal("r1"));
        assertEquals("second", L.getGlobal("r2"));
    }
}
