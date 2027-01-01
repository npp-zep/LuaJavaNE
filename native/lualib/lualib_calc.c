// native/lualib/lualib_calc.c — 完整 C99 <math.h> + Sleef SIMD 加速版本（重构）
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <time.h>
#include <stdint.h>

/* ========== 通用宏 ========== */
#define CALC_CAT_(a, b) a##b
#define CALC_CAT(a, b)  CALC_CAT_(a, b)

/* ========== Sleef 头文件 ==========
 * 向量内核 Sleef_*d2_*advsimd / Sleef_*d4_*avx2 及标量 Sleef_*_u10/u15
 * 的声明都在 <sleef.h>；缺它会退成隐式声明（C99 报错）。 */
#if defined(CALC_USE_SLEEF) || defined(CALC_USE_SLEEF_NEON)
#include <sleef.h>
#endif

/* ========== OpenMP 批量并行 ========== */
#if defined(CALC_USE_OPENMP)
  #include <omp.h>
  #define CALC_OMP_PRAGMA_1 _Pragma("omp parallel for schedule(static) if(n >= 4096)")
  #define CALC_OMP_DEFAULT 1
#else
  #define CALC_OMP_PRAGMA_1
  #define CALC_OMP_DEFAULT 0
#endif
#define CALC_OMP_PRAGMA_0
#define CALC_OMP_PRAGMA(sel) CALC_CAT(CALC_OMP_PRAGMA_, sel)

/* ========== 可移植常量 ========== */
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_E
#define M_E  2.71828182845904523536
#endif

/* ========== SIMD 检测（四则运算 + Sleef 向量后端） ========== */
#if defined(__aarch64__)
  #include <arm_neon.h>
  #define CALC_SIMD_NEON 1
  #define CALC_SIMD_WIDTH 2
  #define CALC_SIMD_VEC_TYPE float64x2_t
  #define CALC_SIMD_LOAD(p)    vld1q_f64(p)
  #define CALC_SIMD_STORE(p, v) vst1q_f64((p), (v))
  #define CALC_SIMD_ADD(a, b)  vaddq_f64(a, b)
  #define CALC_SIMD_SUB(a, b)  vsubq_f64(a, b)
  #define CALC_SIMD_MUL(a, b)  vmulq_f64(a, b)
  #define CALC_SIMD_DIV(a, b)  vdivq_f64(a, b)
#elif defined(__AVX__)
  #include <immintrin.h>
  #define CALC_SIMD_AVX 1
  #define CALC_SIMD_WIDTH 4
  #define CALC_SIMD_VEC_TYPE __m256d
  #define CALC_SIMD_LOAD(p)    _mm256_loadu_pd(p)
  #define CALC_SIMD_STORE(p, v) _mm256_storeu_pd((p), (v))
  #define CALC_SIMD_ADD(a, b)  _mm256_add_pd(a, b)
  #define CALC_SIMD_SUB(a, b)  _mm256_sub_pd(a, b)
  #define CALC_SIMD_MUL(a, b)  _mm256_mul_pd(a, b)
  #define CALC_SIMD_DIV(a, b)  _mm256_div_pd(a, b)
#elif defined(__SSE2__)
  #include <emmintrin.h>
  #define CALC_SIMD_SSE2 1
  #define CALC_SIMD_WIDTH 2
  #define CALC_SIMD_VEC_TYPE __m128d
  #define CALC_SIMD_LOAD(p)    _mm_loadu_pd(p)
  #define CALC_SIMD_STORE(p, v) _mm_storeu_pd((p), (v))
  #define CALC_SIMD_ADD(a, b)  _mm_add_pd(a, b)
  #define CALC_SIMD_SUB(a, b)  _mm_sub_pd(a, b)
  #define CALC_SIMD_MUL(a, b)  _mm_mul_pd(a, b)
  #define CALC_SIMD_DIV(a, b)  _mm_div_pd(a, b)
#else
  #define CALC_SIMD_WIDTH 0
#endif

/* ========== Sleef 向量 API ========== */
#if defined(CALC_USE_SLEEF) && defined(CALC_SIMD_AVX)
  #define CALC_SLEEF_VECTOR 1
  #define CALC_SLEEF_V_fabs(x)     _mm256_andnot_pd(_mm256_set1_pd(-0.0), (x))
  #define CALC_SLEEF_V_sqrt(x)     _mm256_sqrt_pd(x)
  #define CALC_SLEEF_V_cbrt(x)     Sleef_cbrtd4_u10avx2(x)
  #define CALC_SLEEF_V_exp(x)      Sleef_expd4_u10avx2(x)
  #define CALC_SLEEF_V_exp2(x)     Sleef_exp2d4_u10avx2(x)
  #define CALC_SLEEF_V_expm1(x)    Sleef_expm1d4_u10avx2(x)
  #define CALC_SLEEF_V_log(x)      Sleef_logd4_u10avx2(x)
  #define CALC_SLEEF_V_log10(x)    Sleef_log10d4_u10avx2(x)
  #define CALC_SLEEF_V_log2(x)     Sleef_log2d4_u10avx2(x)
  #define CALC_SLEEF_V_log1p(x)    Sleef_log1pd4_u10avx2(x)
  #define CALC_SLEEF_V_sin(x)      Sleef_sind4_u10avx2(x)
  #define CALC_SLEEF_V_cos(x)      Sleef_cosd4_u10avx2(x)
  #define CALC_SLEEF_V_tan(x)      Sleef_tand4_u10avx2(x)
  #define CALC_SLEEF_V_asin(x)     Sleef_asind4_u10avx2(x)
  #define CALC_SLEEF_V_acos(x)     Sleef_acosd4_u10avx2(x)
  #define CALC_SLEEF_V_atan(x)     Sleef_atand4_u10avx2(x)
  #define CALC_SLEEF_V_sinh(x)     Sleef_sinhd4_u10avx2(x)
  #define CALC_SLEEF_V_cosh(x)     Sleef_coshd4_u10avx2(x)
  #define CALC_SLEEF_V_tanh(x)     Sleef_tanhd4_u10avx2(x)
  #define CALC_SLEEF_V_asinh(x)    Sleef_asinhd4_u10avx2(x)
  #define CALC_SLEEF_V_acosh(x)    Sleef_acoshd4_u10avx2(x)
  #define CALC_SLEEF_V_atanh(x)    Sleef_atanhd4_u10avx2(x)
  #define CALC_SLEEF_V_erf(x)      Sleef_erfd4_u10avx2(x)
  #define CALC_SLEEF_V_erfc(x)     Sleef_erfcd4_u15avx2(x)
  #define CALC_SLEEF_V_tgamma(x)   Sleef_tgammad4_u10avx2(x)
  #define CALC_SLEEF_V_lgamma(x)   Sleef_lgammad4_u10avx2(x)
  #define CALC_SLEEF_VB_pow(x, y)    Sleef_powd4_u10avx2((x), (y))
  #define CALC_SLEEF_VB_atan2(x, y)  Sleef_atan2d4_u10avx2((x), (y))
  #define CALC_SLEEF_VB_hypot(x, y)  Sleef_hypotd4_u35avx2((x), (y))
#elif defined(CALC_USE_SLEEF_NEON) && defined(CALC_SIMD_NEON)
  #define CALC_SLEEF_VECTOR 1
  #define CALC_SLEEF_V_fabs(x)     vabsq_f64(x)
  #define CALC_SLEEF_V_sqrt(x)     vsqrtq_f64(x)
  #define CALC_SLEEF_V_cbrt(x)     Sleef_cbrtd2_u10advsimd(x)
  #define CALC_SLEEF_V_exp(x)      Sleef_expd2_u10advsimd(x)
  #define CALC_SLEEF_V_exp2(x)     Sleef_exp2d2_u10advsimd(x)
  #define CALC_SLEEF_V_expm1(x)    Sleef_expm1d2_u10advsimd(x)
  #define CALC_SLEEF_V_log(x)      Sleef_logd2_u10advsimd(x)
  #define CALC_SLEEF_V_log10(x)    Sleef_log10d2_u10advsimd(x)
  #define CALC_SLEEF_V_log2(x)     Sleef_log2d2_u10advsimd(x)
  #define CALC_SLEEF_V_log1p(x)    Sleef_log1pd2_u10advsimd(x)
  #define CALC_SLEEF_V_sin(x)      Sleef_sind2_u10advsimd(x)
  #define CALC_SLEEF_V_cos(x)      Sleef_cosd2_u10advsimd(x)
  #define CALC_SLEEF_V_tan(x)      Sleef_tand2_u10advsimd(x)
  #define CALC_SLEEF_V_asin(x)     Sleef_asind2_u10advsimd(x)
  #define CALC_SLEEF_V_acos(x)     Sleef_acosd2_u10advsimd(x)
  #define CALC_SLEEF_V_atan(x)     Sleef_atand2_u10advsimd(x)
  #define CALC_SLEEF_V_sinh(x)     Sleef_sinhd2_u10advsimd(x)
  #define CALC_SLEEF_V_cosh(x)     Sleef_coshd2_u10advsimd(x)
  #define CALC_SLEEF_V_tanh(x)     Sleef_tanhd2_u10advsimd(x)
  #define CALC_SLEEF_V_asinh(x)    Sleef_asinhd2_u10advsimd(x)
  #define CALC_SLEEF_V_acosh(x)    Sleef_acoshd2_u10advsimd(x)
  #define CALC_SLEEF_V_atanh(x)    Sleef_atanhd2_u10advsimd(x)
  #define CALC_SLEEF_V_erf(x)      Sleef_erfd2_u10advsimd(x)
  #define CALC_SLEEF_V_erfc(x)     Sleef_erfcd2_u15advsimd(x)
  #define CALC_SLEEF_V_tgamma(x)   Sleef_tgammad2_u10advsimd(x)
  #define CALC_SLEEF_V_lgamma(x)   Sleef_lgammad2_u10advsimd(x)
  #define CALC_SLEEF_VB_pow(x, y)    Sleef_powd2_u10advsimd((x), (y))
  #define CALC_SLEEF_VB_atan2(x, y)  Sleef_atan2d2_u10advsimd((x), (y))
  #define CALC_SLEEF_VB_hypot(x, y)  Sleef_hypotd2_u35advsimd((x), (y))
#else
  #define CALC_SLEEF_VECTOR 0
#endif

/* ========== 函数级选择开关 ==========
 * CALC_SEL_xxx：1 = Sleef 向量，0 = libm + OMP。
 * CALC_OMP_SEL_xxx：1 = 启用 OMP，0 = 强制单线程（默认全为 1）。
 * 未启用 Sleef 向量时全部 CALC_SEL_xxx 为 0，统一走 libm + OMP。 */
#define CALC_OMP_SEL_sin 1
#define CALC_OMP_SEL_cos 1
#define CALC_OMP_SEL_tan 1

#if CALC_SLEEF_VECTOR
  #define CALC_SEL_abs    1
  #define CALC_SEL_sqrt   1
  #define CALC_SEL_cbrt   1
  #define CALC_SEL_exp    1
  #define CALC_SEL_exp2   1
  #define CALC_SEL_expm1  1
  #define CALC_SEL_log    1
  #define CALC_SEL_log10  1
  #define CALC_SEL_log2   1
  #define CALC_SEL_log1p  1
  #define CALC_SEL_sin    1
  #define CALC_SEL_cos    1
  #define CALC_SEL_tan    1
  #define CALC_SEL_asin   1
  #define CALC_SEL_acos   1
  #define CALC_SEL_atan   1
  #define CALC_SEL_sinh   1
  #define CALC_SEL_cosh   1
  #define CALC_SEL_tanh   1
  #define CALC_SEL_asinh  1
  #define CALC_SEL_acosh  1
  #define CALC_SEL_atanh  1
  #define CALC_SEL_erf    1
  #define CALC_SEL_erfc   1
  #define CALC_SEL_tgamma 1
  #define CALC_SEL_lgamma 1
  #define CALC_SEL_pow    1
  #define CALC_SEL_atan2  1
  #define CALC_SEL_hypot  1
  #if defined(CALC_SIMD_NEON)
    /* ARM64：sqrt 用硬件 fsqrt，pow/exp 系向量化负优化 */
    #undef CALC_SEL_sqrt
    #define CALC_SEL_sqrt 0
    #undef CALC_SEL_pow
    #define CALC_SEL_pow  0
    #undef CALC_SEL_exp
    #define CALC_SEL_exp  0
    #undef CALC_SEL_exp2
    #define CALC_SEL_exp2 0
    #undef CALC_SEL_expm1
    #define CALC_SEL_expm1 0
    /* 三角函数：Sleef d2 单线程实测 42ms，libm+OMP 4 线程 18.5ms（Termux, N=1e6），
     * 与 sqrt/pow/exp 一致改走 libm + OMP。
     * 注：该结论来自 OMP 构建之间的稳定对比；无 OMP 构建在 energy_step 调度下
     * 会因核频（442–2002MHz）漂移，绝对值不可信。 */
    #undef CALC_SEL_sin
    #define CALC_SEL_sin 0
    #undef CALC_SEL_cos
    #define CALC_SEL_cos 0
    #undef CALC_SEL_tan
    #define CALC_SEL_tan 0
  #endif
#else
  #define CALC_SEL_abs    0
  #define CALC_SEL_sqrt   0
  #define CALC_SEL_cbrt   0
  #define CALC_SEL_exp    0
  #define CALC_SEL_exp2   0
  #define CALC_SEL_expm1  0
  #define CALC_SEL_log    0
  #define CALC_SEL_log10  0
  #define CALC_SEL_log2   0
  #define CALC_SEL_log1p  0
  #define CALC_SEL_sin    0
  #define CALC_SEL_cos    0
  #define CALC_SEL_tan    0
  #define CALC_SEL_asin   0
  #define CALC_SEL_acos   0
  #define CALC_SEL_atan   0
  #define CALC_SEL_sinh   0
  #define CALC_SEL_cosh   0
  #define CALC_SEL_tanh   0
  #define CALC_SEL_asinh  0
  #define CALC_SEL_acosh  0
  #define CALC_SEL_atanh  0
  #define CALC_SEL_erf    0
  #define CALC_SEL_erfc   0
  #define CALC_SEL_tgamma 0
  #define CALC_SEL_lgamma 0
  #define CALC_SEL_pow    0
  #define CALC_SEL_atan2  0
  #define CALC_SEL_hypot  0
#endif

/* ========== 高质量伪随机数：xoshiro256** ========== */
static uint64_t xoshiro_state[4];

static inline uint64_t rotl(const uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
}

static uint64_t xoshiro_next(void) {
    const uint64_t result = rotl(xoshiro_state[1] * 5, 7) * 9;
    const uint64_t t = xoshiro_state[1] << 17;
    xoshiro_state[2] ^= xoshiro_state[0];
    xoshiro_state[3] ^= xoshiro_state[1];
    xoshiro_state[1] ^= xoshiro_state[2];
    xoshiro_state[0] ^= xoshiro_state[3];
    xoshiro_state[2] ^= t;
    xoshiro_state[3] = rotl(xoshiro_state[3], 45);
    return result;
}

static uint64_t splitmix64(uint64_t *x) {
    uint64_t z = (*x += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static void xoshiro_seed(uint64_t seed) {
    xoshiro_state[0] = splitmix64(&seed);
    xoshiro_state[1] = splitmix64(&seed);
    xoshiro_state[2] = splitmix64(&seed);
    xoshiro_state[3] = splitmix64(&seed);
}

static double xoshiro_double(void) {
    return (xoshiro_next() >> 11) * 0x1.0p-53;
}

/* ========== Calc.Array 柔性数组 ========== */
#define CALC_ARRAY_META "Calc.Array"

typedef struct {
    int len;
#if defined(_MSC_VER)
    /* MSVC 不支持 C99 柔性数组成员，用 1 元素数组占位（分配仍按 offsetof 计算） */
    double data[1];
#else
    double data[];
#endif
} CalcArray;

/* 用 offsetof 而不是 sizeof：MSVC 的占位元素不会造成额外浪费 */
#define CALC_ARRAY_SIZE(n) (offsetof(CalcArray, data) + (size_t)(n) * sizeof(double))

static int calc_array(lua_State *L) {
    int n = (int)luaL_checkinteger(L, 1);
    if (n < 0) luaL_error(L, "size must be non-negative");
    CalcArray *arr = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(n), 0);
    arr->len = n;
    memset(arr->data, 0, n * sizeof(double));
    luaL_getmetatable(L, CALC_ARRAY_META);
    lua_setmetatable(L, -2);
    return 1;
}

// 下标 1 基（Lua 习惯）：有效范围 1 .. #arr
static int calc_array_index(lua_State *L) {
    CalcArray *arr = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    int idx = (int)luaL_checkinteger(L, 2);
    if (idx < 1 || idx > arr->len)
        return luaL_error(L, "array index out of bounds: %d (size %d)", idx, arr->len);
    lua_pushnumber(L, arr->data[idx - 1]);
    return 1;
}

static int calc_array_newindex(lua_State *L) {
    CalcArray *arr = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    int idx = (int)luaL_checkinteger(L, 2);
    if (idx < 1 || idx > arr->len)
        return luaL_error(L, "array index out of bounds: %d (size %d)", idx, arr->len);
    arr->data[idx - 1] = luaL_checknumber(L, 3);
    return 0;
}

static int calc_array_len(lua_State *L) {
    CalcArray *arr = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    lua_pushinteger(L, arr->len);
    return 1;
}

static int calc_array_gc(lua_State *L) {
    (void)L;
    return 0;
}

/* ========== 批量运算准备宏 ========== */
#define PREPARE_BATCH_UNARY(L) \
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META); \
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(a->len), 0); \
    c->len = a->len; \
    luaL_getmetatable(L, CALC_ARRAY_META); \
    lua_setmetatable(L, -2); \
    double* __restrict da = a->data; \
    double* __restrict dc = c->data; \
    int n = a->len

#define PREPARE_BATCH_BINARY(L) \
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META); \
    CalcArray *b = (CalcArray*)luaL_checkudata(L, 2, CALC_ARRAY_META); \
    if (a->len != b->len) return luaL_error(L, "size mismatch"); \
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(a->len), 0); \
    c->len = a->len; \
    luaL_getmetatable(L, CALC_ARRAY_META); \
    lua_setmetatable(L, -2); \
    double* __restrict da = a->data; \
    double* __restrict db = b->data; \
    double* __restrict dc = c->data; \
    int n = a->len

/* ========== 批量四则运算（SIMD 可选） ========== */
#if CALC_SIMD_WIDTH > 0
#define BATCH_ARITH(name, op, vop) \
static int calc_batch_##name(lua_State *L) { \
    PREPARE_BATCH_BINARY(L); \
    CALC_OMP_PRAGMA(CALC_OMP_DEFAULT) \
    for (int i = 0; i < n; i += CALC_SIMD_WIDTH) { \
        if (i + CALC_SIMD_WIDTH - 1 < n) { \
            CALC_SIMD_VEC_TYPE va = CALC_SIMD_LOAD(da + i); \
            CALC_SIMD_VEC_TYPE vb = CALC_SIMD_LOAD(db + i); \
            CALC_SIMD_STORE(dc + i, vop(va, vb)); \
        } else { \
            for (int j = i; j < n; j++) dc[j] = da[j] op db[j]; \
        } \
    } \
    return 1; \
}
#else
#define BATCH_ARITH(name, op, vop) \
static int calc_batch_##name(lua_State *L) { \
    PREPARE_BATCH_BINARY(L); \
    CALC_OMP_PRAGMA(CALC_OMP_DEFAULT) \
    for (int i = 0; i < n; i++) dc[i] = da[i] op db[i]; \
    return 1; \
}
#endif

BATCH_ARITH(add, +, CALC_SIMD_ADD)
BATCH_ARITH(sub, -, CALC_SIMD_SUB)
BATCH_ARITH(mul, *, CALC_SIMD_MUL)
BATCH_ARITH(div, /, CALC_SIMD_DIV)

/* ========== 批量一元/二元函数生成器 ========== */
#define BATCH_UNARY_VEC(name, func, omp) \
static int calc_batch_##name(lua_State *L) { \
    PREPARE_BATCH_UNARY(L); \
    CALC_OMP_PRAGMA(omp) \
    for (int i = 0; i < n; i += CALC_SIMD_WIDTH) { \
        if (i + CALC_SIMD_WIDTH - 1 < n) { \
            CALC_SIMD_VEC_TYPE v = CALC_SIMD_LOAD(da + i); \
            CALC_SIMD_STORE(dc + i, CALC_SLEEF_V_##func(v)); \
        } else { \
            for (int j = i; j < n; j++) dc[j] = func(da[j]); \
        } \
    } \
    return 1; \
}

#define BATCH_UNARY_LIBM(name, func, omp) \
static int calc_batch_##name(lua_State *L) { \
    PREPARE_BATCH_UNARY(L); \
    CALC_OMP_PRAGMA(omp) \
    for (int i = 0; i < n; i++) dc[i] = func(da[i]); \
    return 1; \
}

#define BATCH_BINARY_VEC(name, func, omp) \
static int calc_batch_##name(lua_State *L) { \
    PREPARE_BATCH_BINARY(L); \
    CALC_OMP_PRAGMA(omp) \
    for (int i = 0; i < n; i += CALC_SIMD_WIDTH) { \
        if (i + CALC_SIMD_WIDTH - 1 < n) { \
            CALC_SIMD_VEC_TYPE x = CALC_SIMD_LOAD(da + i); \
            CALC_SIMD_VEC_TYPE y = CALC_SIMD_LOAD(db + i); \
            CALC_SIMD_STORE(dc + i, CALC_SLEEF_VB_##func(x, y)); \
        } else { \
            for (int j = i; j < n; j++) dc[j] = func(da[j], db[j]); \
        } \
    } \
    return 1; \
}

#define BATCH_BINARY_LIBM(name, func, omp) \
static int calc_batch_##name(lua_State *L) { \
    PREPARE_BATCH_BINARY(L); \
    CALC_OMP_PRAGMA(omp) \
    for (int i = 0; i < n; i++) dc[i] = func(da[i], db[i]); \
    return 1; \
}

/* 按 CALC_SEL_xxx 选择向量化或 libm 实现 */
#if CALC_SLEEF_VECTOR
  #define CALC_UNARY_IMPL_1  BATCH_UNARY_VEC
  #define CALC_UNARY_IMPL_0  BATCH_UNARY_LIBM
  #define CALC_BINARY_IMPL_1 BATCH_BINARY_VEC
  #define CALC_BINARY_IMPL_0 BATCH_BINARY_LIBM
#else
  /* 无向量能力时 CALC_SEL_xxx 全为 0，_1 分支不会被调用；
   * 映射到 libm 只是为了宏定义完整、避免展开错误。 */
  #define CALC_UNARY_IMPL_1  BATCH_UNARY_LIBM
  #define CALC_UNARY_IMPL_0  BATCH_UNARY_LIBM
  #define CALC_BINARY_IMPL_1 BATCH_BINARY_LIBM
  #define CALC_BINARY_IMPL_0 BATCH_BINARY_LIBM
#endif

#define BATCH_UNARY_AUTO(sel, name, func, omp) \
    CALC_CAT(CALC_UNARY_IMPL_, sel)(name, func, omp)
#define BATCH_BINARY_AUTO(sel, name, func, omp) \
    CALC_CAT(CALC_BINARY_IMPL_, sel)(name, func, omp)

/* ========== 生成批量一元函数 ========== */
BATCH_UNARY_AUTO(CALC_SEL_abs,  abs,  fabs,  CALC_OMP_DEFAULT)
BATCH_UNARY_LIBM(floor,  floor,  CALC_OMP_DEFAULT)
BATCH_UNARY_LIBM(ceil,   ceil,   CALC_OMP_DEFAULT)
BATCH_UNARY_LIBM(round,  round,  CALC_OMP_DEFAULT)
BATCH_UNARY_LIBM(trunc,  trunc,  CALC_OMP_DEFAULT)
BATCH_UNARY_LIBM(rint,   rint,   CALC_OMP_DEFAULT)
BATCH_UNARY_LIBM(nearbyint, nearbyint, CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_sqrt,   sqrt,   sqrt,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_cbrt,   cbrt,   cbrt,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_exp,    exp,    exp,    CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_exp2,   exp2,   exp2,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_expm1,  expm1,  expm1,  CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_log,    log,    log,    CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_log10,  log10,  log10,  CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_log2,   log2,   log2,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_log1p,  log1p,  log1p,  CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_sin,    sin,    sin,    CALC_OMP_SEL_sin)
BATCH_UNARY_AUTO(CALC_SEL_cos,    cos,    cos,    CALC_OMP_SEL_cos)
BATCH_UNARY_AUTO(CALC_SEL_tan,    tan,    tan,    CALC_OMP_SEL_tan)
BATCH_UNARY_AUTO(CALC_SEL_asin,   asin,   asin,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_acos,   acos,   acos,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_atan,   atan,   atan,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_sinh,   sinh,   sinh,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_cosh,   cosh,   cosh,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_tanh,   tanh,   tanh,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_asinh,  asinh,  asinh,  CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_acosh,  acosh,  acosh,  CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_atanh,  atanh,  atanh,  CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_erf,    erf,    erf,    CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_erfc,   erfc,   erfc,   CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_tgamma, tgamma, tgamma, CALC_OMP_DEFAULT)
BATCH_UNARY_AUTO(CALC_SEL_lgamma, lgamma, lgamma, CALC_OMP_DEFAULT)
BATCH_UNARY_LIBM(logb, logb, CALC_OMP_DEFAULT)

/* ========== 角度转换（复用内联实现） ========== */
static inline double calc_deg_impl(double x) { return x * 180.0 / M_PI; }
static inline double calc_rad_impl(double x) { return x * M_PI / 180.0; }

BATCH_UNARY_LIBM(deg, calc_deg_impl, CALC_OMP_DEFAULT)
BATCH_UNARY_LIBM(rad, calc_rad_impl, CALC_OMP_DEFAULT)

/* ========== 生成批量二元函数 ========== */
BATCH_BINARY_AUTO(CALC_SEL_pow,   pow,   pow,   CALC_OMP_DEFAULT)
BATCH_BINARY_AUTO(CALC_SEL_atan2, atan2, atan2, CALC_OMP_DEFAULT)
BATCH_BINARY_AUTO(CALC_SEL_hypot, hypot, hypot, CALC_OMP_DEFAULT)
BATCH_BINARY_LIBM(copysign,  copysign,  CALC_OMP_DEFAULT)
BATCH_BINARY_LIBM(fmod,      fmod,      CALC_OMP_DEFAULT)
BATCH_BINARY_LIBM(remainder, remainder, CALC_OMP_DEFAULT)
BATCH_BINARY_LIBM(nextafter, nextafter, CALC_OMP_DEFAULT)
BATCH_BINARY_LIBM(fmax,      fmax,      CALC_OMP_DEFAULT)
BATCH_BINARY_LIBM(fmin,      fmin,      CALC_OMP_DEFAULT)
BATCH_BINARY_LIBM(fdim,      fdim,      CALC_OMP_DEFAULT)

/* ========== 标量函数生成宏 ========== */
#define CALC_SCALAR_UNARY(name, func) \
static int calc_##name(lua_State *L) { \
    lua_pushnumber(L, func(luaL_checknumber(L, 1))); \
    return 1; \
}

#define CALC_SCALAR_BINARY(name, func) \
static int calc_##name(lua_State *L) { \
    lua_pushnumber(L, func(luaL_checknumber(L, 1), luaL_checknumber(L, 2))); \
    return 1; \
}

#define CALC_SCALAR_OP(name, op) \
static int calc_##name(lua_State *L) { \
    lua_Number a = luaL_checknumber(L, 1); \
    lua_Number b = luaL_checknumber(L, 2); \
    lua_pushnumber(L, a op b); \
    return 1; \
}

/* 标量四则 */
CALC_SCALAR_OP(add, +)
CALC_SCALAR_OP(sub, -)
CALC_SCALAR_OP(mul, *)
CALC_SCALAR_OP(div, /)

/* 标量取整与绝对值 */
CALC_SCALAR_UNARY(abs, fabs)
CALC_SCALAR_UNARY(floor, floor)
CALC_SCALAR_UNARY(ceil, ceil)
CALC_SCALAR_UNARY(round, round)
CALC_SCALAR_UNARY(trunc, trunc)
CALC_SCALAR_UNARY(rint, rint)
CALC_SCALAR_UNARY(nearbyint, nearbyint)

static int calc_lrint(lua_State *L) {
    lua_pushinteger(L, (lua_Integer)lrint(luaL_checknumber(L, 1)));
    return 1;
}
static int calc_llrint(lua_State *L) {
    lua_pushinteger(L, (lua_Integer)llrint(luaL_checknumber(L, 1)));
    return 1;
}

/* 标量极值（变参） */
static int calc_min(lua_State *L) {
    int n = lua_gettop(L);
    if (n < 2) { lua_pushnil(L); return 1; }
    lua_Number min = luaL_checknumber(L, 1);
    for (int i = 2; i <= n; i++) {
        lua_Number v = luaL_checknumber(L, i);
        if (v < min) min = v;
    }
    lua_pushnumber(L, min);
    return 1;
}

static int calc_max(lua_State *L) {
    int n = lua_gettop(L);
    if (n < 2) { lua_pushnil(L); return 1; }
    lua_Number max = luaL_checknumber(L, 1);
    for (int i = 2; i <= n; i++) {
        lua_Number v = luaL_checknumber(L, i);
        if (v > max) max = v;
    }
    lua_pushnumber(L, max);
    return 1;
}

/* 标量幂指对 */
CALC_SCALAR_BINARY(pow, pow)
CALC_SCALAR_UNARY(sqrt, sqrt)
CALC_SCALAR_UNARY(cbrt, cbrt)
CALC_SCALAR_BINARY(hypot, hypot)
CALC_SCALAR_UNARY(exp, exp)
CALC_SCALAR_UNARY(exp2, exp2)
CALC_SCALAR_UNARY(expm1, expm1)
CALC_SCALAR_UNARY(log10, log10)
CALC_SCALAR_UNARY(log2, log2)
CALC_SCALAR_UNARY(log1p, log1p)
CALC_SCALAR_UNARY(logb, logb)

static int calc_log(lua_State *L) {
    lua_Number x = luaL_checknumber(L, 1);
    if (lua_gettop(L) >= 2) {
        lua_Number base = luaL_checknumber(L, 2);
        lua_pushnumber(L, log(x) / log(base));
    } else {
        lua_pushnumber(L, log(x));
    }
    return 1;
}

static int calc_ilogb(lua_State *L) {
    lua_pushinteger(L, ilogb(luaL_checknumber(L, 1)));
    return 1;
}

/* 标量三角 */
CALC_SCALAR_UNARY(sin, sin)
CALC_SCALAR_UNARY(cos, cos)
CALC_SCALAR_UNARY(tan, tan)
CALC_SCALAR_UNARY(asin, asin)
CALC_SCALAR_UNARY(acos, acos)
CALC_SCALAR_UNARY(atan, atan)
CALC_SCALAR_BINARY(atan2, atan2)

/* 标量双曲 */
CALC_SCALAR_UNARY(sinh, sinh)
CALC_SCALAR_UNARY(cosh, cosh)
CALC_SCALAR_UNARY(tanh, tanh)
CALC_SCALAR_UNARY(asinh, asinh)
CALC_SCALAR_UNARY(acosh, acosh)
CALC_SCALAR_UNARY(atanh, atanh)

/* 标量特殊函数 */
CALC_SCALAR_UNARY(erf, erf)
CALC_SCALAR_UNARY(erfc, erfc)
CALC_SCALAR_UNARY(tgamma, tgamma)
CALC_SCALAR_UNARY(lgamma, lgamma)

/* 标量浮点操作 */
CALC_SCALAR_BINARY(copysign, copysign)
CALC_SCALAR_BINARY(fmod, fmod)
CALC_SCALAR_BINARY(remainder, remainder)
CALC_SCALAR_BINARY(nextafter, nextafter)
CALC_SCALAR_BINARY(fmax, fmax)
CALC_SCALAR_BINARY(fmin, fmin)
CALC_SCALAR_BINARY(fdim, fdim)

static int calc_fma(lua_State *L) {
    lua_pushnumber(L, fma(luaL_checknumber(L, 1),
                          luaL_checknumber(L, 2),
                          luaL_checknumber(L, 3)));
    return 1;
}
static int calc_nan(lua_State *L) {
    lua_pushnumber(L, nan(luaL_optstring(L, 1, "")));
    return 1;
}
static int calc_modf(lua_State *L) {
    double i;
    double f = modf(luaL_checknumber(L, 1), &i);
    lua_pushnumber(L, i);
    lua_pushnumber(L, f);
    return 2;
}
static int calc_frexp(lua_State *L) {
    int e;
    double m = frexp(luaL_checknumber(L, 1), &e);
    lua_pushnumber(L, m);
    lua_pushinteger(L, e);
    return 2;
}
static int calc_ldexp(lua_State *L) {
    lua_pushnumber(L, ldexp(luaL_checknumber(L, 1),
                            (int)luaL_checkinteger(L, 2)));
    return 1;
}
static int calc_scalbn(lua_State *L) {
    lua_pushnumber(L, scalbn(luaL_checknumber(L, 1),
                             (int)luaL_checkinteger(L, 2)));
    return 1;
}
static int calc_remquo(lua_State *L) {
    int q;
    double r = remquo(luaL_checknumber(L, 1),
                      luaL_checknumber(L, 2), &q);
    lua_pushnumber(L, r);
    lua_pushinteger(L, q);
    return 2;
}

/* 标量分类 */
static int calc_isfinite(lua_State *L) { lua_pushboolean(L, isfinite(luaL_checknumber(L, 1))); return 1; }
static int calc_isinf(lua_State *L)    { lua_pushboolean(L, isinf(luaL_checknumber(L, 1))); return 1; }
static int calc_isnan(lua_State *L)    { lua_pushboolean(L, isnan(luaL_checknumber(L, 1))); return 1; }
static int calc_isnormal(lua_State *L) { lua_pushboolean(L, isnormal(luaL_checknumber(L, 1))); return 1; }
static int calc_signbit(lua_State *L)  { lua_pushboolean(L, signbit(luaL_checknumber(L, 1))); return 1; }

/* 常量 */
static int calc_pi(lua_State *L) { lua_pushnumber(L, M_PI); return 1; }
static int calc_e(lua_State *L)  { lua_pushnumber(L, M_E);  return 1; }

/* 随机数 */
static int calc_random(lua_State *L) {
    int n = lua_gettop(L);
    if (n == 0) {
        lua_pushnumber(L, xoshiro_double());
    } else if (n == 1) {
        lua_Integer max = luaL_checkinteger(L, 1);
        if (max < 1) return luaL_error(L, "max must be >= 1");
        lua_pushinteger(L, (lua_Integer)(xoshiro_next() % (uint64_t)max + 1));
    } else if (n == 2) {
        lua_Integer min = luaL_checkinteger(L, 1);
        lua_Integer max = luaL_checkinteger(L, 2);
        if (min > max) return luaL_error(L, "min must be <= max");
        uint64_t span = (uint64_t)max - (uint64_t)min;
        if (span == (uint64_t)-1)
            return luaL_error(L, "interval is too big");
        uint64_t range = span + 1;
        lua_pushinteger(L, (lua_Integer)(xoshiro_next() % range + (uint64_t)min));
    } else {
        return luaL_error(L, "wrong number of arguments");
    }
    return 1;
}

static int calc_seed(lua_State *L) {
    xoshiro_seed((uint64_t)time(NULL));
    return 0;
}

/* 角度转换（标量） */
static int calc_deg(lua_State *L) {
    lua_pushnumber(L, calc_deg_impl(luaL_checknumber(L, 1)));
    return 1;
}
static int calc_rad(lua_State *L) {
    lua_pushnumber(L, calc_rad_impl(luaL_checknumber(L, 1)));
    return 1;
}

/* ========== 注册表 ========== */
static const luaL_Reg calclib[] = {
    {"array",        calc_array},

    /* 批量四则 */
    {"batch_add",    calc_batch_add},
    {"batch_sub",    calc_batch_sub},
    {"batch_mul",    calc_batch_mul},
    {"batch_div",    calc_batch_div},

    /* 批量一元 */
    {"batch_abs",    calc_batch_abs},
    {"batch_floor",  calc_batch_floor},
    {"batch_ceil",   calc_batch_ceil},
    {"batch_round",  calc_batch_round},
    {"batch_trunc",  calc_batch_trunc},
    {"batch_rint",   calc_batch_rint},
    {"batch_nearbyint", calc_batch_nearbyint},
    {"batch_sqrt",   calc_batch_sqrt},
    {"batch_cbrt",   calc_batch_cbrt},
    {"batch_exp",    calc_batch_exp},
    {"batch_exp2",   calc_batch_exp2},
    {"batch_expm1",  calc_batch_expm1},
    {"batch_log",    calc_batch_log},
    {"batch_log10",  calc_batch_log10},
    {"batch_log2",   calc_batch_log2},
    {"batch_log1p",  calc_batch_log1p},
    {"batch_sin",    calc_batch_sin},
    {"batch_cos",    calc_batch_cos},
    {"batch_tan",    calc_batch_tan},
    {"batch_asin",   calc_batch_asin},
    {"batch_acos",   calc_batch_acos},
    {"batch_atan",   calc_batch_atan},
    {"batch_sinh",   calc_batch_sinh},
    {"batch_cosh",   calc_batch_cosh},
    {"batch_tanh",   calc_batch_tanh},
    {"batch_asinh",  calc_batch_asinh},
    {"batch_acosh",  calc_batch_acosh},
    {"batch_atanh",  calc_batch_atanh},
    {"batch_erf",    calc_batch_erf},
    {"batch_erfc",   calc_batch_erfc},
    {"batch_tgamma", calc_batch_tgamma},
    {"batch_lgamma", calc_batch_lgamma},
    {"batch_logb",   calc_batch_logb},
    {"batch_deg",    calc_batch_deg},
    {"batch_rad",    calc_batch_rad},

    /* 批量二元 */
    {"batch_pow",       calc_batch_pow},
    {"batch_atan2",     calc_batch_atan2},
    {"batch_hypot",     calc_batch_hypot},
    {"batch_copysign",  calc_batch_copysign},
    {"batch_fmod",      calc_batch_fmod},
    {"batch_remainder", calc_batch_remainder},
    {"batch_nextafter", calc_batch_nextafter},
    {"batch_fmax",      calc_batch_fmax},
    {"batch_fmin",      calc_batch_fmin},
    {"batch_fdim",      calc_batch_fdim},

    /* 标量四则 */
    {"add",    calc_add},
    {"sub",    calc_sub},
    {"mul",    calc_mul},
    {"div",    calc_div},

    /* 标量取整 */
    {"abs",    calc_abs},
    {"fabs",   calc_abs},
    {"floor",  calc_floor},
    {"ceil",   calc_ceil},
    {"round",  calc_round},
    {"trunc",  calc_trunc},
    {"rint",   calc_rint},
    {"nearbyint", calc_nearbyint},
    {"lrint",  calc_lrint},
    {"llrint", calc_llrint},

    /* 标量极值 */
    {"min",    calc_min},
    {"max",    calc_max},
    {"fmax",   calc_fmax},
    {"fmin",   calc_fmin},

    /* 标量幂指对 */
    {"pow",    calc_pow},
    {"sqrt",   calc_sqrt},
    {"cbrt",   calc_cbrt},
    {"hypot",  calc_hypot},
    {"exp",    calc_exp},
    {"exp2",   calc_exp2},
    {"expm1",  calc_expm1},
    {"log",    calc_log},
    {"log10",  calc_log10},
    {"log2",   calc_log2},
    {"log1p",  calc_log1p},
    {"ilogb",  calc_ilogb},
    {"logb",   calc_logb},

    /* 标量三角 */
    {"sin",    calc_sin},
    {"cos",    calc_cos},
    {"tan",    calc_tan},
    {"asin",   calc_asin},
    {"acos",   calc_acos},
    {"atan",   calc_atan},
    {"atan2",  calc_atan2},

    /* 标量双曲 */
    {"sinh",   calc_sinh},
    {"cosh",   calc_cosh},
    {"tanh",   calc_tanh},
    {"asinh",  calc_asinh},
    {"acosh",  calc_acosh},
    {"atanh",  calc_atanh},

    /* 标量特殊 */
    {"erf",    calc_erf},
    {"erfc",   calc_erfc},
    {"tgamma", calc_tgamma},
    {"lgamma", calc_lgamma},

    /* 标量浮点操作 */
    {"copysign",  calc_copysign},
    {"fmod",      calc_fmod},
    {"remainder", calc_remainder},
    {"nextafter", calc_nextafter},
    {"fma",       calc_fma},
    {"fdim",      calc_fdim},
    {"nan",       calc_nan},
    {"modf",      calc_modf},
    {"frexp",     calc_frexp},
    {"ldexp",     calc_ldexp},
    {"scalbn",    calc_scalbn},
    {"remquo",    calc_remquo},

    /* 标量分类 */
    {"isfinite",  calc_isfinite},
    {"isinf",     calc_isinf},
    {"isnan",     calc_isnan},
    {"isnormal",  calc_isnormal},
    {"signbit",   calc_signbit},

    /* 常量 */
    {"pi",     calc_pi},
    {"e",      calc_e},

    /* 随机数 */
    {"random", calc_random},
    {"seed",   calc_seed},

    /* 角度转换 */
    {"deg",    calc_deg},
    {"rad",    calc_rad},

    {NULL, NULL}
};

int luaopen_calc(lua_State *L) {
    luaL_newmetatable(L, CALC_ARRAY_META);
    lua_pushstring(L, "__index");    lua_pushcfunction(L, calc_array_index);    lua_settable(L, -3);
    lua_pushstring(L, "__newindex"); lua_pushcfunction(L, calc_array_newindex); lua_settable(L, -3);
    lua_pushstring(L, "__len");      lua_pushcfunction(L, calc_array_len);      lua_settable(L, -3);
    lua_pushstring(L, "__gc");       lua_pushcfunction(L, calc_array_gc);       lua_settable(L, -3);
    lua_pop(L, 1);

    luaL_newlib(L, calclib);
    calc_seed(L);
    return 1;
}