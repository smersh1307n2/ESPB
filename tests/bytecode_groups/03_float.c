#include <stdint.h>
#include <stdio.h>

#define JIT_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#define JIT_PROBE __attribute__((annotate("espb_jit_hot"), noinline, optnone))

JIT_PROBE static float float_math(float a, float b)
{
#pragma clang fp contract(off)
    return (a * b) + (a / b) - (b - a);
}

JIT_HOT static double double_math(double a, double b)
{
    return (a + b) * (a - b) / b;
}

/* Use Clang builtins so fabs/sqrt/min/max lowering is visible in the BC. */
JIT_HOT static void float_intrinsics(float a, float b, float *out)
{
    out[0] = __builtin_fabsf(a);
    out[1] = __builtin_sqrtf(b * b);
    out[2] = __builtin_fminf(a, b);
    out[3] = __builtin_fmaxf(a, b);
}

JIT_HOT static void double_intrinsics(double a, double b, double *out)
{
    out[0] = __builtin_fabs(a);
    out[1] = __builtin_sqrt(b * b);
    out[2] = __builtin_fmin(a, b);
    out[3] = __builtin_fmax(a, b);
}

JIT_PROBE static uint32_t float_compare_probe(float a, float b)
{
    return (uint32_t)(a == b) |
           ((uint32_t)(a != b) << 1) |
           ((uint32_t)(a < b) << 2) |
           ((uint32_t)(a > b) << 3) |
           ((uint32_t)(a <= b) << 4) |
           ((uint32_t)(a >= b) << 5);
}

JIT_PROBE static uint32_t double_compare_probe(double a, double b)
{
    return (uint32_t)(a == b) |
           ((uint32_t)(a != b) << 1) |
           ((uint32_t)(a < b) << 2) |
           ((uint32_t)(a > b) << 3) |
           ((uint32_t)(a <= b) << 4) |
           ((uint32_t)(a >= b) << 5);
}

JIT_PROBE static int32_t float_conversion_probe(
    float f, double d, int32_t signed_value, uint32_t unsigned_value)
{
    int32_t from_f64 = (int32_t)d;
    uint32_t from_f32_unsigned = (uint32_t)f;
    float from_i32 = (float)signed_value;
    float from_u32 = (float)unsigned_value;
    double promoted = (double)f;
    float narrowed = (float)d;
    return from_f64 + (int32_t)from_f32_unsigned +
           (int32_t)from_i32 + (int32_t)from_u32 +
           (int32_t)promoted + (int32_t)narrowed;
}

JIT_HOT static int32_t float_convert(float value)
{
    return (int32_t)(value * 4.0f);
}

/* Float-to-wider-integer conversions (0xA7, 0xA8, 0xA9, 0xAB, 0xAD). */
JIT_PROBE static uint64_t float_widen_probe(float f, double d)
{
    uint64_t u64_from_f32 = (uint64_t)f;
    uint32_t u32_from_f64 = (uint32_t)d;
    uint64_t u64_from_f64 = (uint64_t)d;
    int64_t i64_from_f32 = (int64_t)f;
    int64_t i64_from_f64 = (int64_t)d;
    return u64_from_f32 ^ (u64_from_f64 << 8) ^
           ((uint64_t)u32_from_f64 << 20) ^
           ((uint64_t)i64_from_f32 << 32) ^
           ((uint64_t)i64_from_f64 << 48);
}

/* Integer-to-float conversions (0xAF, 0xB0, 0xB3, 0xB4, 0xB5). Inputs stay
   inside the signed range of their source width because the interpreter
   reads every integer source through V_I32/V_I64. */
JIT_PROBE static double narrow_to_float_probe(
    int32_t i, int64_t w, uint32_t u, uint64_t uw)
{
    double d_from_i32 = (double)i;
    float f_from_i64 = (float)w;
    double d_from_i64 = (double)w;
    float f_from_u64 = (float)uw;
    double d_from_u32 = (double)u;
    return d_from_i32 + (double)f_from_i64 + d_from_i64 +
           (double)f_from_u64 + d_from_u32;
}

/* optnone keeps the branch and the LLVM unreachable, which the translator
   emits as opcode 0x05 UNREACHABLE. The guard input is never passed. */
JIT_PROBE static int32_t unreachable_guard_probe(int32_t v)
{
    if (v == 2147483647) {
        __builtin_unreachable();
    }
    return v ^ 0x5a5a;
}

JIT_HOT void app_main(int32_t arg, const char *text, void *user_data)
{
    volatile float a = 3.0f;
    volatile float b = 2.0f;
    volatile double x = 5.0;
    volatile double y = 2.0;
    float f = float_math(a, b);
    double d = double_math(x, y);
    int32_t converted = float_convert(3.25f);

    float fops[4] = {0};
    double dops[4] = {0};
    float_intrinsics(-3.0f, 4.0f, fops);
    double_intrinsics(-5.0, 2.0, dops);

    uint32_t fcmp = float_compare_probe(-3.0f, 4.0f);
    uint32_t dcmp = double_compare_probe(5.0, 2.0);
    int32_t conversions = float_conversion_probe(6.75f, -12.5, -17, 19u);
    uint64_t widened = float_widen_probe(7.5f, 9.25);
    double narrowed = narrow_to_float_probe(-17, 123456789ll, 2000000000u, 1000000000ull);
    int32_t guarded = unreachable_guard_probe(12345);

    const int ok_math = (f == 8.5f) && (d == 10.5);
    const int ok_convert = (converted == 13);
    const int ok_fops = fops[0] == 3.0f && fops[1] == 4.0f &&
                        fops[2] == -3.0f && fops[3] == 4.0f;
    const int ok_dabs = dops[0] == 5.0;
    const int ok_dsqrt = dops[1] == 2.0;
    const int ok_dmin = dops[2] == -5.0;
    const int ok_dmax = dops[3] == 2.0;
    const int ok_dops = ok_dabs && ok_dsqrt && ok_dmin && ok_dmax;
    const int ok_compare = fcmp == 22u && dcmp == 42u;
    const int ok_conversion_probe = conversions == -10;
    const int ok_widen = widened == 0x0009000700900907ull;
    const int ok_narrow = narrowed == 3246913564.0;
    const int ok_guard = guarded == (12345 ^ 0x5a5a);
    const int ok_order = (a > b) && (x != y);
    const int ok = ok_math && ok_convert && ok_fops && ok_dops &&
                   ok_compare && ok_conversion_probe && ok_order &&
                   ok_widen && ok_narrow && ok_guard;
    printf("[ESPB_DETAIL] float math=%d convert=%d fops=%d dops=%d cmp=%d cvtprobe=%d order=%d\\n",
           ok_math, ok_convert, ok_fops, ok_dops, ok_compare,
           ok_conversion_probe, ok_order);
    printf("[ESPB_DETAIL] float widen=%d narrow=%d guard=%d\\n",
           ok_widen, ok_narrow, ok_guard);
    printf("[ESPB_DETAIL] dops_x100=%ld,%ld,%ld,%ld\\n",
           (long)(dops[0] * 100.0), (long)(dops[1] * 100.0),
           (long)(dops[2] * 100.0), (long)(dops[3] * 100.0));
    printf("[ESPB_DETAIL] dops_flags=%d,%d,%d,%d\\n",
           ok_dabs, ok_dsqrt, ok_dmin, ok_dmax);
    printf("[ESPB_GROUP] float=%s arg=%ld\\n", ok ? "PASS" : "FAIL", (long)arg);
    (void)text;
    (void)user_data;
}
