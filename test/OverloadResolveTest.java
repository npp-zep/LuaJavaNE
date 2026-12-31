package com.luajava;

import org.junit.jupiter.api.Test;
import static org.junit.jupiter.api.Assertions.*;

/**
 * Lua → Java 重载解析回归测试。
 *
 * <p>覆盖两类曾经出错的路径：
 * <ul>
 *   <li><b>混合参数形状 + 隐式提升</b>：`get_possible_arg_types` 曾用共享的 static 指针数组返回候选表，
 *       递归枚举第 2 个参数时会覆盖父层列表，导致 (int, double) 这类形状永远试不到 (double, double)，
 *       只能掉到反射打分并选错重载（`Math.max(1, 2.5)` 曾返回 1）。</li>
 *   <li><b>快路径无解的形状</b>：返回数组 / short 形参等只能走反射兜底，解析结论与“无解”结论都应被缓存，
 *       重复调用必须给出同样结果。</li>
 * </ul>
 */
public class OverloadResolveTest extends BaseTest {

    private double num(String code) {
        Object[] r = L.eval(code);
        assertEquals(1, r.length, "expected a single return value from: " + code);
        return ((Number) r[0]).doubleValue();
    }

    @Test
    void mixedShapesPromoteToMatchingOverload() {
        // (int, double) 应隐式提升到 max(double, double)
        assertEquals(2.5, num("local M = java.import('java.lang.Math'); return M.max(1, 2.5)"), 1e-9);
        // (double, int) 同样提升
        assertEquals(2.5, num("local M = java.import('java.lang.Math'); return M.max(2.5, 1)"), 1e-9);
        // 全整数仍走 (int, int)，返回值是整数
        assertEquals(2, num("local M = java.import('java.lang.Math'); return M.max(1, 2)"), 1e-9);
        // 全浮点走 (double, double)
        assertEquals(2.5, num("local M = java.import('java.lang.Math'); return M.max(1.5, 2.5)"), 1e-9);
    }

    @Test
    void mixedShapesStayStableAcrossRepeatedCalls() {
        // 第 2 次起走缓存，结果必须与首次一致
        for (int i = 0; i < 3; i++) {
            assertEquals(4.5, num("local M = java.import('java.lang.Math'); return M.max(3, 4.5)"), 1e-9);
        }
    }

    @Test
    void reflectiveFallbackResultsAreStable() {
        // short/char 形参不在快路径候选里，只能反射；重复调用（命中负条目）结果一致
        for (int i = 0; i < 3; i++) {
            assertEquals(-1, num("return java.import('java.lang.Short').compare(1, 2)"), 1e-9);
        }
        // 混合形状提升到 long 形参
        for (int i = 0; i < 3; i++) {
            assertEquals(-1, num("return java.import('java.lang.Long').compare(1, 2)"), 1e-9);
        }
        // 返回数组的方法只能反射：长度与内容都要稳定
        for (int i = 0; i < 3; i++) {
            assertEquals(3, num("local s = java.import('java.lang.String'):new('a,b,c'); "
                    + "local a = s:split(','); return #a"), 1e-9);
        }
    }
}
