// native/lualib/lualib_calc.c — 完整 C99 <math.h> + Sleef SIMD 加速版本
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>

// ========== Sleef SIMD 加速 ==========
// Sleef 只提供部分标量 double 函数（Sleef_xxx_u10/u35/u15）；未提供的函数
// 必须回退到 <math.h>，否则会出现隐式声明并在加载共享库时因符号缺失而失败。
#ifdef CALC_USE_SLEEF
#include <sleef.h>

#define MATH_FUNC_UNARY(func, x)      CALC_SLEEF_U_##func(x)
#define MATH_FUNC_BINARY(func, x, y)  CALC_SLEEF_B_##func(x, y)

// 一元：Sleef 提供标量版本
#define CALC_SLEEF_U_sqrt(x)       Sleef_sqrt_u35(x)
#define CALC_SLEEF_U_cbrt(x)       Sleef_cbrt_u10(x)
#define CALC_SLEEF_U_exp(x)        Sleef_exp_u10(x)
#define CALC_SLEEF_U_exp2(x)       Sleef_exp2_u10(x)
#define CALC_SLEEF_U_expm1(x)      Sleef_expm1_u10(x)
#define CALC_SLEEF_U_log(x)        Sleef_log_u10(x)
#define CALC_SLEEF_U_log10(x)      Sleef_log10_u10(x)
#define CALC_SLEEF_U_log2(x)       Sleef_log2_u10(x)
#define CALC_SLEEF_U_log1p(x)      Sleef_log1p_u10(x)
#define CALC_SLEEF_U_sin(x)        Sleef_sin_u10(x)
#define CALC_SLEEF_U_cos(x)        Sleef_cos_u10(x)
#define CALC_SLEEF_U_tan(x)        Sleef_tan_u10(x)
#define CALC_SLEEF_U_asin(x)       Sleef_asin_u10(x)
#define CALC_SLEEF_U_acos(x)       Sleef_acos_u10(x)
#define CALC_SLEEF_U_atan(x)       Sleef_atan_u10(x)
#define CALC_SLEEF_U_sinh(x)       Sleef_sinh_u10(x)
#define CALC_SLEEF_U_cosh(x)       Sleef_cosh_u10(x)
#define CALC_SLEEF_U_tanh(x)       Sleef_tanh_u10(x)
#define CALC_SLEEF_U_asinh(x)      Sleef_asinh_u10(x)
#define CALC_SLEEF_U_acosh(x)      Sleef_acosh_u10(x)
#define CALC_SLEEF_U_atanh(x)      Sleef_atanh_u10(x)
#define CALC_SLEEF_U_erf(x)        Sleef_erf_u10(x)
#define CALC_SLEEF_U_erfc(x)       Sleef_erfc_u15(x)
#define CALC_SLEEF_U_tgamma(x)     Sleef_tgamma_u10(x)
#define CALC_SLEEF_U_lgamma(x)     Sleef_lgamma_u10(x)

// 一元：Sleef 无标量版本，回退 libm
#define CALC_SLEEF_U_fabs(x)       fabs(x)
#define CALC_SLEEF_U_floor(x)      floor(x)
#define CALC_SLEEF_U_ceil(x)       ceil(x)
#define CALC_SLEEF_U_round(x)      round(x)
#define CALC_SLEEF_U_trunc(x)      trunc(x)
#define CALC_SLEEF_U_rint(x)       rint(x)
#define CALC_SLEEF_U_nearbyint(x)  nearbyint(x)
#define CALC_SLEEF_U_logb(x)       logb(x)

// 二元：Sleef 提供标量版本
#define CALC_SLEEF_B_pow(x, y)      Sleef_pow_u10(x, y)
#define CALC_SLEEF_B_atan2(x, y)    Sleef_atan2_u10(x, y)
#define CALC_SLEEF_B_hypot(x, y)    Sleef_hypot_u35(x, y)

// 二元：Sleef 无标量版本，回退 libm
#define CALC_SLEEF_B_copysign(x, y) copysign(x, y)
#define CALC_SLEEF_B_fmod(x, y)     fmod(x, y)
#define CALC_SLEEF_B_remainder(x, y) remainder(x, y)
#define CALC_SLEEF_B_nextafter(x, y) nextafter(x, y)
#define CALC_SLEEF_B_fmax(x, y)     fmax(x, y)
#define CALC_SLEEF_B_fmin(x, y)     fmin(x, y)
#define CALC_SLEEF_B_fdim(x, y)     fdim(x, y)
#else
#define MATH_FUNC_UNARY(func, x)   func(x)
#define MATH_FUNC_BINARY(func, x, y) func(x, y)
#endif

// 强制走 libm（不经过 Sleef 标量映射）：用于按函数关闭向量化时让编译器生成
// 硬件指令（如 fsqrt）或调用更快的一元/二元 libm 实现。
#define CALC_LIBM_U(func, x)       func(x)
#define CALC_LIBM_B(func, x, y)    func(x, y)

// ========== OpenMP 批量并行加速 ==========
#if defined(CALC_USE_OPENMP)
  #include <omp.h>
  // 小数组的并行调度开销可能超过收益，故仅在元素数 >= 4096 时启用多线程。
  // 展开为 _Pragma，可直接置于各批量函数的 for 循环之前。
  #define CALC_OMP_PARALLEL_FOR _Pragma("omp parallel for schedule(static) if(n >= 4096)")
#else
  #define CALC_OMP_PARALLEL_FOR
#endif

/* ========== 可移植常量 ========== */
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_E
#define M_E  2.71828182845904523536
#endif

/* ========== 手工 SIMD 特性检测（四则运算 + Sleef 向量后端） ========== */
#if defined(__aarch64__)
  #include <arm_neon.h>
  #define CALC_SIMD_NEON 1
#elif defined(__AVX__)
  #include <immintrin.h>
  #define CALC_SIMD_AVX 1
#elif defined(__SSE2__)
  #include <emmintrin.h>
  #define CALC_SIMD_SSE2 1
#endif

/* ========== Sleef 向量 API ==========
 * x86_64：Sleef d4 AVX2 向量函数，一次处理 4 个 double；
 * AArch64：Sleef d2 AdvSIMD（NEON）向量函数，一次处理 2 个 double。
 * 两条路径统一为 calc_vec + CALC_VEC_* + CALC_SLEEF_V_*，批量宏无需分支。 */
#if defined(CALC_USE_SLEEF) && defined(CALC_SIMD_AVX)
  #define CALC_SLEEF_VECTOR 1
  #define CALC_SLEEF_WIDTH 4
  typedef __m256d calc_vec;
  #define CALC_VEC_LOAD(p)      _mm256_loadu_pd(p)
  #define CALC_VEC_STORE(p, v)  _mm256_storeu_pd((p), (v))

  #define CALC_SLEEF_V_fabs(x)     _mm256_andnot_pd(_mm256_set1_pd(-0.0), (x))
  #define CALC_SLEEF_V_sqrt(x)     _mm256_sqrt_pd(x)   /* 硬件 sqrtpd，比 Sleef u35 更快且更精确 */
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
  #define CALC_SLEEF_WIDTH 2
  typedef float64x2_t calc_vec;
  #define CALC_VEC_LOAD(p)      vld1q_f64(p)
  #define CALC_VEC_STORE(p, v)  vst1q_f64((p), (v))

  #define CALC_SLEEF_V_fabs(x)     vabsq_f64(x)
  #define CALC_SLEEF_V_sqrt(x)     vsqrtq_f64(x)   /* 硬件 fsqrt，精度优于 Sleef u35 */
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

/* ========== 函数级向量化开关（1 = Sleef 向量，0 = libm + OMP） ==========
 * ARM64 依据（Termux/AArch64, N=1e6, OMP_NUM_THREADS=4, 预热后 7 次 best）：
 *   sin : Sleef d2 0.0137s，快于 libm+OMP 0.0185s          → 1
 *   sqrt: Sleef d2 0.0071s，慢于硬件 fsqrt+OMP 0.0035s     → 0
 *   pow : Sleef d2 0.0424s，慢于 libm+OMP 0.0174s（d2 分支多）→ 0
 *   exp : Sleef+OMP 0.0168s，慢于 libm+OMP 0.0109s（OMP 主导）→ 0
 *   exp2/expm1 与 exp 同族，按同样结论关闭
 *   log 系列未单独实测，保留 Sleef d2（多项式结构对 2 宽友好）
 * x86 AVX2 为 4 宽，现有 Sleef 选择均无负优化实测，全部保持 1。
 * 未启用 Sleef 时全部为 0，批量函数统一走 libm + OMP。 */

/* ========== 函数级 OpenMP 开关（1 = 按元素并行，0 = 强制单线程） ==========
 * ARM64 的 Sleef d2 三角函数非常便宜，线程调度/内存带宽争用会盖过并行收益：
 * Termux/AArch64, N=1e6, OMP_NUM_THREADS=4 实测 sin 单线程 0.0137s、4 线程 0.0216s，
 * 因此 sin/cos/tan 在 ARM64 上默认单线程（仍是 Sleef d2 向量化）。
 * 其余函数并行收益明确（add 0.0238→0.0046，pow 0.0689→0.0174），保持并行。
 * 若某设备上并行确实更快，把对应宏改回 1 即可。 */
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
    /* ARM64：sqrt 用硬件 fsqrt，pow/exp 系向量化负优化，改走 libm + OMP */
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
    /* 三角函数：Sleef d2 已足够快，4 线程实测反而更慢，关闭 OMP */
    #undef CALC_OMP_SEL_sin
    #define CALC_OMP_SEL_sin 0
    #undef CALC_OMP_SEL_cos
    #define CALC_OMP_SEL_cos 0
    #undef CALC_OMP_SEL_tan
    #define CALC_OMP_SEL_tan 0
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

/* ========== 高质量伪随机数生成器：xoshiro256** ========== */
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

/* ========== Calc.Array 柔性数组定义 ========== */
#define CALC_ARRAY_META "Calc.Array"

typedef struct {
    int len;
    double data[];   // C99 flexible array member
} CalcArray;

#define CALC_ARRAY_SIZE(n) (sizeof(CalcArray) + (n) * sizeof(double))

// ---------- 构造与元方法 ----------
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

static int calc_array_index(lua_State *L) {
    CalcArray *arr = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    int idx = (int)luaL_checkinteger(L, 2);
    if (idx < 1 || idx > arr->len) return luaL_error(L, "index out of range");
    lua_pushnumber(L, arr->data[idx - 1]);
    return 1;
}

static int calc_array_newindex(lua_State *L) {
    CalcArray *arr = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    int idx = (int)luaL_checkinteger(L, 2);
    if (idx < 1 || idx > arr->len) return luaL_error(L, "index out of range");
    arr->data[idx - 1] = luaL_checknumber(L, 3);
    return 0;
}

static int calc_array_len(lua_State *L) {
    CalcArray *arr = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    lua_pushinteger(L, arr->len);
    return 1;
}

static int calc_array_gc(lua_State *L) {
    (void)L;   // 柔性数组自动回收
    return 0;
}

/* ========== 手工 SIMD 批量运算（加减乘除） ========== */
#define PREPARE_BATCH_RESULT(A, B) \
    if ((A)->len != (B)->len) return luaL_error(L, "size mismatch"); \
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE((A)->len), 0); \
    c->len = (A)->len; \
    luaL_getmetatable(L, CALC_ARRAY_META); \
    lua_setmetatable(L, -2); \
    double* __restrict dc = c->data; \
    double* __restrict da = (A)->data; \
    double* __restrict db = (B)->data; \
    int n = (A)->len

static int calc_batch_add(lua_State *L) {
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    CalcArray *b = (CalcArray*)luaL_checkudata(L, 2, CALC_ARRAY_META);
    PREPARE_BATCH_RESULT(a, b);
    #if CALC_SIMD_AVX
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i += 4) {
            if (i + 3 < n) {
                __m256d va = _mm256_loadu_pd(da + i);
                __m256d vb = _mm256_loadu_pd(db + i);
                _mm256_storeu_pd(dc + i, _mm256_add_pd(va, vb));
            } else {
                for (int j = i; j < n; j++) dc[j] = da[j] + db[j];
            }
        }
    #elif CALC_SIMD_NEON
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i += 2) {
            if (i + 1 < n) {
                float64x2_t va = vld1q_f64(da + i);
                float64x2_t vb = vld1q_f64(db + i);
                vst1q_f64(dc + i, vaddq_f64(va, vb));
            } else {
                for (int j = i; j < n; j++) dc[j] = da[j] + db[j];
            }
        }
    #elif CALC_SIMD_SSE2
    #else
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i++) dc[i] = da[i] + db[i];
    #endif
    return 1;
}

static int calc_batch_sub(lua_State *L) {
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    CalcArray *b = (CalcArray*)luaL_checkudata(L, 2, CALC_ARRAY_META);
    PREPARE_BATCH_RESULT(a, b);
    #if CALC_SIMD_AVX
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i += 4) {
            if (i + 3 < n) {
                __m256d va = _mm256_loadu_pd(da + i);
                __m256d vb = _mm256_loadu_pd(db + i);
                _mm256_storeu_pd(dc + i, _mm256_sub_pd(va, vb));
            } else {
                for (int j = i; j < n; j++) dc[j] = da[j] - db[j];
            }
        }
    #elif CALC_SIMD_NEON
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i += 2) {
            if (i + 1 < n) {
                float64x2_t va = vld1q_f64(da + i);
                float64x2_t vb = vld1q_f64(db + i);
                vst1q_f64(dc + i, vsubq_f64(va, vb));
            } else {
                for (int j = i; j < n; j++) dc[j] = da[j] - db[j];
            }
        }
    #elif CALC_SIMD_SSE2
    #else
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i++) dc[i] = da[i] - db[i];
    #endif
    return 1;
}

static int calc_batch_mul(lua_State *L) {
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    CalcArray *b = (CalcArray*)luaL_checkudata(L, 2, CALC_ARRAY_META);
    PREPARE_BATCH_RESULT(a, b);
    #if CALC_SIMD_AVX
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i += 4) {
            if (i + 3 < n) {
                __m256d va = _mm256_loadu_pd(da + i);
                __m256d vb = _mm256_loadu_pd(db + i);
                _mm256_storeu_pd(dc + i, _mm256_mul_pd(va, vb));
            } else {
                for (int j = i; j < n; j++) dc[j] = da[j] * db[j];
            }
        }
    #elif CALC_SIMD_NEON
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i += 2) {
            if (i + 1 < n) {
                float64x2_t va = vld1q_f64(da + i);
                float64x2_t vb = vld1q_f64(db + i);
                vst1q_f64(dc + i, vmulq_f64(va, vb));
            } else {
                for (int j = i; j < n; j++) dc[j] = da[j] * db[j];
            }
        }
    #elif CALC_SIMD_SSE2
    #else
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i++) dc[i] = da[i] * db[i];
    #endif
    return 1;
}

static int calc_batch_div(lua_State *L) {
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    CalcArray *b = (CalcArray*)luaL_checkudata(L, 2, CALC_ARRAY_META);
    PREPARE_BATCH_RESULT(a, b);
    #if CALC_SIMD_AVX
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i += 4) {
            if (i + 3 < n) {
                __m256d va = _mm256_loadu_pd(da + i);
                __m256d vb = _mm256_loadu_pd(db + i);
                _mm256_storeu_pd(dc + i, _mm256_div_pd(va, vb));
            } else {
                for (int j = i; j < n; j++) dc[j] = da[j] / db[j];
            }
        }
    #elif CALC_SIMD_NEON
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i += 2) {
            if (i + 1 < n) {
                float64x2_t va = vld1q_f64(da + i);
                float64x2_t vb = vld1q_f64(db + i);
                vst1q_f64(dc + i, vdivq_f64(va, vb));
            } else {
                for (int j = i; j < n; j++) dc[j] = da[j] / db[j];
            }
        }
    #elif CALC_SIMD_SSE2
    #else
        CALC_OMP_PARALLEL_FOR
        for (int i = 0; i < n; i++) dc[i] = da[i] / db[i];
    #endif
    return 1;
}

/* ========== 批量一元/二元函数（标量实现，可注入函数映射） ========== */
#define BATCH_UNARY_WITH(name, func, FMACRO) \
static int calc_batch_##name(lua_State *L) { \
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META); \
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(a->len), 0); \
    c->len = a->len; \
    luaL_getmetatable(L, CALC_ARRAY_META); \
    lua_setmetatable(L, -2); \
    double* __restrict da = a->data; \
    double* __restrict dc = c->data; \
    int n = a->len; \
    CALC_OMP_PARALLEL_FOR \
    for (int i = 0; i < n; i++) { \
        dc[i] = FMACRO(func, da[i]); \
    } \
    return 1; \
}

/* 无向量能力时仍走 Sleef 标量映射（Sleef 关闭则为 libm） */
#define BATCH_UNARY(name, func)      BATCH_UNARY_WITH(name, func, MATH_FUNC_UNARY)
/* 按函数关闭向量化时强制 libm（如 sqrt 生成 fsqrt） */
#define BATCH_UNARY_LIBM(name, func) BATCH_UNARY_WITH(name, func, CALC_LIBM_U)

/* 函数级关闭 OpenMP 的版本：去掉 pragma，其余与 BATCH_UNARY_WITH 相同 */
#define BATCH_UNARY_NOPAR_WITH(name, func, FMACRO) \
static int calc_batch_##name(lua_State *L) { \
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META); \
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(a->len), 0); \
    c->len = a->len; \
    luaL_getmetatable(L, CALC_ARRAY_META); \
    lua_setmetatable(L, -2); \
    double* __restrict da = a->data; \
    double* __restrict dc = c->data; \
    int n = a->len; \
    for (int i = 0; i < n; i++) { \
        dc[i] = FMACRO(func, da[i]); \
    } \
    return 1; \
}
#define BATCH_UNARY_NOPAR(name, func)      BATCH_UNARY_NOPAR_WITH(name, func, MATH_FUNC_UNARY)
#define BATCH_UNARY_LIBM_NOPAR(name, func) BATCH_UNARY_NOPAR_WITH(name, func, CALC_LIBM_U)

/* ========== Sleef 标量映射的批量二元函数 ========== */
#define BATCH_BINARY_WITH(name, func, FMACRO) \
static int calc_batch_##name(lua_State *L) { \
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
    int n = a->len; \
    CALC_OMP_PARALLEL_FOR \
    for (int i = 0; i < n; i++) { \
        dc[i] = FMACRO(func, da[i], db[i]); \
    } \
    return 1; \
}

#define BATCH_BINARY(name, func)      BATCH_BINARY_WITH(name, func, MATH_FUNC_BINARY)
#define BATCH_BINARY_LIBM(name, func) BATCH_BINARY_WITH(name, func, CALC_LIBM_B)

/* ========== Sleef 向量批量函数（AVX2 4 宽 / NEON 2 宽，尾部标量回退） ========== */
#if CALC_SLEEF_VECTOR
#define BATCH_UNARY_VEC(name, func) \
static int calc_batch_##name(lua_State *L) { \
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META); \
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(a->len), 0); \
    c->len = a->len; \
    luaL_getmetatable(L, CALC_ARRAY_META); \
    lua_setmetatable(L, -2); \
    double* __restrict da = a->data; \
    double* __restrict dc = c->data; \
    int n = a->len; \
    CALC_OMP_PARALLEL_FOR \
    for (int i = 0; i < n; i += CALC_SLEEF_WIDTH) { \
        if (i + CALC_SLEEF_WIDTH - 1 < n) { \
            calc_vec v = CALC_VEC_LOAD(da + i); \
            CALC_VEC_STORE(dc + i, CALC_SLEEF_V_##func(v)); \
        } else { \
            for (int j = i; j < n; j++) dc[j] = MATH_FUNC_UNARY(func, da[j]); \
        } \
    } \
    return 1; \
}

#define BATCH_UNARY_VEC_NOPAR(name, func) \
static int calc_batch_##name(lua_State *L) { \
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META); \
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(a->len), 0); \
    c->len = a->len; \
    luaL_getmetatable(L, CALC_ARRAY_META); \
    lua_setmetatable(L, -2); \
    double* __restrict da = a->data; \
    double* __restrict dc = c->data; \
    int n = a->len; \
    for (int i = 0; i < n; i += CALC_SLEEF_WIDTH) { \
        if (i + CALC_SLEEF_WIDTH - 1 < n) { \
            calc_vec v = CALC_VEC_LOAD(da + i); \
            CALC_VEC_STORE(dc + i, CALC_SLEEF_V_##func(v)); \
        } else { \
            for (int j = i; j < n; j++) dc[j] = MATH_FUNC_UNARY(func, da[j]); \
        } \
    } \
    return 1; \
}

#define BATCH_BINARY_VEC(name, func) \
static int calc_batch_##name(lua_State *L) { \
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
    int n = a->len; \
    CALC_OMP_PARALLEL_FOR \
    for (int i = 0; i < n; i += CALC_SLEEF_WIDTH) { \
        if (i + CALC_SLEEF_WIDTH - 1 < n) { \
            calc_vec x = CALC_VEC_LOAD(da + i); \
            calc_vec y = CALC_VEC_LOAD(db + i); \
            CALC_VEC_STORE(dc + i, CALC_SLEEF_VB_##func(x, y)); \
        } else { \
            for (int j = i; j < n; j++) dc[j] = MATH_FUNC_BINARY(func, da[j], db[j]); \
        } \
    } \
    return 1; \
}
#else
#define BATCH_UNARY_VEC(name, func)  BATCH_UNARY(name, func)
#define BATCH_UNARY_VEC_NOPAR(name, func) BATCH_UNARY_NOPAR(name, func)
#define BATCH_BINARY_VEC(name, func) BATCH_BINARY(name, func)
#endif

/* 按 CALC_SEL_<func> 在“Sleef 向量”与“libm + OMP”之间选择实现 */
#define CALC_CAT_(a, b) a##b
#define CALC_CAT(a, b)  CALC_CAT_(a, b)
#define CALC_UNARY_IMPL_1  BATCH_UNARY_VEC
#define CALC_UNARY_IMPL_0  BATCH_UNARY_LIBM
#define CALC_BINARY_IMPL_1 BATCH_BINARY_VEC
#define CALC_BINARY_IMPL_0 BATCH_BINARY_LIBM
#define BATCH_UNARY_AUTO(sel, name, func)  CALC_CAT(CALC_UNARY_IMPL_, sel)(name, func)
#define BATCH_BINARY_AUTO(sel, name, func) CALC_CAT(CALC_BINARY_IMPL_, sel)(name, func)

/* 同时受“向量开关”和“OMP 开关”控制的一元函数（OMP=0 时用单线程变体） */
#define CALC_UNARY_NP_1 BATCH_UNARY_VEC_NOPAR
#define CALC_UNARY_NP_0 BATCH_UNARY_LIBM_NOPAR
#define CALC_UNARY_OMP_1(sel, name, func) BATCH_UNARY_AUTO(sel, name, func)
#define CALC_UNARY_OMP_0(sel, name, func) CALC_CAT(CALC_UNARY_NP_, sel)(name, func)
#define BATCH_UNARY_AUTO_OMP(osel, sel, name, func) \
    CALC_CAT(CALC_UNARY_OMP_, osel)(sel, name, func)

/* ========== 辅助内联函数（用于无标准库函数的情形） ========== */
static inline double calc_deg_impl(double x) { return x * 180.0 / M_PI; }
static inline double calc_rad_impl(double x) { return x * M_PI / 180.0; }

/* ========== 生成全部一元批量函数 ========== */
BATCH_UNARY_AUTO(CALC_SEL_abs, abs, fabs)
BATCH_UNARY(floor,  floor)
BATCH_UNARY(ceil,   ceil)
BATCH_UNARY(round,  round)
BATCH_UNARY(trunc,  trunc)
BATCH_UNARY(rint,   rint)
BATCH_UNARY(nearbyint, nearbyint)
BATCH_UNARY_AUTO(CALC_SEL_sqrt,   sqrt,   sqrt)
BATCH_UNARY_AUTO(CALC_SEL_cbrt,   cbrt,   cbrt)
BATCH_UNARY_AUTO(CALC_SEL_exp,    exp,    exp)
BATCH_UNARY_AUTO(CALC_SEL_exp2,   exp2,   exp2)
BATCH_UNARY_AUTO(CALC_SEL_expm1,  expm1,  expm1)
BATCH_UNARY_AUTO(CALC_SEL_log,    log,    log)
BATCH_UNARY_AUTO(CALC_SEL_log10,  log10,  log10)
BATCH_UNARY_AUTO(CALC_SEL_log2,   log2,   log2)
BATCH_UNARY_AUTO(CALC_SEL_log1p,  log1p,  log1p)
BATCH_UNARY_AUTO_OMP(CALC_OMP_SEL_sin, CALC_SEL_sin, sin, sin)
BATCH_UNARY_AUTO_OMP(CALC_OMP_SEL_cos, CALC_SEL_cos, cos, cos)
BATCH_UNARY_AUTO_OMP(CALC_OMP_SEL_tan, CALC_SEL_tan, tan, tan)
BATCH_UNARY_AUTO(CALC_SEL_asin,   asin,   asin)
BATCH_UNARY_AUTO(CALC_SEL_acos,   acos,   acos)
BATCH_UNARY_AUTO(CALC_SEL_atan,   atan,   atan)
BATCH_UNARY_AUTO(CALC_SEL_sinh,   sinh,   sinh)
BATCH_UNARY_AUTO(CALC_SEL_cosh,   cosh,   cosh)
BATCH_UNARY_AUTO(CALC_SEL_tanh,   tanh,   tanh)
BATCH_UNARY_AUTO(CALC_SEL_asinh,  asinh,  asinh)
BATCH_UNARY_AUTO(CALC_SEL_acosh,  acosh,  acosh)
BATCH_UNARY_AUTO(CALC_SEL_atanh,  atanh,  atanh)
BATCH_UNARY_AUTO(CALC_SEL_erf,    erf,    erf)
BATCH_UNARY_AUTO(CALC_SEL_erfc,   erfc,   erfc)
BATCH_UNARY_AUTO(CALC_SEL_tgamma, tgamma, tgamma)
BATCH_UNARY_AUTO(CALC_SEL_lgamma, lgamma, lgamma)
BATCH_UNARY(logb,   logb)

/* ========== 角度转换（不使用 Sleef，保留内联） ========== */
static int calc_batch_deg(lua_State *L) {
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(a->len), 0);
    c->len = a->len;
    luaL_getmetatable(L, CALC_ARRAY_META);
    lua_setmetatable(L, -2);
    double* __restrict da = a->data;
    double* __restrict dc = c->data;
    int n = a->len;
    CALC_OMP_PARALLEL_FOR
    for (int i = 0; i < n; i++) {
        dc[i] = da[i] * 180.0 / M_PI;
    }
    return 1;
}

static int calc_batch_rad(lua_State *L) {
    CalcArray *a = (CalcArray*)luaL_checkudata(L, 1, CALC_ARRAY_META);
    CalcArray *c = (CalcArray*)lua_newuserdatauv(L, CALC_ARRAY_SIZE(a->len), 0);
    c->len = a->len;
    luaL_getmetatable(L, CALC_ARRAY_META);
    lua_setmetatable(L, -2);
    double* __restrict da = a->data;
    double* __restrict dc = c->data;
    int n = a->len;
    CALC_OMP_PARALLEL_FOR
    for (int i = 0; i < n; i++) {
        dc[i] = da[i] * M_PI / 180.0;
    }
    return 1;
}

/* ========== 生成全部二元批量函数（不含四则） ========== */
BATCH_BINARY_AUTO(CALC_SEL_pow,   pow,   pow)
BATCH_BINARY_AUTO(CALC_SEL_atan2, atan2, atan2)
BATCH_BINARY_AUTO(CALC_SEL_hypot, hypot, hypot)
BATCH_BINARY(copysign,  copysign)
BATCH_BINARY(fmod,      fmod)
BATCH_BINARY(remainder, remainder)
BATCH_BINARY(nextafter, nextafter)
BATCH_BINARY(fmax,      fmax)
BATCH_BINARY(fmin,      fmin)
BATCH_BINARY(fdim,      fdim)

/* ========== 标量四则运算（保留原接口） ========== */
#define CALC_OP(name, op) \
static int calc_##name(lua_State *L) { \
    lua_Number a = luaL_checknumber(L, 1); \
    lua_Number b = luaL_checknumber(L, 2); \
    lua_pushnumber(L, a op b); \
    return 1; \
}

CALC_OP(add, +)
CALC_OP(sub, -)
CALC_OP(mul, *)
CALC_OP(div, /)

/* ========== 取整与绝对值（标量） ========== */
static int calc_abs(lua_State *L)   { lua_pushnumber(L, fabs(luaL_checknumber(L, 1))); return 1; }
static int calc_floor(lua_State *L) { lua_pushnumber(L, floor(luaL_checknumber(L, 1))); return 1; }
static int calc_ceil(lua_State *L)  { lua_pushnumber(L, ceil(luaL_checknumber(L, 1))); return 1; }
static int calc_round(lua_State *L) { lua_pushnumber(L, round(luaL_checknumber(L, 1))); return 1; }
static int calc_trunc(lua_State *L) { lua_pushnumber(L, trunc(luaL_checknumber(L, 1))); return 1; }
static int calc_rint(lua_State *L)  { lua_pushnumber(L, rint(luaL_checknumber(L, 1))); return 1; }
static int calc_nearbyint(lua_State *L) { lua_pushnumber(L, nearbyint(luaL_checknumber(L, 1))); return 1; }
static int calc_lrint(lua_State *L) { lua_pushinteger(L, (lua_Integer)lrint(luaL_checknumber(L, 1))); return 1; }
static int calc_llrint(lua_State *L) { lua_pushinteger(L, (lua_Integer)llrint(luaL_checknumber(L, 1))); return 1; }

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

/* ========== 幂、指数、对数（标量） ========== */
static int calc_pow(lua_State *L)   { lua_pushnumber(L, pow(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_sqrt(lua_State *L)  { lua_pushnumber(L, sqrt(luaL_checknumber(L,1))); return 1; }
static int calc_cbrt(lua_State *L)  { lua_pushnumber(L, cbrt(luaL_checknumber(L,1))); return 1; }
static int calc_hypot(lua_State *L) { lua_pushnumber(L, hypot(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_exp(lua_State *L)   { lua_pushnumber(L, exp(luaL_checknumber(L,1))); return 1; }
static int calc_exp2(lua_State *L)  { lua_pushnumber(L, exp2(luaL_checknumber(L,1))); return 1; }
static int calc_expm1(lua_State *L) { lua_pushnumber(L, expm1(luaL_checknumber(L,1))); return 1; }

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
static int calc_log10(lua_State *L) { lua_pushnumber(L, log10(luaL_checknumber(L,1))); return 1; }
static int calc_log2(lua_State *L)  { lua_pushnumber(L, log2(luaL_checknumber(L,1))); return 1; }
static int calc_log1p(lua_State *L) { lua_pushnumber(L, log1p(luaL_checknumber(L,1))); return 1; }
static int calc_ilogb(lua_State *L) { lua_pushinteger(L, ilogb(luaL_checknumber(L, 1))); return 1; }
static int calc_logb(lua_State *L)  { lua_pushnumber(L, logb(luaL_checknumber(L,1))); return 1; }

/* ========== 三角函数（标量） ========== */
static int calc_sin(lua_State *L)  { lua_pushnumber(L, sin(luaL_checknumber(L,1))); return 1; }
static int calc_cos(lua_State *L)  { lua_pushnumber(L, cos(luaL_checknumber(L,1))); return 1; }
static int calc_tan(lua_State *L)  { lua_pushnumber(L, tan(luaL_checknumber(L,1))); return 1; }
static int calc_asin(lua_State *L) { lua_pushnumber(L, asin(luaL_checknumber(L,1))); return 1; }
static int calc_acos(lua_State *L) { lua_pushnumber(L, acos(luaL_checknumber(L,1))); return 1; }
static int calc_atan(lua_State *L) { lua_pushnumber(L, atan(luaL_checknumber(L,1))); return 1; }
static int calc_atan2(lua_State *L) { lua_pushnumber(L, atan2(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }

/* ========== 双曲函数（标量） ========== */
static int calc_sinh(lua_State *L)  { lua_pushnumber(L, sinh(luaL_checknumber(L,1))); return 1; }
static int calc_cosh(lua_State *L)  { lua_pushnumber(L, cosh(luaL_checknumber(L,1))); return 1; }
static int calc_tanh(lua_State *L)  { lua_pushnumber(L, tanh(luaL_checknumber(L,1))); return 1; }
static int calc_asinh(lua_State *L) { lua_pushnumber(L, asinh(luaL_checknumber(L,1))); return 1; }
static int calc_acosh(lua_State *L) { lua_pushnumber(L, acosh(luaL_checknumber(L,1))); return 1; }
static int calc_atanh(lua_State *L) { lua_pushnumber(L, atanh(luaL_checknumber(L,1))); return 1; }

/* ========== 特殊函数（标量） ========== */
static int calc_erf(lua_State *L)    { lua_pushnumber(L, erf(luaL_checknumber(L,1))); return 1; }
static int calc_erfc(lua_State *L)   { lua_pushnumber(L, erfc(luaL_checknumber(L,1))); return 1; }
static int calc_tgamma(lua_State *L) { lua_pushnumber(L, tgamma(luaL_checknumber(L,1))); return 1; }
static int calc_lgamma(lua_State *L) { lua_pushnumber(L, lgamma(luaL_checknumber(L,1))); return 1; }

/* ========== 浮点操作（标量） ========== */
static int calc_copysign(lua_State *L)   { lua_pushnumber(L, copysign(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_fmod(lua_State *L)       { lua_pushnumber(L, fmod(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_remainder(lua_State *L)  { lua_pushnumber(L, remainder(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_nextafter(lua_State *L)  { lua_pushnumber(L, nextafter(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_fma(lua_State *L)        { lua_pushnumber(L, fma(luaL_checknumber(L,1), luaL_checknumber(L,2), luaL_checknumber(L,3))); return 1; }
static int calc_fmax(lua_State *L)       { lua_pushnumber(L, fmax(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_fmin(lua_State *L)       { lua_pushnumber(L, fmin(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_fdim(lua_State *L)       { lua_pushnumber(L, fdim(luaL_checknumber(L,1), luaL_checknumber(L,2))); return 1; }
static int calc_nan(lua_State *L)        { lua_pushnumber(L, nan(luaL_optstring(L, 1, ""))); return 1; }
static int calc_modf(lua_State *L)       { double i; double f = modf(luaL_checknumber(L,1), &i); lua_pushnumber(L,i); lua_pushnumber(L,f); return 2; }
static int calc_frexp(lua_State *L)      { int e; double m = frexp(luaL_checknumber(L,1), &e); lua_pushnumber(L,m); lua_pushinteger(L,e); return 2; }
static int calc_ldexp(lua_State *L)      { lua_pushnumber(L, ldexp(luaL_checknumber(L,1), (int)luaL_checkinteger(L,2))); return 1; }
static int calc_scalbn(lua_State *L)     { lua_pushnumber(L, scalbn(luaL_checknumber(L,1), (int)luaL_checkinteger(L,2))); return 1; }
static int calc_remquo(lua_State *L)     { int q; double r = remquo(luaL_checknumber(L,1), luaL_checknumber(L,2), &q); lua_pushnumber(L,r); lua_pushinteger(L,q); return 2; }

/* ========== 分类函数（标量，返回 boolean） ========== */
static int calc_isfinite(lua_State *L)  { lua_pushboolean(L, isfinite(luaL_checknumber(L,1))); return 1; }
static int calc_isinf(lua_State *L)     { lua_pushboolean(L, isinf(luaL_checknumber(L,1))); return 1; }
static int calc_isnan(lua_State *L)     { lua_pushboolean(L, isnan(luaL_checknumber(L,1))); return 1; }
static int calc_isnormal(lua_State *L)  { lua_pushboolean(L, isnormal(luaL_checknumber(L,1))); return 1; }
static int calc_signbit(lua_State *L)   { lua_pushboolean(L, signbit(luaL_checknumber(L,1))); return 1; }

/* ========== 常量 ========== */
static int calc_pi(lua_State *L) { lua_pushnumber(L, M_PI); return 1; }
static int calc_e(lua_State *L)  { lua_pushnumber(L, M_E);  return 1; }

/* ========== 随机数 ========== */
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
        /* span = max - min in unsigned arithmetic so it cannot overflow */
        uint64_t span = (uint64_t)max - (uint64_t)min;
        /* span + 1 would wrap to 0, i.e. a range of 2^64 values */
        if (span == (uint64_t)-1)
            return luaL_error(L, "interval is too big");
        uint64_t range = span + 1;  /* >= 1 */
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

/* ========== 角度转换（标量） ========== */
static int calc_deg(lua_State *L) { lua_pushnumber(L, luaL_checknumber(L,1) * 180.0 / M_PI); return 1; }
static int calc_rad(lua_State *L) { lua_pushnumber(L, luaL_checknumber(L,1) * M_PI / 180.0); return 1; }

/* ========== 注册表（完整，含所有批量函数） ========== */
static const luaL_Reg calclib[] = {
    // 数组构造
    {"array",        calc_array},

    // 手工 SIMD 批量四则
    {"batch_add",    calc_batch_add},
    {"batch_sub",    calc_batch_sub},
    {"batch_mul",    calc_batch_mul},
    {"batch_div",    calc_batch_div},

    // Sleef SIMD 一元批量函数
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

    // Sleef SIMD 二元批量函数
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

    // 标量四则
    {"add",    calc_add},
    {"sub",    calc_sub},
    {"mul",    calc_mul},
    {"div",    calc_div},

    // 标量取整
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

    // 标量极值
    {"min",    calc_min},
    {"max",    calc_max},
    {"fmax",   calc_fmax},
    {"fmin",   calc_fmin},

    // 标量幂指对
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

    // 标量三角
    {"sin",    calc_sin},
    {"cos",    calc_cos},
    {"tan",    calc_tan},
    {"asin",   calc_asin},
    {"acos",   calc_acos},
    {"atan",   calc_atan},
    {"atan2",  calc_atan2},

    // 标量双曲
    {"sinh",   calc_sinh},
    {"cosh",   calc_cosh},
    {"tanh",   calc_tanh},
    {"asinh",  calc_asinh},
    {"acosh",  calc_acosh},
    {"atanh",  calc_atanh},

    // 标量特殊
    {"erf",    calc_erf},
    {"erfc",   calc_erfc},
    {"tgamma", calc_tgamma},
    {"lgamma", calc_lgamma},

    // 标量浮点操作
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

    // 标量分类
    {"isfinite",  calc_isfinite},
    {"isinf",     calc_isinf},
    {"isnan",     calc_isnan},
    {"isnormal",  calc_isnormal},
    {"signbit",   calc_signbit},

    // 常量
    {"pi",     calc_pi},
    {"e",      calc_e},

    // 随机数
    {"random", calc_random},
    {"seed",   calc_seed},

    // 角度转换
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
    calc_seed(L);   // 初始化随机种子
    return 1;
}