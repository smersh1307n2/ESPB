#include <stdint.h>
#include <stdio.h>

#define JIT_HOT __attribute__((annotate("espb_jit_hot"), noinline))
#define JIT_PROBE __attribute__((annotate("espb_jit_hot"), noinline, optnone))

/* Register-form I64 arithmetic and logical operations. */
JIT_PROBE static uint64_t integer64_register_probe(
    int64_t a, int64_t b, uint64_t u, uint64_t v)
{
    int64_t add = a + b;
    int64_t sub = a - b;
    int64_t mul = a * b;
    int64_t divs = a / b;
    int64_t rems = a % b;
    uint64_t divu = u / v;
    uint64_t remu = u % v;
    uint64_t bit_and = u & v;
    uint64_t bit_or = u | v;
    uint64_t bit_xor = u ^ v;
    uint64_t bit_not = ~u;
    uint64_t shift_left = u << 3;
    int64_t shift_right_signed = a >> 3;
    uint64_t shift_right_unsigned = u >> 3;

    return (uint64_t)add ^ (uint64_t)sub ^ (uint64_t)mul ^
           (uint64_t)divs ^ (uint64_t)rems ^ divu ^ remu ^
           bit_and ^ bit_or ^ bit_xor ^ bit_not ^
           shift_left ^ (uint64_t)shift_right_signed ^ shift_right_unsigned;
}

/* Immediate-form I64 operations copied from the older project test. */
JIT_PROBE static uint64_t integer64_immediate_probe(int64_t signed_value,
                                                     uint64_t unsigned_value)
{
    int64_t add_imm = signed_value + 17;
    int64_t sub_imm = signed_value - 9;
    int64_t mul_imm = signed_value * 3;
    int64_t divs_imm = signed_value / -10;
    int64_t rems_imm = signed_value % 13;
    uint64_t divu_imm = unsigned_value / 20u;
    uint64_t remu_imm = unsigned_value % 17u;
    uint64_t shru_imm = unsigned_value >> 3;
    return (uint64_t)add_imm ^ (uint64_t)sub_imm ^ (uint64_t)mul_imm ^
           (uint64_t)divs_imm ^ (uint64_t)rems_imm ^
           divu_imm ^ remu_imm ^ shru_imm;
}

/* Deliberately keep seven 64-bit arguments live across several independent
   definitions. This exceeds the Xtensa native GPR-pair budget and exercises
   stack spill/reload in the SSA JIT path without calls or memory barriers. */
JIT_PROBE static uint64_t spill_pressure_probe(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t ab = a + b;
    uint64_t cd = c + d;
    return ab ^ cd ^ e ^ a ^ b ^ c ^ d;
}

JIT_PROBE static uint64_t spill_call_transform(uint64_t value)
{
    return value ^ 0xDEADBEEFCAFEBABEull;
}

JIT_PROBE static uint64_t spill_pressure_call_probe(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t ab = a + b;
    uint64_t cd = c + d;
    uint64_t transformed = spill_call_transform(e);
    return ab ^ cd ^ transformed ^ a ^ b ^ c ^ d;
}

/* Loop-carried 64-bit values form PHI families. Five simultaneously live
   pairs exceed the Xtensa GPR pool, exercising whole-PHI-group spill slots. */
JIT_PROBE static uint64_t spill_phi_pressure_probe(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
    uint32_t rounds)
{
    while (rounds != 0u) {
        a += b;
        b ^= c;
        c += d;
        d ^= e;
        e += a;
        --rounds;
    }
    return a ^ b ^ c ^ d ^ e;
}

/* Spill-point I64 arithmetic probe: ten 64-bit pairs stay live across
   register-form ADD/SUB/AND/OR/XOR/NOT, IMM8 mul/shift helpers, unsigned
   comparisons and a call barrier, so the arithmetic executes on spill
   operands and the native-at-spill lowerings replace Value[] staging. */
JIT_PROBE static uint64_t spill_arith_helper(uint64_t v)
{
    return (v ^ 0xA5A5A5A55A5A5A5Aull) + 0x0F0F0F0FF0F0F0F0ull;
}

JIT_PROBE static uint64_t spill_arith_probe(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5 ^ v6 ^ v7 ^ v8 ^
           ge ^ a ^ b ^ c ^ d ^ e;
}

/* TEMP-DIAG: prune after arith green. Each probe recomputes the full
   spill_arith body (optnone keeps every term live) and returns one term
   XOR its expected value; 0 means that term is computed correctly. */
JIT_PROBE static uint64_t espb_arith_chk_v0(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v0 ^ 0x1122334455667788ull;
}

JIT_PROBE static uint64_t espb_arith_chk_v1(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v1 ^ 0xFF0E1D2C3B4A5968ull;
}

JIT_PROBE static uint64_t espb_arith_chk_v2(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v2 ^ 0x1010101010101010ull;
}

JIT_PROBE static uint64_t espb_arith_chk_v3(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v3 ^ 0x0102030405060708ull;
}

JIT_PROBE static uint64_t espb_arith_chk_v4(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v4 ^ 0x5152535455565758ull;
}

JIT_PROBE static uint64_t espb_arith_chk_v5(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v5 ^ 0xDEDDDCDBDAD9D8D7ull;
}

JIT_PROBE static uint64_t espb_arith_chk_v6(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v6 ^ 0x0306090C0F121518ull;
}

JIT_PROBE static uint64_t espb_arith_chk_v7(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v7 ^ 0x028A929AA2AAB2BAull;
}

JIT_PROBE static uint64_t espb_arith_chk_v8(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return v8 ^ 0xC396A5F1002D1EC2ull;
}

JIT_PROBE static uint64_t espb_arith_chk_ge(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return ge ^ 0x0000000000000001ull;
}

JIT_PROBE static uint64_t espb_arith_chk_a(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return a ^ 0x1020304050607080ull;
}

JIT_PROBE static uint64_t espb_arith_chk_b(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return b ^ 0x0102030405060708ull;
}

JIT_PROBE static uint64_t espb_arith_chk_c(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return c ^ 0x1112131415161718ull;
}

JIT_PROBE static uint64_t espb_arith_chk_d(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return d ^ 0x2122232425262728ull;
}

JIT_PROBE static uint64_t espb_arith_chk_e(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = b & d;
    uint64_t v4 = c | e;
    uint64_t v5 = ~d;
    uint64_t v6 = b * 3;
    uint64_t v7 = e >> 5;
    uint64_t v8 = spill_arith_helper(v0);
    uint64_t ge = (uint64_t)(a >= v1) + (uint64_t)(b < v2);
    return e ^ 0x5152535455565758ull;
}


/* I32 pressure probe: IMM8 div/rem and shift/mul under the same live-value
   pressure, exercising DIV/REM.I32.IMM8 and resident ALU at spill points. */
JIT_PROBE static uint32_t spill_i32_probe(
    uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e)
{
    uint32_t w0 = a / 7u;
    uint32_t w1 = b % 5u;
    uint32_t w2 = c + d;
    uint32_t w3 = e ^ a;
    uint32_t w4 = b << 3;
    uint32_t w5 = c >> 2;
    uint32_t w6 = d | e;
    uint32_t w7 = a * 5u;
    uint32_t w8 = e - b;
    return w0 ^ w1 ^ w2 ^ w3 ^ w4 ^ w5 ^ w6 ^ w7 ^ w8 ^ a ^ b ^ c ^ d ^ e;
}

/* Div/rem/mul I64 with operands defined long before the opcode: six pairs
   stay live across the helper instructions, so the reaching generations of
   the div/rem/mul operands themselves spill and the helpers must load them
   from their SSA frame slots. */
JIT_PROBE static uint64_t spill_div64_probe(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = c + d;
    uint64_t v4 = d ^ e;
    uint64_t v5 = e + a;
    uint64_t q = v0 / v1;
    uint64_t r = v2 % v3;
    uint64_t m = v4 * v5;
    return q ^ r ^ m ^ v1 ^ v3 ^ v5 ^ a ^ e;
}

/* Component probes: same six-pair live set as spill_div64_probe, but each
   keeps only one helper result alive, so a mismatch localizes the corrupted
   stage (div publishing, rem publishing, mul publishing) versus the
   live-through staging between the helper instructions. */
JIT_PROBE static uint64_t div64_component_probe(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = c + d;
    uint64_t v4 = d ^ e;
    uint64_t v5 = e + a;
    uint64_t q = v0 / v1;
    return q ^ v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5;
}

JIT_PROBE static uint64_t rem64_component_probe(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = c + d;
    uint64_t v4 = d ^ e;
    uint64_t v5 = e + a;
    uint64_t r = v2 % v3;
    return r ^ v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5;
}

JIT_PROBE static uint64_t mul64_component_probe(
    uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{
    uint64_t v0 = a + b;
    uint64_t v1 = a - c;
    uint64_t v2 = b ^ c;
    uint64_t v3 = c + d;
    uint64_t v4 = d ^ e;
    uint64_t v5 = e + a;
    uint64_t m = v4 * v5;
    return m ^ v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5;
}

JIT_HOT static int64_t signed_divrem(int64_t value)
{
    return (value / -10) + (value % 13);
}

JIT_HOT static uint64_t unsigned_ops(uint64_t value)
{
    return ((value >> 4) ^ (value << 3)) + (value % 17u);
}

JIT_HOT static int32_t narrow_i64(int64_t value)
{
    return (int32_t)value;
}

/* Variable-shift I64 probe: the shift amount comes from a runtime value, so
 * the SSA lowering must handle sh == 0, sh < 32, sh == 32, sh > 32 and
 * sh == 63 paths of the register-form SHL/SHR/USHR emissions. */
JIT_PROBE static uint64_t reg_shift_probe(int64_t a, uint64_t u, uint32_t s)
{
    uint64_t sh = (uint64_t)(s & 63u);
    return (u << sh) ^ (u >> sh) ^ (uint64_t)(a >> sh);
}

/* Stackless HOT leaves for the direct register-ABI call path: no allocas,
 * no calls and no spills, so they expose the internal-entry ABI. The caller
 * below runs after app_main warms them up, so the callee is already
 * JIT-compiled when the caller is compiled. */
JIT_HOT static uint64_t direct_add2_u64(uint64_t x, uint64_t y)
{
    return x + y;
}

JIT_HOT static int32_t direct_add1_i32(int32_t x)
{
    return x + 1;
}

JIT_PROBE static uint64_t direct_call_u64_probe(uint64_t a, uint64_t b)
{
    return direct_add2_u64(a, b) ^ direct_add2_u64(a ^ b, 5ull);
}

JIT_PROBE static int64_t direct_call_i32_probe(int64_t v)
{
    return (int64_t)direct_add1_i32((int32_t)v) * 3ll;
}

JIT_HOT void app_main(int32_t arg, const char *text, void *user_data)
{
    volatile int64_t signed_value = -1000;
    volatile uint64_t unsigned_value = 0x100000000ull + 34ull;
    int64_t signed_result = signed_divrem(signed_value);
    uint64_t unsigned_result = unsigned_ops(unsigned_value);
    int32_t narrowed = narrow_i64(0x10000002aull);

    uint64_t register_probe = integer64_register_probe(
        -1234567890123ll, 37ll, 0x123456789abcdef0ull, 29ull);
    uint64_t immediate_probe =
        integer64_immediate_probe(-10000000000ll, 10000000000ull);
    uint64_t spill_pressure = spill_pressure_probe(
        0x1020304050607080ull, 0x0102030405060708ull,
        0x1112131415161718ull, 0x2122232425262728ull,
        0x5152535455565758ull);
    uint64_t spill_pressure_call = spill_pressure_call_probe(
        0x1020304050607080ull, 0x0102030405060708ull,
        0x1112131415161718ull, 0x2122232425262728ull,
        0x5152535455565758ull);
    uint64_t spill_phi_pressure = spill_phi_pressure_probe(
        0x1020304050607080ull, 0x0102030405060708ull,
        0x1112131415161718ull, 0x2122232425262728ull,
        0x5152535455565758ull, 3u);
    uint64_t spill_arith = spill_arith_probe(
        0x1020304050607080ull, 0x0102030405060708ull,
        0x1112131415161718ull, 0x2122232425262728ull,
        0x5152535455565758ull);
    { /* TEMP-DIAG: prune after arith green */
        const uint64_t A = 0x1020304050607080ull, Bq = 0x0102030405060708ull;
        const uint64_t Cq = 0x1112131415161718ull, Dq = 0x2122232425262728ull;
        const uint64_t Eq = 0x5152535455565758ull;
        uint64_t chk_v0 = espb_arith_chk_v0(A, Bq, Cq, Dq, Eq);
        uint64_t chk_v1 = espb_arith_chk_v1(A, Bq, Cq, Dq, Eq);
        uint64_t chk_v2 = espb_arith_chk_v2(A, Bq, Cq, Dq, Eq);
        uint64_t chk_v3 = espb_arith_chk_v3(A, Bq, Cq, Dq, Eq);
        uint64_t chk_v4 = espb_arith_chk_v4(A, Bq, Cq, Dq, Eq);
        uint64_t chk_v5 = espb_arith_chk_v5(A, Bq, Cq, Dq, Eq);
        uint64_t chk_v6 = espb_arith_chk_v6(A, Bq, Cq, Dq, Eq);
        uint64_t chk_v7 = espb_arith_chk_v7(A, Bq, Cq, Dq, Eq);
        uint64_t chk_v8 = espb_arith_chk_v8(A, Bq, Cq, Dq, Eq);
        uint64_t chk_ge = espb_arith_chk_ge(A, Bq, Cq, Dq, Eq);
        uint64_t chk_a = espb_arith_chk_a(A, Bq, Cq, Dq, Eq);
        uint64_t chk_b = espb_arith_chk_b(A, Bq, Cq, Dq, Eq);
        uint64_t chk_c = espb_arith_chk_c(A, Bq, Cq, Dq, Eq);
        uint64_t chk_d = espb_arith_chk_d(A, Bq, Cq, Dq, Eq);
        uint64_t chk_e = espb_arith_chk_e(A, Bq, Cq, Dq, Eq);
        printf("[ESPB_ARITH-CHK] v0=%016llx v1=%016llx v2=%016llx v3=%016llx v4=%016llx\n",
               (unsigned long long)chk_v0, (unsigned long long)chk_v1,
               (unsigned long long)chk_v2, (unsigned long long)chk_v3,
               (unsigned long long)chk_v4);
        printf("[ESPB_ARITH-CHK2] v5=%016llx v6=%016llx v7=%016llx v8=%016llx ge=%016llx\n",
               (unsigned long long)chk_v5, (unsigned long long)chk_v6,
               (unsigned long long)chk_v7, (unsigned long long)chk_v8,
               (unsigned long long)chk_ge);
        printf("[ESPB_ARITH-CHK3] a=%016llx b=%016llx c=%016llx d=%016llx e=%016llx\n",
               (unsigned long long)chk_a, (unsigned long long)chk_b,
               (unsigned long long)chk_c, (unsigned long long)chk_d,
               (unsigned long long)chk_e);
    }
    uint32_t spill_i32 = spill_i32_probe(
        0x12345678u, 0x9ABCDEF0u, 0x0F1E2D3Cu, 0x4B5A6978u, 0x87A6B5C4u);
    uint64_t spill_div64 = spill_div64_probe(
        0x1020304050607080ull, 0x0102030405060708ull,
        0x1112131415161718ull, 0x2122232425262728ull,
        0x5152535455565758ull);
    uint64_t div_comp = div64_component_probe(
        0x1020304050607080ull, 0x0102030405060708ull,
        0x1112131415161718ull, 0x2122232425262728ull,
        0x5152535455565758ull);
    uint64_t rem_comp = rem64_component_probe(
        0x1020304050607080ull, 0x0102030405060708ull,
        0x1112131415161718ull, 0x2122232425262728ull,
        0x5152535455565758ull);
    uint64_t mul_comp = mul64_component_probe(
        0x1020304050607080ull, 0x0102030405060708ull,
        0x1112131415161718ull, 0x2122232425262728ull,
        0x5152535455565758ull);

    uint64_t shift_sh0 = reg_shift_probe(-1000ll, 0x0123456789abcdefull, 0u);
    uint64_t shift_sh31 = reg_shift_probe(-1000ll, 0x0123456789abcdefull, 31u);
    uint64_t shift_sh32 = reg_shift_probe(-1000ll, 0x0123456789abcdefull, 32u);
    uint64_t shift_sh33 = reg_shift_probe(-1000ll, 0x0123456789abcdefull, 33u);
    uint64_t shift_sh63 = reg_shift_probe(-1000ll, 0x0123456789abcdefull, 63u);

    uint64_t direct_warm = direct_add2_u64(3ull, 4ull);
    uint64_t direct_call_u64 =
        direct_call_u64_probe(0x0102030405060708ull, 0x1122334455667788ull);
    int64_t direct_call_i32 = direct_call_i32_probe(100ll);

    int ok = (signed_result == 88) && (unsigned_result != 0) &&
             (narrowed == 42) &&
             (register_probe == 9119519501662434067ull) &&
             (immediate_probe == 28201811865ull) &&
             (spill_pressure == 0x5356555C5F5A5928ull) &&
             (spill_pressure_call == 0x8DFBEBB395A4E396ull) &&
             (spill_phi_pressure == 0x20207801DF72BCC0ull) &&
             (spill_arith == 0xC2EBDCB469201FF6ull) &&
             (spill_i32 == 0x282A288Eu) &&
             (spill_div64 == 0x463224EAD40379B8ull) &&
             ((unsigned_value >> 4) == 0x10000002ull) &&
             (shift_sh0 == 0xFFFFFFFFFFFFFC18ull) &&
             (shift_sh31 == 0x3B2A19087DB97530ull) &&
             (shift_sh32 == 0x76543210FEDCBA98ull) &&
             (shift_sh33 == 0xECA86421FF6E5D4Cull) &&
             (shift_sh63 == 0x7FFFFFFFFFFFFFFFull) &&
             (direct_warm == 7ull) &&
             (direct_call_u64 == 0x020406080A0C0E15ull) &&
             (direct_call_i32 == 303ll);

    printf("[ESPB_I64_CHECKS] signed=%u unsigned_nonzero=%u narrow=%u register=%u immediate=%u pressure=%u call=%u phi=%u arith=%u i32=%u div64=%u shift=%u raw=%llu\n",
           (unsigned)(signed_result == 88),
           (unsigned)(unsigned_result != 0),
           (unsigned)(narrowed == 42),
           (unsigned)(register_probe == 9119519501662434067ull),
           (unsigned)(immediate_probe == 28201811865ull),
           (unsigned)(spill_pressure == 0x5356555C5F5A5928ull),
           (unsigned)(spill_pressure_call == 0x8DFBEBB395A4E396ull),
           (unsigned)(spill_phi_pressure == 0x20207801DF72BCC0ull),
           (unsigned)(spill_arith == 0xC2EBDCB469201FF6ull),
           (unsigned)(spill_i32 == 0x282A288Eu),
           (unsigned)(spill_div64 == 0x463224EAD40379B8ull),
           (unsigned)((unsigned_value >> 4) == 0x10000002ull),
           (unsigned long long)unsigned_value);
    printf("[ESPB_I64_VALUES] signed=%lld unsigned=%llu narrow=%d register=%llu immediate=%llu pressure=%llu call=%llu phi=%llu arith=%llu i32=%u div64=%llu\n", (long long)signed_result, (unsigned long long)unsigned_result, narrowed, (unsigned long long)register_probe, (unsigned long long)immediate_probe, (unsigned long long)spill_pressure, (unsigned long long)spill_pressure_call, (unsigned long long)spill_phi_pressure, (unsigned long long)spill_arith, spill_i32, (unsigned long long)spill_div64);
    printf("[ESPB_I64_SHIFTS] sh0=%llu sh31=%llu sh32=%llu sh33=%llu sh63=%llu\n",
           (unsigned long long)shift_sh0, (unsigned long long)shift_sh31,
           (unsigned long long)shift_sh32, (unsigned long long)shift_sh33,
           (unsigned long long)shift_sh63);
    printf("[ESPB_I64_DIRECTCALL] warm=%llu u64=%llu i32=%lld\n",
           (unsigned long long)direct_warm, (unsigned long long)direct_call_u64,
           (long long)direct_call_i32);
    printf("[ESPB_I64_DIVCOMP] div=%llu rem=%llu mul=%llu\n",
           (unsigned long long)div_comp, (unsigned long long)rem_comp,
           (unsigned long long)mul_comp);
    printf("[ESPB_GROUP] integer64=%s arg=%ld\n", ok ? "PASS" : "FAIL", (long)arg);
    (void)text;
    (void)user_data;
}
