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

/* Keep each scalar conversion in its own HOT function. This makes the
 * generated native path independently observable and prevents one failing
 * conversion from being hidden by arithmetic in a combined probe. */
JIT_PROBE static int32_t probe_f64_to_i32(double value)
{
    return (int32_t)value;
}

JIT_PROBE static uint32_t probe_f32_to_u32(float value)
{
    return (uint32_t)value;
}

JIT_PROBE static int32_t probe_i32_to_f32(int32_t value)
{
    return (int32_t)(float)value;
}

JIT_PROBE static int32_t probe_u32_to_f32(uint32_t value)
{
    return (int32_t)(float)value;
}

JIT_PROBE static int32_t probe_f32_to_f64(float value)
{
    return (int32_t)(double)value;
}

JIT_PROBE static int32_t probe_f64_to_f32(double value)
{
    return (int32_t)(float)value;
}

JIT_HOT static int32_t float_convert(float value)
{
    return (int32_t)(value * 4.0f);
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
    int32_t cvt_f64_i32 = probe_f64_to_i32(-12.5);
    uint32_t cvt_f32_u32 = probe_f32_to_u32(6.75f);
    int32_t cvt_i32_f32 = probe_i32_to_f32(-17);
    int32_t cvt_u32_f32 = probe_u32_to_f32(19u);
    int32_t cvt_f32_f64 = probe_f32_to_f64(6.75f);
    int32_t cvt_f64_f32 = probe_f64_to_f32(-12.5);
    int32_t conversions = cvt_f64_i32 + (int32_t)cvt_f32_u32 +
                          cvt_i32_f32 + cvt_u32_f32 +
                          cvt_f32_f64 + cvt_f64_f32;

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
    const int ok_conversion_probe = conversions == -10 &&
        cvt_f64_i32 == -12 && cvt_f32_u32 == 6u &&
        cvt_i32_f32 == -17 && cvt_u32_f32 == 19 &&
        cvt_f32_f64 == 6 && cvt_f64_f32 == -12;
    const int ok_order = (a > b) && (x != y);
    const int ok = ok_math && ok_convert && ok_fops && ok_dops &&
                   ok_compare && ok_conversion_probe && ok_order;
    printf("[ESPB_DETAIL] float math=%d convert=%d fops=%d dops=%d cmp=%d cvtprobe=%d conversions=%ld expected=-10 order=%d\\n",
           ok_math, ok_convert, ok_fops, ok_dops, ok_compare,
           ok_conversion_probe, (long)conversions, ok_order);
    printf("[ESPB_CVT] f64_i32=%ld f32_u32=%lu i32_f32=%ld u32_f32=%ld f32_f64=%ld f64_f32=%ld\\n",
           (long)cvt_f64_i32, (unsigned long)cvt_f32_u32,
           (long)cvt_i32_f32, (long)cvt_u32_f32,
           (long)cvt_f32_f64, (long)cvt_f64_f32);
    printf("[ESPB_DETAIL] dops_x100=%ld,%ld,%ld,%ld\\n",
           (long)(dops[0] * 100.0), (long)(dops[1] * 100.0),
           (long)(dops[2] * 100.0), (long)(dops[3] * 100.0));
    printf("[ESPB_DETAIL] dops_flags=%d,%d,%d,%d\\n",
           ok_dabs, ok_dsqrt, ok_dmin, ok_dmax);
    printf("[ESPB_GROUP] float=%s arg=%ld\\n", ok ? "PASS" : "FAIL", (long)arg);
    (void)text;
    (void)user_data;
}
