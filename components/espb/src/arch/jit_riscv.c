/*
 * espb component
 * Copyright (C) 2025 Smersh
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "espb_interpreter_common_types.h"
#include "espb_jit_analysis.h"
#include "espb_jit_opcode_info.h"
#include "espb_jit_ir.h"
#include "jit_riscv_ssa_alloc.h"
#include <alloca.h>
#include "espb_api.h"
#include "espb_interpreter_runtime_oc.h"
#include "espb_jit_dispatcher.h"
#include "espb_jit_import_call.h"
#include "espb_jit_indirect_ptr.h"
#include "espb_jit_globals.h"
#include "espb_jit_helpers.h"
#include "espb_exec_memory.h"
#include "espb_heap_manager.h"
#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "esp_cache.h"  // from esp_mm
#include "esp_memory_utils.h"  // for esp_ptr_executable, esp_ptr_in_iram, esp_ptr_in_dram

// General RISC-V JIT debug logging (for verbose bring-up logs).
// Must be disabled by default: the JIT generator runs on-device, where every
// printf leaves through UART and measurably slows compilation. This mirrors
// the ESPB_JIT_DEBUG gate used by the Xtensa inline JIT.
#ifndef ESPB_JIT_DEBUG
#define ESPB_JIT_DEBUG 0
#endif

#if ESPB_JIT_DEBUG
#define RISCV_JIT_LOGI(...) do { printf(__VA_ARGS__); } while (0)
#define RISCV_JIT_LOGD(...) do { printf(__VA_ARGS__); } while (0)
#else
#define RISCV_JIT_LOGI(...) ((void)0)
#define RISCV_JIT_LOGD(...) ((void)0)
#endif

// Return the virtual-register base explicitly across the native helper boundary.
// Some C3 helper paths have returned with s2 altered; the generated caller uses
// this return value to re-establish s2 before executing the next bytecode op.
static Value *espb_jit_alloca_ex_return_regs(EspbInstance *instance, Value *v_regs,
                                              uint16_t num_regs_allocated,
                                              uint8_t rd, uint8_t rs_size, uint8_t align)
{
    espb_jit_alloca_ex(instance, v_regs, num_regs_allocated, rd, rs_size, align);
#if defined(ESPB_JIT_ALLOCA_TRACE) && ESPB_JIT_ALLOCA_TRACE
    if (rd == 16 && rs_size == 19) {
        printf("[JIT_ALLOCA_WRAPPER] v_regs=%p rd=%u rs=%u\n",
               (void *)v_regs, (unsigned)rd, (unsigned)rs_size);
        fflush(stdout);
    }
#endif
    return v_regs;
}

ffi_type* espb_type_to_ffi_type(EspbValueType es_type) {
    switch (es_type) {
        case ESPB_TYPE_VOID: return &ffi_type_void;
        case ESPB_TYPE_I8:   return &ffi_type_sint8;
        case ESPB_TYPE_U8:   return &ffi_type_uint8;
        case ESPB_TYPE_I16:  return &ffi_type_sint16;
        case ESPB_TYPE_U16:  return &ffi_type_uint16;
        case ESPB_TYPE_I32:  return &ffi_type_sint32;
        case ESPB_TYPE_U32:  return &ffi_type_uint32;
        case ESPB_TYPE_I64:  return &ffi_type_sint64;
        case ESPB_TYPE_U64:  return &ffi_type_uint64;
        case ESPB_TYPE_F32:  return &ffi_type_float;
        case ESPB_TYPE_F64:  return &ffi_type_double;
        case ESPB_TYPE_PTR:  return &ffi_type_pointer;
        case ESPB_TYPE_BOOL: return &ffi_type_sint32;
        default: return NULL;
    }
}

// Helper functions for soft-float emulation in JIT code
// These are called from JIT-compiled code to perform float operations

// Convert U32 to F64
static inline double jit_helper_cvt_u32_f64(uint32_t val) {
    return (double)val;
}

// Convert F64 to I32 (truncate toward zero, like C cast)
__attribute__((noinline))
static int32_t jit_helper_cvt_f64_i32(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int32_t)a;
}

// Convert I64 to F32 (return raw f32 bits, avoids hard-float ABI)
__attribute__((noinline))
static uint32_t jit_helper_cvt_i64_f32_bits(uint64_t v) {
    float f = (float)(int64_t)v;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// Convert I64 to F64 (return raw f64 bits)
__attribute__((noinline))
static uint64_t jit_helper_cvt_i64_f64_bits(uint64_t v) {
    double d = (double)(int64_t)v;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

// Convert U64 to F64
__attribute__((noinline))
static double jit_helper_cvt_u64_f64(uint64_t val) {
    // printf("[CVT.U64.F64] Converting %llu to double\n", (unsigned long long)val);
    double result = (double)val;
    // printf("[CVT.U64.F64] Result: %f\n", result);
    return result;
}

// Divide two F64 values
static inline double jit_helper_div_f64(double a, double b) {
    return a / b;
}

// Add two F64 values
static inline double jit_helper_add_f64(double a, double b) {
    return a + b;
}

// Subtract two F64 values
static inline double jit_helper_sub_f64(double a, double b) {
    return a - b;
}

// Multiply two F64 values
static inline double jit_helper_mul_f64(double a, double b) {
    return a * b;
}

// --- F32 helpers (operate on raw IEEE-754 bits) ---
// We avoid relying on hard-float ABI: JIT passes/returns u32 in integer regs.
static inline uint32_t jit_helper_fadd_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    float r = a + b;
    uint32_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

static inline uint32_t jit_helper_fsub_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    float r = a - b;
    uint32_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

static inline uint32_t jit_helper_fmul_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    float r = a * b;
    uint32_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

static inline uint32_t jit_helper_fdiv_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    float r = a / b;
    uint32_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

static inline uint32_t jit_helper_fneg_f32_bits(uint32_t a_bits) {
    return a_bits ^ 0x80000000u;
}

static inline uint32_t jit_helper_fabs_f32_bits(uint32_t a_bits) {
    return a_bits & 0x7FFFFFFFu;
}

static inline uint32_t jit_helper_fsqrt_f32_bits(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    float r = sqrtf(a);
    uint32_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

static inline uint32_t jit_helper_fmin_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    float r = fminf(a, b);
    uint32_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

static inline uint32_t jit_helper_fmax_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    float r = fmaxf(a, b);
    uint32_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

// F32 -> F64 promotion (operate on raw bits)
__attribute__((noinline))
static uint64_t jit_helper_fpromote_f32_to_f64_bits(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    double d = (double)a;
    uint64_t d_bits;
    memcpy(&d_bits, &d, sizeof(d));
    return d_bits;
}

// F64 -> F32 rounding (demotion)
__attribute__((noinline))
static uint32_t jit_helper_fpround_f64_to_f32_bits(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    float f = (float)a;
    uint32_t f_bits;
    memcpy(&f_bits, &f, sizeof(f));
    return f_bits;
}

// Convert U32 to F32
__attribute__((noinline))
static uint32_t jit_helper_cvt_u32_f32_bits(uint32_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// Convert U64 to F32
__attribute__((noinline))
static uint32_t jit_helper_cvt_u64_f32_bits(uint64_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// Convert U64 to F64
__attribute__((noinline))
static uint64_t jit_helper_cvt_u64_f64_bits(uint64_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

// Convert U32 to F64
__attribute__((noinline))
static uint64_t jit_helper_cvt_u32_f64_bits(uint32_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

// Convert I32 to F32
__attribute__((noinline))
static uint32_t jit_helper_cvt_i32_f32_bits(int32_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// Convert I32 to F64
__attribute__((noinline))
static uint64_t jit_helper_cvt_i32_f64_bits(int32_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

// Convert F32 to U32 (truncate toward zero)
__attribute__((noinline))
static uint32_t jit_helper_cvt_f32_u32(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    return (uint32_t)a;
}

// Convert F32 to U64 (truncate toward zero)
__attribute__((noinline))
static uint64_t jit_helper_cvt_f32_u64(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    return (uint64_t)a;
}

// Convert F32 to I32 (truncate toward zero)
__attribute__((noinline))
static int32_t jit_helper_cvt_f32_i32(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int32_t)a;
}

// Convert F32 to I64 (truncate toward zero)
__attribute__((noinline))
static int64_t jit_helper_cvt_f32_i64(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int64_t)a;
}

// Convert F64 to U32 (truncate toward zero)
__attribute__((noinline))
static uint32_t jit_helper_cvt_f64_u32(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (uint32_t)a;
}

// Convert F64 to U64 (truncate toward zero)
__attribute__((noinline))
static uint64_t jit_helper_cvt_f64_u64(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (uint64_t)a;
}

// Convert F64 to I64 (truncate toward zero)
__attribute__((noinline))
static int64_t jit_helper_cvt_f64_i64(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int64_t)a;
}

// Convert F64 to I32 (already exists above but renamed for consistency)
// (jit_helper_cvt_f64_i32 already defined above)

// --- F64 helpers (operate on raw IEEE-754 bits) ---
__attribute__((noinline))
static uint64_t jit_helper_fabs_f64_bits(uint64_t a_bits) {
    return a_bits & 0x7FFFFFFFFFFFFFFFULL;
}

__attribute__((noinline))
static uint64_t jit_helper_fsqrt_f64_bits(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    double r = sqrt(a);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
static uint64_t jit_helper_fmin_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = fmin(a, b);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
static uint64_t jit_helper_fmax_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = fmax(a, b);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

// Integer unary helpers (defined semantics, no UB on INT32_MIN)
static inline uint32_t jit_helper_neg_i32(uint32_t a_bits) {
    // two's complement wrapping
    return (uint32_t)(0u - a_bits);
}

static inline uint32_t jit_helper_abs_i32(uint32_t a_bits) {
    int32_t a = (int32_t)a_bits;
    if (a == INT32_MIN) return (uint32_t)INT32_MIN;
    int32_t r = (a < 0) ? -a : a;
    return (uint32_t)r;
}

// Forward declaration of libgcc function
extern uint64_t __udivdi3(uint64_t dividend, uint64_t divisor);

// Unsigned 64-bit division wrapper with zero check
__attribute__((noinline))
static uint64_t jit_helper_divu64(uint64_t dividend, uint64_t divisor) {
    if (divisor == 0) return 0; // Avoid division by zero
    return __udivdi3(dividend, divisor);
}

// Signed 64-bit division
__attribute__((noinline))
static int64_t jit_helper_divs64(int64_t dividend, int64_t divisor) {
    if (divisor == 0) return 0;
    // Check for overflow: INT64_MIN / -1
    if (dividend == INT64_MIN && divisor == -1) return INT64_MIN;
    return dividend / divisor;
}

// Signed 64-bit remainder
__attribute__((noinline))
static int64_t jit_helper_rems64(int64_t dividend, int64_t divisor) {
    if (divisor == 0) return 0;
     if (dividend == INT64_MIN && divisor == -1) return 0;
    return dividend % divisor;
}

// Unsigned 64-bit remainder
__attribute__((noinline))
static uint64_t jit_helper_remu64(uint64_t dividend, uint64_t divisor) {
    if (divisor == 0) return 0;
    return dividend % divisor;
}

// 64-bit multiplication
__attribute__((noinline))
static uint64_t jit_helper_mul64(uint64_t a, uint64_t b) {
    return a * b;
}

// --- I64 bitwise/shift helpers (v1.7 opcodes 0x38..0x3E) ---
__attribute__((noinline))
static uint64_t jit_helper_and_i64(uint64_t a, uint64_t b) { return a & b; }

__attribute__((noinline))
static uint64_t jit_helper_or_i64(uint64_t a, uint64_t b) { return a | b; }

__attribute__((noinline))
static uint64_t jit_helper_xor_i64(uint64_t a, uint64_t b) { return a ^ b; }

__attribute__((noinline))
static uint64_t jit_helper_not_i64(uint64_t a) { return ~a; }

__attribute__((noinline))
static uint64_t jit_helper_shl_i64(uint64_t a, uint32_t sh) { return a << (sh & 63u); }

__attribute__((noinline))
static int64_t jit_helper_shr_i64(int64_t a, uint32_t sh) { return a >> (sh & 63u); }

__attribute__((noinline))
static uint64_t jit_helper_ushr_i64(uint64_t a, uint32_t sh) { return a >> (sh & 63u); }

// External compiler-rt/libgcc function for uint64_t to double conversion
// This function is provided by the compiler's runtime library
extern double __floatundidf(uint64_t val);

// ===== Memory management helpers =====
__attribute__((noinline))
static EspbResult jit_helper_memory_init(EspbInstance *instance, uint32_t data_seg_idx, 
                                         uint32_t dest_addr, uint32_t src_offset, uint32_t size) {
    if (!instance || !instance->module) return ESPB_ERR_INVALID_STATE;
    
    const EspbModule *module = instance->module;
    if (data_seg_idx >= module->num_data_segments) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    
    const EspbDataSegment *segment = &module->data_segments[data_seg_idx];
    
    // Bounds check
    if ((uint64_t)dest_addr + size > instance->memory_size_bytes || 
        (uint64_t)src_offset + size > segment->data_size) {
        return ESPB_ERR_MEMORY_ACCESS_OUT_OF_BOUNDS;
    }
    
    // Copy data
    memcpy(instance->memory_data + dest_addr, segment->data + src_offset, size);
    
    return ESPB_OK;
}

__attribute__((noinline))
static EspbResult jit_helper_data_drop(EspbInstance *instance, uint32_t data_seg_idx) {
    if (!instance || !instance->module) return ESPB_ERR_INVALID_STATE;
    
    const EspbModule *module = instance->module;
    if (data_seg_idx >= module->num_data_segments) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    
    // Drop segment by setting size to 0 (cast away const for modification)
    EspbDataSegment *segment = (EspbDataSegment*)&module->data_segments[data_seg_idx];
    segment->data_size = 0;
    
    return ESPB_OK;
}

// ===== I64 comparison helpers =====
__attribute__((noinline))
static uint32_t jit_helper_cmp_lts_i64(int64_t a, int64_t b) {
    return (a < b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_gt_i64(int64_t a, int64_t b) {
    return (a > b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_le_i64(int64_t a, int64_t b) {
    return (a <= b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ge_i64(int64_t a, int64_t b) {
    return (a >= b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ltu_i64(uint64_t a, uint64_t b) {
    return (a < b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_gtu_i64(uint64_t a, uint64_t b) {
    return (a > b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_leu_i64(uint64_t a, uint64_t b) {
    return (a <= b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_geu_i64(uint64_t a, uint64_t b) {
    return (a >= b) ? 1 : 0;
}

// ===== F32 comparison helpers (operate on raw bits) =====
__attribute__((noinline))
static uint32_t jit_helper_cmp_eq_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a == b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ne_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a != b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_lt_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a < b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_gt_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a > b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_le_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a <= b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ge_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a >= b) ? 1 : 0;
}

// ===== F64 comparison helpers (operate on raw bits) =====
__attribute__((noinline))
static uint32_t jit_helper_cmp_eq_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a == b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ne_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a != b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_lt_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a < b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_gt_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a > b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_le_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a <= b) ? 1 : 0;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ge_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a >= b) ? 1 : 0;
}

// Wrapper functions for 32-bit atomic operations
// ESP32-C3 (RV32IMAC) does NOT support AMO instructions, only LR/SC
// So we use GCC __atomic_* built-ins which compile to LR/SC sequences
static uint32_t jit_atomic_fetch_add_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_add((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint32_t jit_atomic_fetch_sub_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_sub((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint32_t jit_atomic_fetch_and_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_and((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint32_t jit_atomic_fetch_or_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_or((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint32_t jit_atomic_fetch_xor_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_xor((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint32_t jit_atomic_exchange_4(volatile void* ptr, uint32_t val) {
    return __atomic_exchange_n((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static bool jit_atomic_compare_exchange_4(volatile void* ptr, uint32_t* expected, uint32_t desired) {
    return __atomic_compare_exchange_n((volatile uint32_t*)ptr, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static uint32_t jit_atomic_load_4(volatile void* ptr) {
    return __atomic_load_n((volatile uint32_t*)ptr, __ATOMIC_SEQ_CST);
}

static void jit_atomic_store_4(volatile void* ptr, uint32_t val) {
    __atomic_store_n((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

// Wrapper functions for 64-bit atomic operations
static uint64_t jit_atomic_fetch_add_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_add((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint64_t jit_atomic_fetch_sub_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_sub((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint64_t jit_atomic_fetch_and_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_and((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint64_t jit_atomic_fetch_or_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_or((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint64_t jit_atomic_fetch_xor_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_xor((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static uint64_t jit_atomic_exchange_8(volatile void* ptr, uint64_t val) {
    return __atomic_exchange_n((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

static bool jit_atomic_compare_exchange_8(volatile void* ptr, uint64_t* expected, uint64_t desired) {
    return __atomic_compare_exchange_n((volatile uint64_t*)ptr, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static uint64_t jit_atomic_load_8(volatile void* ptr) {
    return __atomic_load_n((volatile uint64_t*)ptr, __ATOMIC_SEQ_CST);
}

static void jit_atomic_store_8(volatile void* ptr, uint64_t val) {
    __atomic_store_n((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

// Helper for 64-bit signed division (called from JIT code)
static int64_t jit_divs_i64(int64_t dividend, int64_t divisor) {
    if (divisor == 0) return 0; // Should not happen, checked at compile time
    if (dividend == INT64_MIN && divisor == -1) return INT64_MIN; // Overflow case
    return dividend / divisor;
}

// Helper for 64-bit unsigned division
static uint64_t jit_divu_i64(uint64_t dividend, uint64_t divisor) {
    if (divisor == 0) return 0; // Should not happen, checked at compile time
    return dividend / divisor;
}

// Helper for 64-bit signed remainder
static int64_t jit_rems_i64(int64_t dividend, int64_t divisor) {
    if (divisor == 0) return 0; // Should not happen, checked at compile time
    if (dividend == INT64_MIN && divisor == -1) return 0; // Overflow case
    return dividend % divisor;
}

// Helper for 64-bit unsigned remainder
static uint64_t jit_remu_i64(uint64_t dividend, uint64_t divisor) {
    if (divisor == 0) return 0; // Should not happen, checked at compile time
    return dividend % divisor;
}

// Helper for TABLE.SIZE operation
static uint32_t jit_helper_table_size(EspbInstance* instance) {
    if (!instance) return 0;
    return instance->table_size;
}

// Helper for TABLE.GET operation
static uint32_t jit_helper_table_get(EspbInstance* instance, uint32_t table_idx, uint32_t index) {
    (void)table_idx; // Используется единая таблица
    if (!instance || !instance->table_data || index >= instance->table_size) return 0;
    return (uint32_t)(uintptr_t)instance->table_data[index];
}

// Helper for TABLE.INIT operation (как в интерпретаторе)
static void jit_helper_table_init(EspbInstance* instance, uint32_t table_idx, uint32_t elem_seg_idx, 
                                   uint32_t dst_index, uint32_t src_offset, uint32_t count) {
    if (!instance || !instance->module) return;
    const EspbModule* module = instance->module;

    if (table_idx >= module->num_tables) return;
    if (elem_seg_idx >= module->num_element_segments) return;

    EspbElementSegment* segment = &module->element_segments[elem_seg_idx];
    if ((uint64_t)src_offset + (uint64_t)count > (uint64_t)segment->num_elements) return;

    uint32_t required_size = dst_index + count;
    if (required_size > instance->table_size) {
        if (required_size > instance->table_max_size) return;
        void** new_table = (void**)realloc(instance->table_data, required_size * sizeof(void*));
        if (!new_table) return;
        for (uint32_t i = instance->table_size; i < required_size; ++i) {
            new_table[i] = NULL;
        }
        instance->table_data = new_table;
        instance->table_size = required_size;
    }

    for (uint32_t i = 0; i < count; ++i) {
        instance->table_data[dst_index + i] = (void*)(uintptr_t)segment->function_indices[src_offset + i];
    }
}

// Helper for TABLE.COPY operation
static void jit_helper_table_copy(EspbInstance* instance, uint32_t dst_table_idx, uint32_t src_table_idx,
                                   uint32_t dst_offset, uint32_t src_offset, uint32_t count) {
    (void)dst_table_idx;
    (void)src_table_idx;
    // В текущей реализации используется одна таблица
    
    if (!instance || !instance->table_data || count == 0) return;
    
    // Проверяем и расширяем таблицу если нужно для обоих offset'ов
    uint32_t dst_required = dst_offset + count;
    uint32_t src_required = src_offset + count;
    uint32_t required_size = (dst_required > src_required) ? dst_required : src_required;
    
    if (required_size > instance->table_size) {
        if (required_size > instance->table_max_size) return;
        
        void** new_table = (void**)realloc(instance->table_data, required_size * sizeof(void*));
        if (!new_table) return;
        
        for (uint32_t i = instance->table_size; i < required_size; i++) {
            new_table[i] = NULL;
        }
        
        instance->table_data = new_table;
        instance->table_size = required_size;
    }
    
    // Копируем элементы (нужно учитывать направление копирования)
    if (dst_offset <= src_offset) {
        // Копируем вперёд
        for (uint32_t i = 0; i < count; i++) {
            if (src_offset + i < instance->table_size && dst_offset + i < instance->table_size) {
                instance->table_data[dst_offset + i] = instance->table_data[src_offset + i];
            }
        }
    } else {
        // Копируем назад (чтобы избежать перезаписи при перекрытии)
        for (uint32_t i = count; i > 0; i--) {
            if (src_offset + i - 1 < instance->table_size && dst_offset + i - 1 < instance->table_size) {
                instance->table_data[dst_offset + i - 1] = instance->table_data[src_offset + i - 1];
            }
        }
    }
}

// Helper for TABLE.GROW operation
static int32_t jit_helper_table_grow(EspbInstance* instance, uint32_t table_idx, uint32_t init_value, uint32_t delta) {
    (void)table_idx; // Используется единая таблица
    if (!instance || delta == 0) return instance ? (int32_t)instance->table_size : -1;
    
    uint32_t old_size = instance->table_size;
    uint32_t new_size = old_size + delta;
    
    // Проверяем максимальный размер
    if (new_size > instance->table_max_size) return -1;
    
    // Реаллокация таблицы
    void** new_table = (void**)realloc(instance->table_data, new_size * sizeof(void*));
    if (!new_table) return -1;
    
    // Инициализируем новые элементы
    void* init_val = (void*)(uintptr_t)init_value;
    for (uint32_t i = old_size; i < new_size; i++) {
        new_table[i] = init_val;
    }
    
    instance->table_data = new_table;
    instance->table_size = new_size;
    
    return (int32_t)old_size;
}

// Helper for TABLE.FILL operation
static void jit_helper_table_fill(EspbInstance* instance, uint32_t table_idx, uint32_t start_index, 
                                   uint32_t fill_value, uint32_t count) {
    (void)table_idx; // Используется единая таблица
    if (!instance || !instance->table_data) return;
    
    // Проверяем и расширяем таблицу если нужно
    uint32_t required_size = start_index + count;
    if (required_size > instance->table_size) {
        if (required_size > instance->table_max_size) return;
        
        void** new_table = (void**)realloc(instance->table_data, required_size * sizeof(void*));
        if (!new_table) return;
        
        for (uint32_t i = instance->table_size; i < required_size; i++) {
            new_table[i] = NULL;
        }
        
        instance->table_data = new_table;
        instance->table_size = required_size;
    }
    
    // Заполняем диапазон таблицы
    void* value = (void*)(uintptr_t)fill_value;
    for (uint32_t i = 0; i < count; i++) {
        if (start_index + i < instance->table_size) {
            instance->table_data[start_index + i] = value;
        }
    }
}

// Helper for TABLE.SET operation
static void jit_helper_table_set(EspbInstance* instance, uint32_t table_idx, uint32_t index, uint32_t value) {
    // В текущей реализации ESPB используется одна таблица (table_size, table_data)
    // table_idx игнорируется, используется единая таблица
    (void)table_idx;
    
    if (!instance || !instance->table_data) return;
    if (index >= instance->table_size) {
        // Автоматическое расширение таблицы (как в интерпретаторе)
        uint32_t required_size = index + 1;
        if (required_size > instance->table_max_size) return;
        
        // Реаллокация таблицы (table_data это void**)
        void** new_table = (void**)realloc(instance->table_data, required_size * sizeof(void*));
        if (!new_table) return;
        
        // Инициализируем новые элементы нулями
        for (uint32_t i = instance->table_size; i < required_size; i++) {
            new_table[i] = NULL;
        }
        
        instance->table_data = new_table;
        instance->table_size = required_size;
    }
    // Преобразуем uint32_t в void*
    instance->table_data[index] = (void*)(uintptr_t)value;
}

// NOTE: Старый "прямой" FFI путь для CALL_IMPORT из JIT удалён.
// Теперь CALL_IMPORT компилируется как вызов общего helper'а `espb_jit_call_import()`
// (семантика идентична интерпретатору: callbacks, immeta, async out params, blocking imports).

// Структура для хранения информации о метке перехода
typedef struct {
    size_t bytecode_offset;  // Позиция в байт-коде ESPB
    size_t native_offset;    // Позиция в нативном коде RISC-V
} JitLabel;

// Структура для отложенной фиксации перехода
typedef struct {
    size_t patch_location;   // Где в нативном коде нужно пропатчить (offset в буфере)
    size_t source_bytecode_offset; // Откуда переход (в байт-коде)
    size_t target_bytecode_offset; // Куда должен вести переход (в байт-коде)
    bool is_conditional;     // true для BR_IF, false для BR
    uint8_t condition_reg;   // Для BR_IF: регистр условия
} JitPatchpoint;

// Контекст JIT-компиляции
typedef struct {
    uint8_t* buffer;
    size_t   capacity;
    size_t   offset;
    // Для отложенной фиксации переходов
    JitPatchpoint* patchpoints;
    size_t num_patchpoints;
    size_t patchpoints_capacity;
    // Таблица меток: bytecode_offset -> native_offset
    JitLabel* labels;
    size_t num_labels;
    size_t labels_capacity;

#ifdef JIT_STATS
    size_t helper_call_count;
    size_t helper_call_fallback_abs_count;
#endif

    // CMP+BR_IF ОПТИМИЗАЦИЯ: отслеживание последнего CMP
    uint8_t last_cmp_result_reg;  // Регистр с результатом последнего CMP (0xFF = нет)
    bool last_cmp_in_t0;           // Результат CMP находится в t0 (не сохранён в память)
    bool last_cmp_fused;
    uint8_t last_cmp_lhs_phys;
    uint8_t last_cmp_rhs_phys;
} JitContext;

// Forward decls for peephole helpers (emit_* defined later)
static void emit_lw_phys(JitContext* ctx, uint8_t rd, int16_t offset, uint8_t rs1);
static void emit_sw_phys(JitContext* ctx, uint8_t rs2, int16_t offset, uint8_t rs1);

// Peephole reg-cache (локальный, без изменения JitContext)
// Кешируем только x5(t0) и x6(t1), т.к. остальные temporaries активно используются в других опкодах.
//
// Дополнительно: делаем selective-flush на BR/BR_IF по live-in анализу target/fallthrough basic block.
typedef struct {
    // I32 cache in x5/x6
    bool x5_valid;
    bool x6_valid;
    bool x5_dirty;
    bool x6_dirty;
    uint8_t x5_vreg;
    uint8_t x6_vreg;
    uint8_t last_phys;

    // I64 cache in x5(lo)/x6(hi) for one vreg
    bool i64_valid;
    bool i64_dirty;
    uint8_t i64_vreg;
} PeepholeRegCache;

static inline void ph_reset(PeepholeRegCache* ph) {
    ph->x5_valid = false;
    ph->x6_valid = false;
    ph->x5_dirty = false;
    ph->x6_dirty = false;
    ph->x5_vreg = 0xFF;
    ph->x6_vreg = 0xFF;
    ph->last_phys = 5;

    ph->i64_valid = false;
    ph->i64_dirty = false;
    ph->i64_vreg = 0xFF;
}

static inline int ph_find(const PeepholeRegCache* ph, uint8_t vreg) {
    // если x5/x6 сейчас заняты под i64 кэш — не используем их как i32 кэш
    if (ph->i64_valid) return -1;
    if (ph->x5_valid && ph->x5_vreg == vreg) return 5;
    if (ph->x6_valid && ph->x6_vreg == vreg) return 6;
    return -1;
}

static inline void ph_set(PeepholeRegCache* ph, int phys, uint8_t vreg, bool dirty) {
    // invalidate duplicates
    if (phys == 5) {
        if (ph->x6_valid && ph->x6_vreg == vreg) { ph->x6_valid = false; ph->x6_dirty = false; ph->x6_vreg = 0xFF; }
        ph->x5_valid = true;
        ph->x5_dirty = dirty;
        ph->x5_vreg = vreg;
        ph->last_phys = 5;
    } else if (phys == 6) {
        if (ph->x5_valid && ph->x5_vreg == vreg) { ph->x5_valid = false; ph->x5_dirty = false; ph->x5_vreg = 0xFF; }
        ph->x6_valid = true;
        ph->x6_dirty = dirty;
        ph->x6_vreg = vreg;
        ph->last_phys = 6;
    }
}

static inline void ph_set_i64(PeepholeRegCache* ph, uint8_t vreg, bool dirty) {
    // i64 uses x5(lo)/x6(hi) exclusively, so invalidate i32 cache
    ph->x5_valid = false;
    ph->x6_valid = false;
    ph->x5_dirty = false;
    ph->x6_dirty = false;
    ph->x5_vreg = 0xFF;
    ph->x6_vreg = 0xFF;

    ph->i64_valid = true;
    ph->i64_dirty = dirty;
    ph->i64_vreg = vreg;
}

static inline bool ph_has_i64(const PeepholeRegCache* ph, uint8_t vreg) {
    return ph->i64_valid && (ph->i64_vreg == vreg);
}

static inline uint8_t ph_pick_victim(const PeepholeRegCache* ph) {
    if (!ph->x5_valid) return 5;
    if (!ph->x6_valid) return 6;
    if (!ph->x5_dirty && ph->x6_dirty) return 5;
    if (!ph->x6_dirty && ph->x5_dirty) return 6;
    return (ph->last_phys == 5) ? 6 : 5;
}

static inline uint8_t ph_ensure_loaded(JitContext* ctx, PeepholeRegCache* ph, uint8_t vreg, uint8_t target_phys) {
    int found = ph_find(ph, vreg);
    if (found == 5 || found == 6) {
        ph->last_phys = (uint8_t)found;
        return (uint8_t)found;
    }

    if (target_phys == 5 && ph->x5_valid && ph->x5_dirty && ph->x5_vreg != vreg) {
        emit_sw_phys(ctx, 5, (int16_t)(ph->x5_vreg * 8), 18);
        ph->x5_dirty = false;
    } else if (target_phys == 6 && ph->x6_valid && ph->x6_dirty && ph->x6_vreg != vreg) {
        emit_sw_phys(ctx, 6, (int16_t)(ph->x6_vreg * 8), 18);
        ph->x6_dirty = false;
    }

    emit_lw_phys(ctx, target_phys, (int16_t)(vreg * 8), 18);
    ph_set(ph, target_phys, vreg, false);
    return target_phys;
}

static inline void ph_load_binary_operands(JitContext* ctx, PeepholeRegCache* ph,
                                           uint8_t rs1, uint8_t rs2,
                                           uint8_t* out_p1, uint8_t* out_p2) {
    int f1 = ph_find(ph, rs1);
    if (rs1 == rs2) {
        uint8_t target = (f1 != -1) ? (uint8_t)f1 : ph_pick_victim(ph);
        uint8_t p = ph_ensure_loaded(ctx, ph, rs1, target);
        *out_p1 = p;
        *out_p2 = p;
        return;
    }
    int f2 = ph_find(ph, rs2);
    if (f1 != -1 && f2 != -1) {
        *out_p1 = (uint8_t)f1;
        *out_p2 = (uint8_t)f2;
        ph->last_phys = *out_p2;
    } else if (f1 != -1) {
        *out_p1 = (uint8_t)f1;
        *out_p2 = ph_ensure_loaded(ctx, ph, rs2, (*out_p1 == 5) ? 6 : 5);
    } else if (f2 != -1) {
        *out_p2 = (uint8_t)f2;
        *out_p1 = ph_ensure_loaded(ctx, ph, rs1, (*out_p2 == 5) ? 6 : 5);
    } else {
        uint8_t first = ph_pick_victim(ph);
        *out_p1 = ph_ensure_loaded(ctx, ph, rs1, first);
        *out_p2 = ph_ensure_loaded(ctx, ph, rs2, (first == 5) ? 6 : 5);
    }
}

/* Choose destination physical register (x5 or x6) for writing rd while keeping
 * dirty source operands alive when possible (3-address RISC-V encoding). */
static inline uint8_t ph_prepare_dest(JitContext* ctx, PeepholeRegCache* ph,
                                      uint8_t rd, uint8_t keep1, uint8_t keep2) {
    int found = ph_find(ph, rd);
    if (found == 5 || found == 6) {
        return (uint8_t)found;
    }
    if (!ph->x5_valid && 5 != keep1 && 5 != keep2) return 5;
    if (!ph->x6_valid && 6 != keep1 && 6 != keep2) return 6;
    if (!ph->x5_valid) return 5;
    if (!ph->x6_valid) return 6;

    const bool c5 = !ph->x5_dirty;
    const bool c6 = !ph->x6_dirty;
    if (c5 && !c6) return 5;
    if (c6 && !c5) return 6;
    if (c5 && c6) {
        if (5 != keep1 && 5 != keep2) return 5;
        if (6 != keep1 && 6 != keep2) return 6;
        return (ph->last_phys == 5) ? 6 : 5;
    }

    // Both x5 and x6 are dirty and neither holds rd: pick a non-input if possible, else LRU.
    uint8_t victim;
    if (5 != keep1 && 5 != keep2) victim = 5;
    else if (6 != keep1 && 6 != keep2) victim = 6;
    else victim = (ph->last_phys == 5) ? 6 : 5;

    if (victim == 5 && ph->x5_vreg != 0xFF) {
        emit_sw_phys(ctx, 5, (int16_t)(ph->x5_vreg * 8), 18);
        ph->x5_dirty = false;
    } else if (victim == 6 && ph->x6_vreg != 0xFF) {
        emit_sw_phys(ctx, 6, (int16_t)(ph->x6_vreg * 8), 18);
        ph->x6_dirty = false;
    }
    return victim;
}

static inline void ph_kill_phys(PeepholeRegCache* ph, uint8_t phys) {
    if (phys == 5) { ph->x5_valid = false; ph->x5_dirty = false; ph->x5_vreg = 0xFF; }
    if (phys == 6) { ph->x6_valid = false; ph->x6_dirty = false; ph->x6_vreg = 0xFF; }
}

static inline void ph_finish_i32(JitContext* ctx, PeepholeRegCache* ph,
                                 uint8_t pd, uint8_t rd, bool keep_cached) {
    if (keep_cached) {
        ph_set(ph, pd, rd, true);
    } else {
        emit_sw_phys(ctx, pd, (int16_t)(rd * 8), 18);
        ph_kill_phys(ph, pd);
    }
}

static inline void ph_flush(JitContext* ctx, PeepholeRegCache* ph) {
    // write back only dirty cached values
    if (ph->i64_valid && ph->i64_dirty && ph->i64_vreg != 0xFF) {
        // x5 = lo, x6 = hi
        emit_sw_phys(ctx, 5, (int16_t)(ph->i64_vreg * 8), 18);
        emit_sw_phys(ctx, 6, (int16_t)(ph->i64_vreg * 8 + 4), 18);
        ph->i64_dirty = false;
    }

    if (ph->x5_valid && ph->x5_dirty && ph->x5_vreg != 0xFF) {
        emit_sw_phys(ctx, 5, (int16_t)(ph->x5_vreg * 8), 18);
        ph->x5_dirty = false;
    }
    if (ph->x6_valid && ph->x6_dirty && ph->x6_vreg != 0xFF) {
        emit_sw_phys(ctx, 6, (int16_t)(ph->x6_vreg * 8), 18);
        ph->x6_dirty = false;
    }
}

// ===== Block-entry scanner for RISC-V peephole & vcache safety =====

static bool espb_riscv_scan_block_entries(const uint8_t *code, size_t code_size, uint8_t *block_map) {
    size_t pos = 0;
    while (pos < code_size) {
        const size_t source = pos;
        const uint8_t op = code[pos++];
        block_map[source] |= 0x80u;
        if (op == 0x02 || op == 0x03) {
            const size_t need = (op == 0x02) ? 2u : 3u;
            if (need > code_size - pos) return false;
            if (op == 0x03) ++pos;
            int16_t rel;
            memcpy(&rel, code + pos, sizeof(rel));
            pos += sizeof(rel);
            const int32_t target = (int32_t)source + (int32_t)rel;
            if (target < 0 || target > (int32_t)code_size) return false;
            block_map[(size_t)target] |= 0x01u;
            continue;
        }
        if (op == 0x04) {
            if (code_size - pos < 3u) return false;
            ++pos;
            uint16_t count;
            memcpy(&count, code + pos, sizeof(count));
            pos += sizeof(count);
            const size_t target_count = (size_t)count + 1u;
            if (target_count > (code_size - pos) / 2u) return false;
            const size_t table_end = pos + target_count * sizeof(int16_t);
            for (size_t i = 0; i < target_count; ++i) {
                int16_t rel;
                memcpy(&rel, code + pos + i * sizeof(int16_t), sizeof(rel));
                const int32_t target = (int32_t)table_end + (int32_t)rel;
                if (target < 0 || target > (int32_t)code_size) return false;
                block_map[(size_t)target] |= 0x01u;
            }
            pos = table_end;
            continue;
        }
        if (op == 0x09) {
            if (code_size - pos < 2u) return false;
            pos += 2u;
            if (pos < code_size && code[pos] == 0xAA) {
                if (code_size - pos < 2u) return false;
                const size_t tail_size = 2u + code[pos + 1];
                if (tail_size > code_size - pos) return false;
                pos += tail_size;
            }
            continue;
        }
        if (op == 0xFC) {
            if (pos >= code_size) return false;
            const uint8_t subop = code[pos++];
            size_t operand_bytes;
            switch (subop) {
                case 0x00: operand_bytes = 7; break;
                case 0x01: operand_bytes = 4; break;
                case 0x05: operand_bytes = 4; break;
                case 0x02: case 0x03: case 0x06: operand_bytes = 3; break;
                case 0x04: operand_bytes = 8; break;
                case 0x07: operand_bytes = 1; break;
                case 0x08: case 0x0B: operand_bytes = 2; break;
                case 0x09: operand_bytes = 3; break;
                case 0x16: operand_bytes = 5; break;
                case 0x17: operand_bytes = 4; break;
                case 0x18: case 0x19: operand_bytes = 3; break;
                default: return false;
            }
            if (operand_bytes > code_size - pos) return false;
            pos += operand_bytes;
            continue;
        }
        const uint8_t operand_bytes = espb_jit_opcode_operand_size(op);
        if (operand_bytes == 0xFF || operand_bytes > code_size - pos) return false;
        pos += operand_bytes;
    }
    block_map[code_size] |= 0x80u;
    for (size_t i = 0; i <= code_size; ++i) {
        if ((block_map[i] & 0x01u) && !(block_map[i] & 0x80u)) return false;
    }
    return true;
}

// Helper функция для вызова ESPB функций из JIT кода
// Сигнатура: void jit_call_espb_function(EspbInstance* instance, uint32_t local_func_idx, Value* v_regs)
// Примечание: local_func_idx - это локальный индекс (без учета импортов), как в инструкции CALL
void jit_call_espb_function(EspbInstance* instance, uint32_t local_func_idx, Value* v_regs) {
    if (!instance || !v_regs) {
        return;
    }
    
    // The compiled-JIT fast path does not need an ExecutionContext.
    // Keep the thread-local context lazy for interpreter/dispatcher fallback only.
    static __thread ExecutionContext* temp_exec_ctx = NULL;

    const EspbModule* module = instance->module;
    
    // Проверяем валидность локального индекса
    if (local_func_idx >= module->num_functions) {
        return;
    }
    
    // Преобразуем локальный индекс в глобальный (добавляем num_imported_funcs)
    uint32_t num_imported_funcs = module->num_imported_funcs;
    uint32_t global_func_idx = local_func_idx + num_imported_funcs;
    
    // Определяем сигнатуру функции
    uint16_t sig_idx = module->function_signature_indices[local_func_idx];
    EspbFuncSignature* sig = &module->signatures[sig_idx];
    uint8_t num_args = sig->num_params;
    if (num_args > 8) num_args = 8; // Ограничиваем первыми 8 аргументами


    EspbFunctionBody *callee_body = &((EspbModule*)module)->function_bodies[local_func_idx];
    
    // ИНТЕГРАЦИЯ HOT: Проверяем флаг HOT перед попыткой компиляции
    bool is_hot = (callee_body->header.flags & ESPB_FUNC_FLAG_HOT) != 0;
    
    if (!is_hot) {
        // Не-HOT функция - сразу вызываем через интерпретатор (не пытаемся компилировать)
        Value args[8];
        for (uint8_t i = 0; i < num_args; i++) {
            args[i] = v_regs[i];
        }
        
        Value result;
        memset(&result, 0, sizeof(result));
        if (!temp_exec_ctx) {
            temp_exec_ctx = init_execution_context();
            if (!temp_exec_ctx) {
                printf("[jit] ERROR: Failed to create ExecutionContext\n");
                return;
            }
        }
        espb_call_function(instance, temp_exec_ctx, global_func_idx, args, &result);
        
        if (sig->num_returns > 0) {
            v_regs[0] = result;
        }
        return;
    }
    
    // FAST PATH: если HOT функция уже JIT-скомпилирована, вызываем напрямую, минуя диспетчер
    if (callee_body->is_jit_compiled && callee_body->jit_code != NULL) {
        typedef void (*JitFunc)(EspbInstance*, Value*);
        JitFunc jit_func = (JitFunc)callee_body->jit_code;

        // Локальный регистровый фрейм для вызываемой функции (семантика CALL)
        // КРИТИЧНО: нельзя выделять 256 Value на каждый рекурсивный вызов (переполнит стек)
        const uint16_t declared_regs = callee_body->header.num_virtual_regs;
        const uint16_t max_used = (uint16_t)callee_body->header.max_reg_used + 1u;
        uint16_t needed_regs = declared_regs;
        if (needed_regs == 0 || needed_regs > 256) needed_regs = 256;
        if (max_used > needed_regs) needed_regs = max_used;

        // Verified mixed-I64 NO_SPILL leaf functions use only v0..v7; their
        // bytecode has no lowering temporaries or helper calls, so a 24-Value
        // compatibility frame is unnecessary for these direct JIT callees.
        const bool compact_no_spill_callee = callee_body->jit_compact_call_frame;
        if (!compact_no_spill_callee && needed_regs < 24u) needed_regs = 24u;

        // Fast-path frame: stack allocation avoids heap work on recursive calls.
        Value *callee_regs = (Value*)alloca((size_t)needed_regs * sizeof(Value));
        if (!callee_regs) {
            goto slow_path;
        }

        uint16_t zero_regs = needed_regs;
        if (zero_regs < num_args) zero_regs = num_args;
        if (zero_regs == 0) zero_regs = 1;

        // Argument registers are overwritten below; clear only the unused tail.
        for (uint8_t i = 0; i < num_args; i++) {
            callee_regs[i] = v_regs[i];
        }
        if (compact_no_spill_callee) {
            const uint8_t zero_mask = callee_body->jit_call_zero_mask;
            for (uint16_t i = num_args; i < zero_regs && i < 8; i++) {
                if (zero_mask & (UINT64_C(1) << i)) {
                    memset(&callee_regs[i], 0, sizeof(Value));
                }
            }
        } else if (zero_regs > num_args) {
            memset(callee_regs + num_args, 0,
                   (size_t)(zero_regs - num_args) * sizeof(Value));
        }


        jit_func(instance, callee_regs);


        if (sig->num_returns > 0) {
            v_regs[0] = callee_regs[0];
        }

        return;

slow_path:
        ;
    }

    // SLOW PATH: initialize fallback context only when the fast path was unavailable.
    if (!temp_exec_ctx) {
        temp_exec_ctx = init_execution_context();
        if (!temp_exec_ctx) {
            printf("[jit] ERROR: Failed to create ExecutionContext\n");
            return;
        }
    }

    // SLOW PATH: use dispatcher (compilation + call).
    Value args[8];
    for (uint8_t i = 0; i < num_args; i++) {
        args[i] = v_regs[i];
    }

    Value result;
    EspbResult call_res = espb_execute_function_jit_only(instance, temp_exec_ctx, global_func_idx, args, &result);
    if (call_res != ESPB_OK) {
        // Fallback на интерпретатор, если JIT не смог скомпилировать функцию
        printf("[jit] JIT failed for func_idx=%u (error %d), falling back to interpreter\n", global_func_idx, call_res);
        call_res = espb_execute_function(instance, temp_exec_ctx, global_func_idx, args, &result);
        if (call_res != ESPB_OK) {
            printf("[jit] ERROR: Interpreter also failed for func_idx=%u with error %d\n", global_func_idx, call_res);
            memset(&result, 0, sizeof(result));
        }
    }

    if (sig->num_returns > 0) {
        v_regs[0] = result;
    }
}

// ОТКАТ ОПТИМИЗАЦИИ #5: Регистровая оптимизация неэффективна
// 
// Проблема: Многие инструкции (ALLOCA, CALL_IMPORT, и др.) читают v_regs[] напрямую,
// поэтому мы ВСЕГДА должны держать актуальные данные в памяти. Это приводит к тому что:
// 1. Нужно всегда писать в v_regs[] (store)
// 2. Физические регистры дублируют данные
// 3. Получается БОЛЬШЕ операций вместо меньше!
//
// Результат: 5013 → 5048 циклов (хуже!)
//
// ВСЕ виртуальные регистры работают через память v_regs[]

// map_vreg_to_phys removed (peephole cache handles x5/x6 dynamically)

static inline void jit_icache_sync(void* addr, size_t size) {
    // Ensure generated code is visible to instruction fetch.
    esp_cache_msync(addr, size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_DIR_M2C);
}

static void emit_instr(JitContext* ctx, uint32_t instr) {
    if (ctx->offset + 4 > ctx->capacity) {
        printf("JIT ERROR: Buffer overflow at offset %zu!\n", ctx->offset);
        return;
    }
    
    // Валидация RISC-V инструкции
    uint32_t opcode = instr & 0x7F;
    
    // Проверяем что opcode валиден (должен быть одним из стандартных)
    bool valid = false;
    switch (opcode) {
        case 0b0110011: // R-type (ADD, SUB, MUL, DIV, etc.)
        case 0b0010011: // I-type (ADDI, SLLI, etc.)
        case 0b0000011: // Load
        case 0b0100011: // Store
        case 0b1100011: // Branch
        case 0b1101111: // JAL
        case 0b1100111: // JALR
        case 0b0110111: // LUI
        case 0b0010111: // AUIPC
        case 0b0101111: // AMO (Atomic Memory Operations)
            valid = true;
            break;
        default:
            if (instr == 0 || instr == 0xFFFFFFFF) {
                printf("JIT ERROR: Invalid instruction 0x%08x (opcode 0x%02x) at offset %zu\n", 
                       instr, opcode, ctx->offset);
            }
            break;
    }
    
    memcpy(ctx->buffer + ctx->offset, &instr, sizeof(instr));
    ctx->offset += sizeof(instr);
}

// ===== RVC (RISC-V Compressed) 16-bit instructions =====
// All ESP32 RISC-V chips support 'C' extension (RV32IMC/RV32IMAC)

static void emit_instr16(JitContext* ctx, uint16_t instr) {
    if (ctx->offset + 2 > ctx->capacity) {
        printf("JIT ERROR: Buffer overflow at offset %zu!\n", ctx->offset);
        return;
    }
    memcpy(ctx->buffer + ctx->offset, &instr, sizeof(instr));
    ctx->offset += sizeof(instr);
}

// c.li rd, imm - Load immediate [-32..31] into rd (rd != x0)
// Format: [15:13]=010 [12]=imm[5] [11:7]=rd [6:2]=imm[4:0] [1:0]=01
static inline void emit_c_li(JitContext* ctx, uint8_t rd, int8_t imm) {
    // imm is 6-bit signed [-32..31]
    uint16_t imm5 = (imm >> 5) & 1;         // bit 5 (sign extension)
    uint16_t imm4_0 = imm & 0x1F;           // bits 4:0
    uint16_t instr = (0b010 << 13) | (imm5 << 12) | (rd << 7) | (imm4_0 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.mv rd, rs2 - Move rs2 to rd (rd != x0, rs2 != x0)
// Format: [15:12]=1000 [11:7]=rd [6:2]=rs2 [1:0]=10
static inline void emit_c_mv(JitContext* ctx, uint8_t rd, uint8_t rs2) {
    uint16_t instr = (0b1000 << 12) | (rd << 7) | (rs2 << 2) | 0b10;
    emit_instr16(ctx, instr);
}

// c.addi rd, imm - Add immediate [-32..31] to rd (rd != x0, imm != 0)
// Format: [15:13]=000 [12]=imm[5] [11:7]=rd [6:2]=imm[4:0] [1:0]=01
static inline void emit_c_addi(JitContext* ctx, uint8_t rd, int8_t imm) {
    uint16_t imm5 = (imm >> 5) & 1;
    uint16_t imm4_0 = imm & 0x1F;
    uint16_t instr = (0b000 << 13) | (imm5 << 12) | (rd << 7) | (imm4_0 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.add rd, rs2 - Add rs2 to rd (rd != x0, rs2 != x0)  
// Format: [15:12]=1001 [11:7]=rd [6:2]=rs2 [1:0]=10
static inline void emit_c_add(JitContext* ctx, uint8_t rd, uint8_t rs2) {
    uint16_t instr = (0b1001 << 12) | (rd << 7) | (rs2 << 2) | 0b10;
    emit_instr16(ctx, instr);
}

// c.jr rs1 - Jump to address in rs1 (rs1 != x0)
// Format: [15:12]=1000 [11:7]=rs1 [6:2]=00000 [1:0]=10
static inline void emit_c_jr(JitContext* ctx, uint8_t rs1) {
    uint16_t instr = (0b1000 << 12) | (rs1 << 7) | (0 << 2) | 0b10;
    emit_instr16(ctx, instr);
}

// c.jalr rs1 - Jump and link to address in rs1 (rs1 != x0)
// Format: [15:12]=1001 [11:7]=rs1 [6:2]=00000 [1:0]=10
static inline void emit_c_jalr(JitContext* ctx, uint8_t rs1) {
    uint16_t instr = (0b1001 << 12) | (rs1 << 7) | (0 << 2) | 0b10;
    emit_instr16(ctx, instr);
}

// c.slli rd, shamt - Shift left logical immediate (rd != x0, shamt != 0)
// Format: [15:13]=000 [12]=shamt[5] [11:7]=rd [6:2]=shamt[4:0] [1:0]=10
static inline void emit_c_slli(JitContext* ctx, uint8_t rd, uint8_t shamt) {
    uint16_t shamt5 = (shamt >> 5) & 1;
    uint16_t shamt4_0 = shamt & 0x1F;
    uint16_t instr = (0b000 << 13) | (shamt5 << 12) | (rd << 7) | (shamt4_0 << 2) | 0b10;
    emit_instr16(ctx, instr);
}

// c.lui rd, imm - Load upper immediate (rd != x0, rd != x2, imm != 0)
// Format: [15:13]=011 [12]=imm[17] [11:7]=rd [6:2]=imm[16:12] [1:0]=01
// Note: imm is bits [17:12], scaled by 0x1000
static inline void emit_c_lui(JitContext* ctx, uint8_t rd, int8_t imm6) {
    // imm6 is 6-bit signed representing bits [17:12] of the immediate
    uint16_t imm17 = (imm6 >> 5) & 1;
    uint16_t imm16_12 = imm6 & 0x1F;
    uint16_t instr = (0b011 << 13) | (imm17 << 12) | (rd << 7) | (imm16_12 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.lwsp rd, offset(sp) - Load word from stack (rd != x0, offset is 6-bit scaled by 4)
// Format: [15:13]=010 [12]=offset[5] [11:7]=rd [6:4]=offset[4:2] [3:2]=offset[7:6] [1:0]=10
// Offset range: 0..252 (must be multiple of 4)
static inline void emit_c_lwsp(JitContext* ctx, uint8_t rd, uint8_t offset) {
    // offset bits: [5] [4:2] [7:6] -> scaled offset = offset * 4
    uint16_t off5 = (offset >> 5) & 1;
    uint16_t off4_2 = (offset >> 2) & 0x7;
    uint16_t off7_6 = (offset >> 6) & 0x3;
    uint16_t instr = (0b010 << 13) | (off5 << 12) | (rd << 7) | (off4_2 << 4) | (off7_6 << 2) | 0b10;
    emit_instr16(ctx, instr);
}

// c.swsp rs2, offset(sp) - Store word to stack (offset is 6-bit scaled by 4)
// Format: [15:13]=110 [12:9]=offset[5:2] [8:7]=offset[7:6] [6:2]=rs2 [1:0]=10
// Offset range: 0..252 (must be multiple of 4)
static inline void emit_c_swsp(JitContext* ctx, uint8_t rs2, uint8_t offset) {
    // offset bits: [5:2] [7:6]
    uint16_t off5_2 = (offset >> 2) & 0xF;
    uint16_t off7_6 = (offset >> 6) & 0x3;
    uint16_t instr = (0b110 << 13) | (off5_2 << 9) | (off7_6 << 7) | (rs2 << 2) | 0b10;
    emit_instr16(ctx, instr);
}

// c.lw rd', offset(rs1') - Load word (rd' and rs1' are x8-x15 only)
// Format: [15:13]=010 [12:10]=offset[5:3] [9:7]=rs1' [6:5]=offset[2|6] [4:2]=rd' [1:0]=00
// Offset range: 0..124 (must be multiple of 4)
static inline void emit_c_lw(JitContext* ctx, uint8_t rd_prime, uint8_t rs1_prime, uint8_t offset) {
    // rd_prime and rs1_prime are 3-bit (represent x8-x15)
    uint16_t off5_3 = (offset >> 3) & 0x7;
    uint16_t off2 = (offset >> 2) & 0x1;
    uint16_t off6 = (offset >> 6) & 0x1;
    uint16_t instr = (0b010 << 13) | (off5_3 << 10) | (rs1_prime << 7) | (off2 << 6) | (off6 << 5) | (rd_prime << 2) | 0b00;
    emit_instr16(ctx, instr);
}

// c.sw rs2', offset(rs1') - Store word (rs2' and rs1' are x8-x15 only)
// Format: [15:13]=110 [12:10]=offset[5:3] [9:7]=rs1' [6:5]=offset[2|6] [4:2]=rs2' [1:0]=00
// Offset range: 0..124 (must be multiple of 4)
static inline void emit_c_sw(JitContext* ctx, uint8_t rs2_prime, uint8_t rs1_prime, uint8_t offset) {
    uint16_t off5_3 = (offset >> 3) & 0x7;
    uint16_t off2 = (offset >> 2) & 0x1;
    uint16_t off6 = (offset >> 6) & 0x1;
    uint16_t instr = (0b110 << 13) | (off5_3 << 10) | (rs1_prime << 7) | (off2 << 6) | (off6 << 5) | (rs2_prime << 2) | 0b00;
    emit_instr16(ctx, instr);
}

// c.sub rd', rs2' - Subtract (rd' = rd' - rs2'), rd' and rs2' are x8-x15
// Format: [15:10]=100011 [9:7]=rd' [6:5]=00 [4:2]=rs2' [1:0]=01
static inline void emit_c_sub(JitContext* ctx, uint8_t rd_prime, uint8_t rs2_prime) {
    uint16_t instr = (0b100011 << 10) | (rd_prime << 7) | (0b00 << 5) | (rs2_prime << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.and rd', rs2' - AND (rd' = rd' & rs2'), rd' and rs2' are x8-x15
// Format: [15:10]=100011 [9:7]=rd' [6:5]=11 [4:2]=rs2' [1:0]=01
static inline void emit_c_and(JitContext* ctx, uint8_t rd_prime, uint8_t rs2_prime) {
    uint16_t instr = (0b100011 << 10) | (rd_prime << 7) | (0b11 << 5) | (rs2_prime << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.or rd', rs2' - OR (rd' = rd' | rs2'), rd' and rs2' are x8-x15
// Format: [15:10]=100011 [9:7]=rd' [6:5]=10 [4:2]=rs2' [1:0]=01
static inline void emit_c_or(JitContext* ctx, uint8_t rd_prime, uint8_t rs2_prime) {
    uint16_t instr = (0b100011 << 10) | (rd_prime << 7) | (0b10 << 5) | (rs2_prime << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.xor rd', rs2' - XOR (rd' = rd' ^ rs2'), rd' and rs2' are x8-x15
// Format: [15:10]=100011 [9:7]=rd' [6:5]=01 [4:2]=rs2' [1:0]=01
static inline void emit_c_xor(JitContext* ctx, uint8_t rd_prime, uint8_t rs2_prime) {
    uint16_t instr = (0b100011 << 10) | (rd_prime << 7) | (0b01 << 5) | (rs2_prime << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.srli rd', shamt - Shift right logical immediate (rd' is x8-x15)
// Format: [15:13]=100 [12]=shamt[5] [11:10]=00 [9:7]=rd' [6:2]=shamt[4:0] [1:0]=01
static inline void emit_c_srli(JitContext* ctx, uint8_t rd_prime, uint8_t shamt) {
    uint16_t shamt5 = (shamt >> 5) & 1;
    uint16_t shamt4_0 = shamt & 0x1F;
    uint16_t instr = (0b100 << 13) | (shamt5 << 12) | (0b00 << 10) | (rd_prime << 7) | (shamt4_0 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.srai rd', shamt - Shift right arithmetic immediate (rd' is x8-x15)
// Format: [15:13]=100 [12]=shamt[5] [11:10]=01 [9:7]=rd' [6:2]=shamt[4:0] [1:0]=01
static inline void emit_c_srai(JitContext* ctx, uint8_t rd_prime, uint8_t shamt) {
    uint16_t shamt5 = (shamt >> 5) & 1;
    uint16_t shamt4_0 = shamt & 0x1F;
    uint16_t instr = (0b100 << 13) | (shamt5 << 12) | (0b01 << 10) | (rd_prime << 7) | (shamt4_0 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.andi rd', imm - AND immediate (rd' is x8-x15, imm is 6-bit signed)
// Format: [15:13]=100 [12]=imm[5] [11:10]=10 [9:7]=rd' [6:2]=imm[4:0] [1:0]=01
static inline void emit_c_andi(JitContext* ctx, uint8_t rd_prime, int8_t imm) {
    uint16_t imm5 = (imm >> 5) & 1;
    uint16_t imm4_0 = imm & 0x1F;
    uint16_t instr = (0b100 << 13) | (imm5 << 12) | (0b10 << 10) | (rd_prime << 7) | (imm4_0 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.beqz rs1', offset - Branch if rs1' == 0 (rs1' is x8-x15)
// Format: [15:13]=110 [12:10]=offset[8|4:3] [9:7]=rs1' [6:2]=offset[7:6|2:1|5] [1:0]=01
// Offset range: -256..+254 (9-bit signed, scaled by 2)
static inline void emit_c_beqz(JitContext* ctx, uint8_t rs1_prime, int16_t offset) {
    uint16_t off8 = (offset >> 8) & 1;
    uint16_t off4_3 = (offset >> 3) & 0x3;
    uint16_t off7_6 = (offset >> 6) & 0x3;
    uint16_t off2_1 = (offset >> 1) & 0x3;
    uint16_t off5 = (offset >> 5) & 1;
    uint16_t instr = (0b110 << 13) | (off8 << 12) | (off4_3 << 10) | (rs1_prime << 7) | (off7_6 << 5) | (off2_1 << 3) | (off5 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.bnez rs1', offset - Branch if rs1' != 0 (rs1' is x8-x15)
// Format: [15:13]=111 [12:10]=offset[8|4:3] [9:7]=rs1' [6:2]=offset[7:6|2:1|5] [1:0]=01
static inline void emit_c_bnez(JitContext* ctx, uint8_t rs1_prime, int16_t offset) {
    uint16_t off8 = (offset >> 8) & 1;
    uint16_t off4_3 = (offset >> 3) & 0x3;
    uint16_t off7_6 = (offset >> 6) & 0x3;
    uint16_t off2_1 = (offset >> 1) & 0x3;
    uint16_t off5 = (offset >> 5) & 1;
    uint16_t instr = (0b111 << 13) | (off8 << 12) | (off4_3 << 10) | (rs1_prime << 7) | (off7_6 << 5) | (off2_1 << 3) | (off5 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// c.j offset - Unconditional jump (no link)
// Format: [15:13]=101 [12:2]=offset[11|4|9:8|10|6|7|3:1|5] [1:0]=01
// Offset range: -2048..+2046 (12-bit signed, scaled by 2)
static inline void emit_c_j(JitContext* ctx, int16_t offset) {
    uint16_t off11 = (offset >> 11) & 1;
    uint16_t off4 = (offset >> 4) & 1;
    uint16_t off9_8 = (offset >> 8) & 0x3;
    uint16_t off10 = (offset >> 10) & 1;
    uint16_t off6 = (offset >> 6) & 1;
    uint16_t off7 = (offset >> 7) & 1;
    uint16_t off3_1 = (offset >> 1) & 0x7;
    uint16_t off5 = (offset >> 5) & 1;
    uint16_t instr = (0b101 << 13) | (off11 << 12) | (off4 << 11) | (off9_8 << 9) | (off10 << 8) | (off6 << 7) | (off7 << 6) | (off3_1 << 3) | (off5 << 2) | 0b01;
    emit_instr16(ctx, instr);
}

// Helper: Check if offset fits c.beqz/c.bnez range (-256..+254)
static inline bool offset_fits_cb(int16_t offset) {
    return offset >= -256 && offset <= 254 && (offset & 1) == 0;
}

// Helper: Check if offset fits c.j range (-2048..+2046)
static inline bool offset_fits_cj(int16_t offset) {
    return offset >= -2048 && offset <= 2046 && (offset & 1) == 0;
}

// Helper: Check if immediate fits in 6-bit signed range [-32..31]
static inline bool imm_fits_6bit(int32_t imm) {
    return imm >= -32 && imm <= 31;
}

// Helper: Check if register is in compressed range x8-x15 (returns 3-bit encoding)
static inline bool reg_is_compressed(uint8_t reg, uint8_t* reg_prime) {
    if (reg >= 8 && reg <= 15) {
        *reg_prime = reg - 8;
        return true;
    }
    return false;
}

// Helper: Check if offset is valid for c.lwsp/c.swsp (0..252, multiple of 4)
static inline bool offset_fits_lwsp(uint32_t offset) {
    return (offset <= 252) && ((offset & 3) == 0);
}

// Helper: Check if offset is valid for c.lw/c.sw (0..124, multiple of 4)
static inline bool offset_fits_clw(uint32_t offset) {
    return (offset <= 124) && ((offset & 3) == 0);
}

// ===== End of RVC instructions =====

static void emit_addi_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, int16_t imm) {
    // Use compressed c.addi when: rd == rs1, rd != 0, imm != 0, and imm fits in 6 bits
    if (rd == rs1 && rd != 0 && imm != 0 && imm_fits_6bit(imm)) {
        emit_c_addi(ctx, rd, (int8_t)imm);
        return;
    }
    // Use compressed c.li when: rs1 == 0, rd != 0, and imm fits in 6 bits (load immediate)
    if (rs1 == 0 && rd != 0 && imm_fits_6bit(imm)) {
        emit_c_li(ctx, rd, (int8_t)imm);
        return;
    }
    // Fall back to regular 32-bit addi
    uint32_t imm_bits = ((uint32_t)imm & 0xFFF) << 20;
    emit_instr(ctx, imm_bits | (rs1 << 15) | (0b000 << 12) | (rd << 7) | 0b0010011);
}

// Forward declarations for large offset helpers
static void emit_lui_phys(JitContext* ctx, uint8_t rd, uint32_t imm);
static void emit_add_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2);

static void emit_sw_phys(JitContext* ctx, uint8_t rs2, int16_t offset, uint8_t rs1) {
    if (offset < -2048 || offset > 2047) {
        uint32_t abs_off = (offset < 0) ? -offset : offset;
        emit_lui_phys(ctx, 28, (abs_off + 0x800) & 0xFFFFF000);
        emit_addi_phys(ctx, 28, 28, (int16_t)(abs_off & 0xFFF));
        if (offset < 0) { emit_instr(ctx, (0x40 << 25) | (28 << 20) | (0 << 15) | (0 << 12) | (28 << 7) | 0b0110011); }
        emit_add_phys(ctx, 28, rs1, 28);
        emit_instr(ctx, (0 << 25) | (rs2 << 20) | (28 << 15) | (0b010 << 12) | (0 << 7) | 0b0100011);
        return;
    }
    // Try compressed c.swsp when storing to stack pointer (sp = x2)
    if (rs1 == 2 && offset >= 0 && offset_fits_lwsp((uint32_t)offset)) {
        emit_c_swsp(ctx, rs2, (uint8_t)offset);
        return;
    }
    // Try compressed c.sw when both registers are x8-x15 and offset fits
    uint8_t rs2_prime, rs1_prime;
    if (offset >= 0 && reg_is_compressed(rs2, &rs2_prime) && reg_is_compressed(rs1, &rs1_prime) && offset_fits_clw((uint32_t)offset)) {
        emit_c_sw(ctx, rs2_prime, rs1_prime, (uint8_t)offset);
        return;
    }
    // Fall back to regular 32-bit sw
    uint32_t off = (uint32_t)offset & 0xFFF;
    uint32_t imm11_5 = (off >> 5) & 0x7F;
    uint32_t imm4_0 = off & 0x1F;
    emit_instr(ctx, (imm11_5 << 25) | (rs2 << 20) | (rs1 << 15) | (0b010 << 12) | (imm4_0 << 7) | 0b0100011);
}

static void emit_sb_phys(JitContext* ctx, uint8_t rs2, int16_t offset, uint8_t rs1) {
    uint32_t off = (uint32_t)offset & 0xFFF;
    uint32_t imm11_5 = (off >> 5) & 0x7F;
    uint32_t imm4_0 = off & 0x1F;
    emit_instr(ctx, (imm11_5 << 25) | (rs2 << 20) | (rs1 << 15) | (0b000 << 12) | (imm4_0 << 7) | 0b0100011);
}

static void emit_lw_phys(JitContext* ctx, uint8_t rd, int16_t offset, uint8_t rs1) {
    if (offset < -2048 || offset > 2047) {
        uint32_t abs_off = (offset < 0) ? -offset : offset;
        emit_lui_phys(ctx, 28, (abs_off + 0x800) & 0xFFFFF000);
        emit_addi_phys(ctx, 28, 28, (int16_t)(abs_off & 0xFFF));
        if (offset < 0) { emit_instr(ctx, (0x40 << 25) | (28 << 20) | (0 << 15) | (0 << 12) | (28 << 7) | 0b0110011); }
        emit_add_phys(ctx, 28, rs1, 28);
        emit_instr(ctx, (0 << 20) | (28 << 15) | (0b010 << 12) | (rd << 7) | 0b0000011);
        return;
    }
    // Try compressed c.lwsp when loading from stack pointer (sp = x2)
    if (rs1 == 2 && rd != 0 && offset >= 0 && offset_fits_lwsp((uint32_t)offset)) {
        emit_c_lwsp(ctx, rd, (uint8_t)offset);
        return;
    }
    // Try compressed c.lw when both registers are x8-x15 and offset fits
    uint8_t rd_prime, rs1_prime;
    if (offset >= 0 && reg_is_compressed(rd, &rd_prime) && reg_is_compressed(rs1, &rs1_prime) && offset_fits_clw((uint32_t)offset)) {
        emit_c_lw(ctx, rd_prime, rs1_prime, (uint8_t)offset);
        return;
    }
    // Fall back to regular 32-bit lw
    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
    emit_instr(ctx, imm_bits | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0000011);
}

static void emit_sd_phys(JitContext* ctx, uint8_t rs2, int16_t offset, uint8_t rs1) {
    uint32_t off = (uint32_t)offset & 0xFFF;
    uint32_t imm11_5 = (off >> 5) & 0x7F;
    uint32_t imm4_0 = off & 0x1F;
    emit_instr(ctx, (imm11_5 << 25) | (rs2 << 20) | (rs1 << 15) | (0b011 << 12) | (imm4_0 << 7) | 0b0100011);
}

static void emit_ld_phys(JitContext* ctx, uint8_t rd, int16_t offset, uint8_t rs1) {
    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
    emit_instr(ctx, imm_bits | (rs1 << 15) | (0b011 << 12) | (rd << 7) | 0b0000011);
}

static void emit_lui_phys(JitContext* ctx, uint8_t rd, uint32_t imm) {
    // c.lui can load imm[17:12] into rd (scaled by 0x1000)
    // Effective range: imm in [-131072, 131071] * 0x1000, excluding 0
    // Check if imm[31:18] and imm[11:0] are all zeros or all ones (sign extended)
    // and imm != 0, rd != 0, rd != 2 (sp)
    uint32_t upper = imm >> 12;  // bits [31:12]
    if (rd != 0 && rd != 2 && upper != 0) {
        // c.lui uses 6-bit signed immediate for bits [17:12]
        // Check if upper fits in 6-bit signed: [-32..31] but != 0
        int32_t imm6 = (int32_t)upper;
        if (imm6 >= -32 && imm6 <= 31 && imm6 != 0) {
            emit_c_lui(ctx, rd, (int8_t)imm6);
            return;
        }
    }
    emit_instr(ctx, (imm & 0xFFFFF000) | (rd << 7) | 0b0110111);
}

static void emit_jalr_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, int16_t imm) {
    // Use compressed c.jr when: rd == 0, imm == 0, rs1 != 0 (just jump, no link)
    if (rd == 0 && imm == 0 && rs1 != 0) {
        emit_c_jr(ctx, rs1);
        return;
    }
    // Use compressed c.jalr when: rd == 1 (ra), imm == 0, rs1 != 0 (jump and link to ra)
    if (rd == 1 && imm == 0 && rs1 != 0) {
        emit_c_jalr(ctx, rs1);
        return;
    }
    uint32_t imm_bits = ((uint32_t)imm & 0xFFF) << 20;
    emit_instr(ctx, imm_bits | (rs1 << 15) | (0b000 << 12) | (rd << 7) | 0b1100111);
}

static void emit_call_helper(JitContext* ctx, uintptr_t func_addr) {
    // NOTE: s1(x9) and s2(x18) are callee-saved by ABI, so helper should preserve them.
    // We rely on this instead of manually saving/restoring, which was causing issues.

#ifdef JIT_STATS
    ctx->helper_call_count++;
#endif

#ifdef HOST_JIT_DEBUG
    if (getenv("ESPB_JIT_TRACE_HELPERS")) {
        fprintf(stderr, "[HELPER-CALL] func_off=%zu addr=%p\n",
                ctx->offset, (void *)func_addr);
    }
#endif

    // Fast path: PC-relative auipc+jalr (2 instructions) if reachable.
    // Fallback: absolute lui+addi+jalr (3 instructions).
    uintptr_t call_pc = (uintptr_t)(ctx->buffer + ctx->offset);
    int64_t rel = (int64_t)func_addr - (int64_t)call_pc;

    if (rel > (int64_t)INT32_MAX || rel < (int64_t)INT32_MIN) {
#ifdef JIT_STATS
        ctx->helper_call_fallback_abs_count++;
#endif
        uint32_t hi20 = (uint32_t)((func_addr + 0x800) >> 12);
        uint32_t lo12 = (uint32_t)(func_addr & 0xFFF);
        emit_instr(ctx, (hi20 << 12) | (5 << 7) | 0x37); // lui t0
        emit_instr(ctx, (lo12 << 20) | (5 << 15) | (0x0 << 12) | (5 << 7) | 0x13); // addi t0,t0,lo12
        emit_jalr_phys(ctx, 1, 5, 0);
        // Fall through to restore s1/s2
    }
    else {
        int64_t hi20 = (rel + 0x800) >> 12;
        int64_t lo12 = rel - (hi20 << 12);
        uint32_t auipc_imm = ((uint32_t)hi20 & 0xFFFFF) << 12;
        emit_instr(ctx, auipc_imm | (5u << 7) | 0b0010111);
        emit_jalr_phys(ctx, 1, 5, (int16_t)lo12);
    }

    // s1/s2 preserved by callee (ABI), no need to restore
}


static void emit_add_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    // Use compressed c.mv when: rs1 == 0 (move rs2 to rd), rd != 0, rs2 != 0
    if (rs1 == 0 && rd != 0 && rs2 != 0) {
        emit_c_mv(ctx, rd, rs2);
        return;
    }
    // Use compressed c.mv when: rs2 == 0 (move rs1 to rd), rd != 0, rs1 != 0
    if (rs2 == 0 && rd != 0 && rs1 != 0) {
        emit_c_mv(ctx, rd, rs1);
        return;
    }
    // Use compressed c.add when: rd == rs1, rd != 0, rs2 != 0
    if (rd == rs1 && rd != 0 && rs2 != 0) {
        emit_c_add(ctx, rd, rs2);
        return;
    }
    // ADD rd, rs1, rs2: opcode=0110011, funct3=000, funct7=0000000
    emit_instr(ctx, (0b0000000 << 25) | (rs2 << 20) | (rs1 << 15) | (0b000 << 12) | (rd << 7) | 0b0110011);
}

static void emit_sub_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    // Use compressed c.sub when: rd == rs1, both rd and rs2 are x8-x15
    uint8_t rd_prime, rs2_prime;
    if (rd == rs1 && reg_is_compressed(rd, &rd_prime) && reg_is_compressed(rs2, &rs2_prime)) {
        emit_c_sub(ctx, rd_prime, rs2_prime);
        return;
    }
    // SUB rd, rs1, rs2: opcode=0110011, funct3=000, funct7=0100000
    emit_instr(ctx, (0b0100000 << 25) | (rs2 << 20) | (rs1 << 15) | (0b000 << 12) | (rd << 7) | 0b0110011);
}

static void emit_beq_phys(JitContext* ctx, uint8_t rs1, uint8_t rs2, int16_t offset) {
    // BEQ rs1, rs2, offset: opcode=1100011, funct3=000
    uint32_t imm = (uint32_t)offset & 0x1FFE;
    uint32_t imm12 = (imm >> 12) & 0x1;
    uint32_t imm11 = (imm >> 11) & 0x1;
    uint32_t imm10_5 = (imm >> 5) & 0x3F;
    uint32_t imm4_1 = (imm >> 1) & 0xF;
    
    emit_instr(ctx, (imm12 << 31) | (imm10_5 << 25) | (rs2 << 20) | (rs1 << 15) | 
               (0b000 << 12) | (imm4_1 << 8) | (imm11 << 7) | 0b1100011);
}

static uint32_t encode_branch_instr(uint8_t funct3, uint8_t rs1, uint8_t rs2, int16_t offset) {
    // Branch: opcode=1100011
    // offset must be 13-bit signed, multiple of 2
    uint32_t imm = (uint32_t)offset & 0x1FFE;
    uint32_t imm12 = (imm >> 12) & 0x1;
    uint32_t imm11 = (imm >> 11) & 0x1;
    uint32_t imm10_5 = (imm >> 5) & 0x3F;
    uint32_t imm4_1 = (imm >> 1) & 0xF;
    return (imm12 << 31) | (imm10_5 << 25) | (rs2 << 20) | (rs1 << 15) |
           ((uint32_t)funct3 << 12) | (imm4_1 << 8) | (imm11 << 7) | 0b1100011;
}

static void emit_bne_phys(JitContext* ctx, uint8_t rs1, uint8_t rs2, int16_t offset) {
    // BNE: funct3=001
    emit_instr(ctx, encode_branch_instr(0b001, rs1, rs2, offset));
}

static void emit_bltu_phys(JitContext* ctx, uint8_t rs1, uint8_t rs2, int16_t offset) {
    // BLTU: funct3=110
    emit_instr(ctx, encode_branch_instr(0b110, rs1, rs2, offset));
}

// SLLI: Shift Left Logical Immediate
static void emit_slli_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t shamt) {
    // Use compressed c.slli when: rd == rs1, rd != 0, shamt != 0, shamt < 32
    if (rd == rs1 && rd != 0 && shamt != 0 && shamt < 32) {
        emit_c_slli(ctx, rd, shamt);
        return;
    }
    // SLLI rd, rs1, shamt: opcode=0010011, funct3=001, imm[11:5]=0000000, imm[4:0]=shamt
    uint32_t imm = (shamt & 0x1F);  // 5-bit shift amount for RV32
    emit_instr(ctx, (0b0000000 << 25) | (imm << 20) | (rs1 << 15) | (0b001 << 12) | (rd << 7) | 0b0010011);
}

// SRLI: Shift Right Logical Immediate
static void emit_srli_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t shamt) {
    // Use compressed c.srli when: rd == rs1, rd is x8-x15, shamt != 0, shamt < 32
    uint8_t rd_prime;
    if (rd == rs1 && shamt != 0 && shamt < 32 && reg_is_compressed(rd, &rd_prime)) {
        emit_c_srli(ctx, rd_prime, shamt);
        return;
    }
    // SRLI rd, rs1, shamt: opcode=0010011, funct3=101, imm[11:5]=0000000
    uint32_t imm = (shamt & 0x1F);
    emit_instr(ctx, (0b0000000 << 25) | (imm << 20) | (rs1 << 15) | (0b101 << 12) | (rd << 7) | 0b0010011);
}

// SRAI: Shift Right Arithmetic Immediate
static void emit_srai_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t shamt) {
    // Use compressed c.srai when: rd == rs1, rd is x8-x15, shamt != 0, shamt < 32
    uint8_t rd_prime;
    if (rd == rs1 && shamt != 0 && shamt < 32 && reg_is_compressed(rd, &rd_prime)) {
        emit_c_srai(ctx, rd_prime, shamt);
        return;
    }
    // SRAI rd, rs1, shamt: opcode=0010011, funct3=101, imm[11:5]=0100000
    uint32_t imm = (shamt & 0x1F);
    emit_instr(ctx, (0b0100000 << 25) | (imm << 20) | (rs1 << 15) | (0b101 << 12) | (rd << 7) | 0b0010011);
}

// SLL: Shift Left Logical (register)
static void emit_sll_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    // SLL rd, rs1, rs2: opcode=0110011, funct3=001, funct7=0000000
    emit_instr(ctx, (0b0000000 << 25) | (rs2 << 20) | (rs1 << 15) | (0b001 << 12) | (rd << 7) | 0b0110011);
}

// SRL: Shift Right Logical (register)
static void emit_srl_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    // SRL rd, rs1, rs2: opcode=0110011, funct3=101, funct7=0000000
    emit_instr(ctx, (0b0000000 << 25) | (rs2 << 20) | (rs1 << 15) | (0b101 << 12) | (rd << 7) | 0b0110011);
}

// SRA: Shift Right Arithmetic (register)
static void emit_sra_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    // SRA rd, rs1, rs2: opcode=0110011, funct3=101, funct7=0100000
    emit_instr(ctx, (0b0100000 << 25) | (rs2 << 20) | (rs1 << 15) | (0b101 << 12) | (rd << 7) | 0b0110011);
}

// AND: Bitwise AND
static void emit_and_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    // Use compressed c.and when: rd == rs1, both rd and rs2 are x8-x15
    uint8_t rd_prime, rs2_prime;
    if (rd == rs1 && reg_is_compressed(rd, &rd_prime) && reg_is_compressed(rs2, &rs2_prime)) {
        emit_c_and(ctx, rd_prime, rs2_prime);
        return;
    }
    // AND rd, rs1, rs2: opcode=0110011, funct3=111, funct7=0000000
    emit_instr(ctx, (0b0000000 << 25) | (rs2 << 20) | (rs1 << 15) | (0b111 << 12) | (rd << 7) | 0b0110011);
}

// OR: Bitwise OR
static void emit_or_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    // Use compressed c.or when: rd == rs1, both rd and rs2 are x8-x15
    uint8_t rd_prime, rs2_prime;
    if (rd == rs1 && reg_is_compressed(rd, &rd_prime) && reg_is_compressed(rs2, &rs2_prime)) {
        emit_c_or(ctx, rd_prime, rs2_prime);
        return;
    }
    // OR rd, rs1, rs2: opcode=0110011, funct3=110, funct7=0000000
    emit_instr(ctx, (0b0000000 << 25) | (rs2 << 20) | (rs1 << 15) | (0b110 << 12) | (rd << 7) | 0b0110011);
}

// SLTU: Set Less Than Unsigned
static void emit_sltu_phys(JitContext* ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    // SLTU rd, rs1, rs2: opcode=0110011, funct3=011, funct7=0000000
    emit_instr(ctx, (0b0000000 << 25) | (rs2 << 20) | (rs1 << 15) | (0b011 << 12) | (rd << 7) | 0b0110011);
}

// LHU: Load Halfword Unsigned
static void emit_lhu_phys(JitContext* ctx, uint8_t rd, int16_t offset, uint8_t rs1) {
    // LHU rd, offset(rs1): opcode=0000011, funct3=101
    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
    emit_instr(ctx, imm_bits | (rs1 << 15) | (0b101 << 12) | (rd << 7) | 0b0000011);
}

// AMOADD.W: Atomic Memory Operation - Add Word
static void emit_amoadd_w_phys(JitContext* ctx, uint8_t rd, uint8_t rs2, uint8_t rs1) {
    // AMOADD.W rd, rs2, (rs1): opcode=0101111, funct3=010, funct5=00000, aq=1, rl=1 (SEQ_CST)
    emit_instr(ctx, (0b00000 << 27) | (1 << 26) | (1 << 25) | (rs2 << 20) | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0101111);
}

// AMOSUB.W: Atomic Memory Operation - Sub Word
static void emit_amosub_w_phys(JitContext* ctx, uint8_t rd, uint8_t rs2, uint8_t rs1) {
    // funct5=00001 for SUB
    emit_instr(ctx, (0b00001 << 27) | (1 << 26) | (1 << 25) | (rs2 << 20) | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0101111);
}

// AMOAND.W: Atomic Memory Operation - And Word
static void emit_amoand_w_phys(JitContext* ctx, uint8_t rd, uint8_t rs2, uint8_t rs1) {
    // funct5=01100 for AND
    emit_instr(ctx, (0b01100 << 27) | (1 << 26) | (1 << 25) | (rs2 << 20) | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0101111);
}

// AMOOR.W: Atomic Memory Operation - Or Word
static void emit_amoor_w_phys(JitContext* ctx, uint8_t rd, uint8_t rs2, uint8_t rs1) {
    // funct5=01000 for OR
    emit_instr(ctx, (0b01000 << 27) | (1 << 26) | (1 << 25) | (rs2 << 20) | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0101111);
}

// AMOXOR.W: Atomic Memory Operation - Xor Word
static void emit_amoxor_w_phys(JitContext* ctx, uint8_t rd, uint8_t rs2, uint8_t rs1) {
    // funct5=00100 for XOR
    emit_instr(ctx, (0b00100 << 27) | (1 << 26) | (1 << 25) | (rs2 << 20) | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0101111);
}

// AMOSWAP.W: Atomic Memory Operation - Swap Word (Exchange)
static void emit_amoswap_w_phys(JitContext* ctx, uint8_t rd, uint8_t rs2, uint8_t rs1) {
    // funct5=00001 for SWAP
    emit_instr(ctx, (0b00001 << 27) | (1 << 26) | (1 << 25) | (rs2 << 20) | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0101111);
}

// LR.W: Load Reserved Word
static void emit_lr_w_phys(JitContext* ctx, uint8_t rd, uint8_t rs1) {
    // LR.W rd, (rs1): funct5=00010, aq=1, rl=1 for SEQ_CST
    emit_instr(ctx, (0b00010 << 27) | (1 << 26) | (1 << 25) | (0 << 20) | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0101111);
}

// SC.W: Store Conditional Word
static void emit_sc_w_phys(JitContext* ctx, uint8_t rd, uint8_t rs2, uint8_t rs1) {
    // SC.W rd, rs2, (rs1): funct5=00011, aq=1, rl=1 for SEQ_CST
    emit_instr(ctx, (0b00011 << 27) | (1 << 26) | (1 << 25) | (rs2 << 20) | (rs1 << 15) | (0b010 << 12) | (rd << 7) | 0b0101111);
}

// NOTE: JAL encoding helper is used for BR patching.
static uint32_t encode_jal_instr(uint8_t rd, int32_t offset) {
    // JAL rd, offset: opcode=1101111
    // offset в формате 21-bit signed, кратен 2
    uint32_t imm = (uint32_t)offset & 0x1FFFFE;
    uint32_t imm20 = (imm >> 20) & 0x1;
    uint32_t imm19_12 = (imm >> 12) & 0xFF;
    uint32_t imm11 = (imm >> 11) & 0x1;
    uint32_t imm10_1 = (imm >> 1) & 0x3FF;
    return (imm20 << 31) | (imm10_1 << 21) | (imm11 << 20) | (imm19_12 << 12) | (rd << 7) | 0b1101111;
}

static void emit_jal_phys(JitContext* ctx, uint8_t rd, int32_t offset) {
    emit_instr(ctx, encode_jal_instr(rd, offset));
}

// Функции для работы с метками и patchpoints
static void jit_context_init(JitContext* ctx, uint8_t* buffer, size_t capacity) {
    ctx->buffer = buffer;
    ctx->capacity = capacity;
    ctx->offset = 0;
    ctx->patchpoints = NULL;
    ctx->num_patchpoints = 0;
    ctx->patchpoints_capacity = 0;
    ctx->labels = NULL;
    ctx->num_labels = 0;
    ctx->labels_capacity = 0;

#ifdef JIT_STATS
    ctx->helper_call_count = 0;
    ctx->helper_call_fallback_abs_count = 0;
#endif

    ctx->last_cmp_result_reg = 0xFF;
    ctx->last_cmp_in_t0 = false;
}

static void jit_context_add_label(JitContext* ctx, size_t bytecode_offset) {
    // Bytecode is emitted in increasing offset order. Duplicate labels, if any,
    // can only be the most recently added label.
    if (ctx->num_labels != 0) {
        JitLabel* last = &ctx->labels[ctx->num_labels - 1];
        if (last->bytecode_offset == bytecode_offset) {
            last->native_offset = ctx->offset;
            return;
        }
    }

    // Добавляем новую метку
    if (ctx->num_labels >= ctx->labels_capacity) {
        size_t new_capacity = ctx->labels_capacity == 0 ? 16 : ctx->labels_capacity * 2;
        JitLabel* new_labels = (JitLabel*)realloc(ctx->labels, new_capacity * sizeof(JitLabel));
        if (!new_labels) return;
        ctx->labels = new_labels;
        ctx->labels_capacity = new_capacity;
    }
    
    ctx->labels[ctx->num_labels].bytecode_offset = bytecode_offset;
    ctx->labels[ctx->num_labels].native_offset = ctx->offset;
    ctx->num_labels++;
}

static size_t jit_context_find_label(JitContext* ctx, size_t bytecode_offset) {
    // Labels are kept sorted by bytecode offset as the emitter walks forward.
    size_t lo = 0;
    size_t hi = ctx->num_labels;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        size_t offset = ctx->labels[mid].bytecode_offset;
        if (offset < bytecode_offset) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < ctx->num_labels &&
        ctx->labels[lo].bytecode_offset == bytecode_offset) {
        return ctx->labels[lo].native_offset;
    }
    return SIZE_MAX; // Не найдено
}

static void jit_context_add_patchpoint(JitContext* ctx, size_t patch_location,
                                       size_t source_bytecode_offset, 
                                       size_t target_bytecode_offset, bool is_conditional, 
                                       uint8_t condition_reg) {
    if (ctx->num_patchpoints >= ctx->patchpoints_capacity) {
        size_t new_capacity = ctx->patchpoints_capacity == 0 ? 16 : ctx->patchpoints_capacity * 2;
        JitPatchpoint* new_patchpoints = (JitPatchpoint*)realloc(ctx->patchpoints, 
                                                                 new_capacity * sizeof(JitPatchpoint));
        if (!new_patchpoints) return;
        ctx->patchpoints = new_patchpoints;
        ctx->patchpoints_capacity = new_capacity;
    }
    
    ctx->patchpoints[ctx->num_patchpoints].patch_location = patch_location;
    ctx->patchpoints[ctx->num_patchpoints].source_bytecode_offset = source_bytecode_offset;
    ctx->patchpoints[ctx->num_patchpoints].target_bytecode_offset = target_bytecode_offset;
    ctx->patchpoints[ctx->num_patchpoints].is_conditional = is_conditional;
    ctx->patchpoints[ctx->num_patchpoints].condition_reg = condition_reg;
    ctx->num_patchpoints++;
}

/* removed: helper stub table experiment (kept auipc+jalr path) */
#if 0
static void jit_context_emit_helper_stubs_and_patch(JitContext* ctx) {
    // Emit stubs at the end of generated function code, then patch all JAL callsites.
    // Stub layout (RV32) - must preserve caller's ra across helper call.
    // We cannot keep it in t-regs because helper call clobbers caller-saved regs.
    // Use stack (keep 16-byte alignment):
    //   addi  sp, sp, -16
    //   sw    ra, 12(sp)
    //   auipc t0, hi20(target - pc)
    //   jalr  ra, t0, lo12
    //   lw    ra, 12(sp)
    //   addi  sp, sp, 16
    //   ret (jalr x0, ra, 0)

    // 1) Emit stubs
    for (size_t i = 0; i < ctx->num_helper_stubs; i++) {
        ctx->helper_stubs[i].stub_native_offset = ctx->offset;

        uintptr_t stub_pc = (uintptr_t)(ctx->buffer + ctx->offset);
        int64_t rel = (int64_t)ctx->helper_stubs[i].func_addr - (int64_t)stub_pc;

        // Preserve caller ra on stack, keep 16-byte alignment
        emit_addi_phys(ctx, 2, 2, -16);
        emit_sw_phys(ctx, 1, 12, 2);

        // Prefer PC-relative (auipc+jalr). If out-of-range, fall back to absolute (lui+addi+jalr).
        if (rel > (int64_t)INT32_MAX || rel < (int64_t)INT32_MIN) {
            uint32_t hi20 = (uint32_t)((ctx->helper_stubs[i].func_addr + 0x800) >> 12);
            uint32_t lo12 = (uint32_t)(ctx->helper_stubs[i].func_addr & 0xFFF);
            emit_instr(ctx, (hi20 << 12) | (5 << 7) | 0x37); // lui t0
            emit_instr(ctx, (lo12 << 20) | (5 << 15) | (0x0 << 12) | (5 << 7) | 0x13); // addi t0,t0,lo12
            emit_jalr_phys(ctx, 1, 5, 0);
        } else {
            int64_t hi20 = (rel + 0x800) >> 12;
            int64_t lo12 = rel - (hi20 << 12);
            uint32_t auipc_imm = ((uint32_t)hi20 & 0xFFFFF) << 12;
            emit_instr(ctx, auipc_imm | (5u << 7) | 0b0010111); // auipc t0, hi20
            emit_jalr_phys(ctx, 1, 5, (int16_t)lo12);
        }

        // Restore caller ra and stack
        emit_lw_phys(ctx, 1, 12, 2);
        emit_addi_phys(ctx, 2, 2, 16);

        // ret
        emit_jalr_phys(ctx, 0, 1, 0);
    }

    // 2) Patch callsites
    for (size_t c = 0; c < ctx->num_helper_call_sites; c++) {
        uintptr_t target = ctx->helper_call_sites[c].func_addr;
        size_t target_stub_off = SIZE_MAX;
        for (size_t i = 0; i < ctx->num_helper_stubs; i++) {
            if (ctx->helper_stubs[i].func_addr == target) {
                target_stub_off = ctx->helper_stubs[i].stub_native_offset;
                break;
            }
        }
        if (target_stub_off == SIZE_MAX) continue;

        size_t call_loc = ctx->helper_call_sites[c].patch_location;
        int32_t jal_off = (int32_t)(target_stub_off - call_loc);

        // JAL range is ±1 MiB (21-bit signed, *2). If too far, keep old placeholder (will crash).
        // Given we emit stubs at end, should fit for typical functions.
        if (jal_off < -1048576 || jal_off >= 1048576) {
            printf("[jit] ERROR: helper stub JAL out of range (off=%ld)\n", (long)jal_off);
            continue;
        }

        uint32_t new_instr = encode_jal_instr(1, jal_off);
        memcpy(ctx->buffer + call_loc, &new_instr, sizeof(new_instr));
    }
}
#endif

static void jit_context_patch_branches(JitContext* ctx, const uint8_t* bytecode, size_t bytecode_size) {
    // Проходим по всем patchpoints и фиксируем переходы
    for (size_t i = 0; i < ctx->num_patchpoints; i++) {
        JitPatchpoint* pp = &ctx->patchpoints[i];
        
        // target_bytecode_offset уже содержит вычисленный целевой offset в байт-коде
        size_t target_bytecode = pp->target_bytecode_offset;
        if (target_bytecode >= bytecode_size) {
            printf("[jit] ERROR: Branch target out of bounds (target=%zu, size=%zu) at native offset %zu\n", 
                   target_bytecode, bytecode_size, pp->patch_location);
            // Patch with EBREAK to crash instead of infinite loop
            uint32_t ebreak_instr = 0x00100073; 
            memcpy(ctx->buffer + pp->patch_location, &ebreak_instr, sizeof(ebreak_instr));
            continue;
        }
        
        // Находим нативную позицию цели
        size_t target_native = jit_context_find_label(ctx, target_bytecode);
        if (target_native == SIZE_MAX) {
            printf("[jit] ERROR: Label not found for bytecode offset %zu (source=%zu) at native offset %zu\n", 
                   target_bytecode, pp->source_bytecode_offset, pp->patch_location);
            // DEBUG: Dump all existing labels to find what's missing
            printf("[jit] DEBUG: Total labels: %zu, bytecode_size: %zu\n", ctx->num_labels, bytecode_size);
            printf("[jit] DEBUG: Existing labels around target:\n");
            for (size_t j = 0; j < ctx->num_labels; j++) {
                if (ctx->labels[j].bytecode_offset >= target_bytecode - 20 && 
                    ctx->labels[j].bytecode_offset <= target_bytecode + 20) {
                    printf("[jit] DEBUG:   label[%zu]: bytecode_offset=%zu, native_offset=%zu%s\n",
                           j, ctx->labels[j].bytecode_offset, ctx->labels[j].native_offset,
                           ctx->labels[j].bytecode_offset == target_bytecode ? " <-- TARGET" : "");
                }
            }
            // Also show what opcode is at target position in bytecode
            if (target_bytecode < bytecode_size) {
                printf("[jit] DEBUG: Opcode at target offset %zu: 0x%02X\n", 
                       target_bytecode, bytecode[target_bytecode]);
            }
            // Patch with EBREAK to crash instead of infinite loop
            uint32_t ebreak_instr = 0x00100073;
            memcpy(ctx->buffer + pp->patch_location, &ebreak_instr, sizeof(ebreak_instr));
            continue;
        }
        
        // Вычисляем смещение от текущей позиции (patch_location указывает на инструкцию перехода)
        int32_t offset = (int32_t)(target_native - pp->patch_location);
        
        if (pp->is_conditional) {
            // BR_IF: нужно пропатчить BNE инструкцию
            // Проверяем, что offset помещается в 13 бит
            if (offset >= -4096 && offset < 4096) {
                // Пересчитываем BNE с правильным offset
                uint32_t imm = (uint32_t)offset & 0x1FFE;
                uint32_t imm12 = (imm >> 12) & 0x1;
                uint32_t imm11 = (imm >> 11) & 0x1;
                uint32_t imm10_5 = (imm >> 5) & 0x3F;
                uint32_t imm4_1 = (imm >> 1) & 0xF;
                
                // Читаем текущую инструкцию для получения rs1 и rs2
                uint32_t old_instr;
                memcpy(&old_instr, ctx->buffer + pp->patch_location, sizeof(old_instr));
                uint8_t rs1 = (old_instr >> 15) & 0x1F;
                uint8_t rs2 = (old_instr >> 20) & 0x1F;
                uint8_t funct3 = (old_instr >> 12) & 0x07;
                
                uint32_t new_instr = (imm12 << 31) | (imm10_5 << 25) | (rs2 << 20) | 
                                    (rs1 << 15) | ((uint32_t)funct3 << 12) | (imm4_1 << 8) |
                                    (imm11 << 7) | 0b1100011;
                memcpy(ctx->buffer + pp->patch_location, &new_instr, sizeof(new_instr));
            } else {
                printf("[jit] ERROR: Conditional branch offset too large: %ld at native offset %zu\n", (long)offset, pp->patch_location);
                // Patch with EBREAK
                uint32_t ebreak_instr = 0x00100073;
                memcpy(ctx->buffer + pp->patch_location, &ebreak_instr, sizeof(ebreak_instr));
            }
        } else {
            // BR: нужно пропатчить JAL инструкцию
            if (offset >= -1048576 && offset < 1048576) {
                // Пересчитываем JAL с правильным offset
                uint32_t imm = (uint32_t)offset & 0x1FFFFE;
                uint32_t imm20 = (imm >> 20) & 0x1;
                uint32_t imm19_12 = (imm >> 12) & 0xFF;
                uint32_t imm11 = (imm >> 11) & 0x1;
                uint32_t imm10_1 = (imm >> 1) & 0x3FF;
                
                // Читаем текущую инструкцию для получения rd
                uint32_t old_instr;
                memcpy(&old_instr, ctx->buffer + pp->patch_location, sizeof(old_instr));
                uint8_t rd = (old_instr >> 7) & 0x1F;
                
                uint32_t new_instr = (imm20 << 31) | (imm10_1 << 21) | (imm11 << 20) | 
                                    (imm19_12 << 12) | (rd << 7) | 0b1101111;
                memcpy(ctx->buffer + pp->patch_location, &new_instr, sizeof(new_instr));
            } else {
                printf("[jit] ERROR: Unconditional branch offset too large: %ld at native offset %zu\n", (long)offset, pp->patch_location);
                // Patch with EBREAK
                uint32_t ebreak_instr = 0x00100073;
                memcpy(ctx->buffer + pp->patch_location, &ebreak_instr, sizeof(ebreak_instr));
            }
        }
    }
}

static void jit_context_free(JitContext* ctx) {
    if (ctx->patchpoints) {
        free(ctx->patchpoints);
        ctx->patchpoints = NULL;
    }
    if (ctx->labels) {
        free(ctx->labels);
        ctx->labels = NULL;
    }
}

/*
 * General SSA-based native RV32IMC compiler pass.
 * Decodes bytecode into CFG basic blocks, constructs pruned SSA, computes
 * liveness-extended sub-slot live intervals across loops and branches,
 * allocates directly to RV32C-friendly physical registers (plus callee-saved
 * registers and stack spill slots when pressure requires), resolves PHI edge
 * parallel copies (including critical-edge splitting for BR_IF), fuses
 * single-use CMP + BR_IF, and emits compact RV32IMC code.
 */
enum {
    RISCV_SSA_MAX_INSNS = 256,
    RISCV_SSA_MAX_BLOCKS = 64,
    RISCV_SSA_MAX_REGS = 64,
    RISCV_SSA_MAX_VALUES = 512,
    RISCV_SSA_MAX_PHIS = 256,
    RISCV_SSA_MAX_PHI_INPUTS = 512,
    RISCV_SSA_MAX_FRONTIER = 256,
    RISCV_SSA_MAX_PATCHES = 512,
    RISCV_SSA_MAX_MOVES = 64
};

typedef struct {
    EspbJitIRBuildWorkspace ws;
    EspbJitAnalysisInsn insns[RISCV_SSA_MAX_INSNS];
    EspbJitIRBlock blocks[RISCV_SSA_MAX_BLOCKS];
    uint8_t reachable_insns[32], leaders[32], initialized[32];
    uint8_t phi_queued[RISCV_SSA_MAX_BLOCKS], processed[RISCV_SSA_MAX_BLOCKS];
    uint16_t queue[RISCV_SSA_MAX_INSNS], insn_to_block[RISCV_SSA_MAX_INSNS];
    uint16_t idom[RISCV_SSA_MAX_BLOCKS];
    uint8_t cfg_visited[RISCV_SSA_MAX_BLOCKS], cfg_stack_edge[RISCV_SSA_MAX_BLOCKS];
    uint16_t cfg_stack[RISCV_SSA_MAX_BLOCKS], cfg_postorder[RISCV_SSA_MAX_BLOCKS];
    uint16_t rpo_index[RISCV_SSA_MAX_BLOCKS];
    EspbJitRegMask def_mask[RISCV_SSA_MAX_BLOCKS], phi_mask[RISCV_SSA_MAX_BLOCKS];
    uint16_t phi_worklist[RISCV_SSA_MAX_BLOCKS];
    uint16_t phi_regs[RISCV_SSA_MAX_BLOCKS * RISCV_SSA_MAX_REGS];
    uint16_t current[RISCV_SSA_MAX_REGS];
    uint16_t out_values[RISCV_SSA_MAX_BLOCKS * RISCV_SSA_MAX_REGS];
    uint32_t frontier_offsets[RISCV_SSA_MAX_BLOCKS + 1u];
    uint32_t frontier_cursor[RISCV_SSA_MAX_BLOCKS];
    uint16_t frontier_blocks[RISCV_SSA_MAX_FRONTIER];
    uint16_t frontier_marks[RISCV_SSA_MAX_BLOCKS];
    EspbJitRegMask use_masks[RISCV_SSA_MAX_BLOCKS], live_in_masks[RISCV_SSA_MAX_BLOCKS];
    EspbJitIRInsn ir_insns[RISCV_SSA_MAX_INSNS];
    EspbJitIRInsnSemantics semantics[RISCV_SSA_MAX_INSNS];
    EspbJitIRPhi phis[RISCV_SSA_MAX_PHIS];
    EspbJitIRPhiInput phi_inputs[RISCV_SSA_MAX_PHI_INPUTS];
    EspbJitIRValue values[RISCV_SSA_MAX_VALUES];
    uint8_t register_types[RISCV_SSA_MAX_REGS], register_widths[RISCV_SSA_MAX_REGS];
    uint32_t block_positions[RISCV_SSA_MAX_BLOCKS];
    EspbJitIRLiveInterval intervals[RISCV_SSA_MAX_VALUES];
    uint16_t order[RISCV_SSA_MAX_VALUES], active[RISCV_SSA_MAX_VALUES];
    uint16_t spill_slots[RISCV_SSA_MAX_VALUES];
    uint8_t physical_lo[RISCV_SSA_MAX_VALUES], physical_hi[RISCV_SSA_MAX_VALUES];
    uint8_t crosses_call[RISCV_SSA_MAX_VALUES];
    uint16_t use_counts[RISCV_SSA_MAX_VALUES];
    uint64_t in_mask[RISCV_SSA_MAX_INSNS];
    uint32_t block_native_off[RISCV_SSA_MAX_BLOCKS];
    struct {
        uint32_t patch_off;
        uint16_t target_block; /* UINT16_MAX = shared epilogue */
        uint8_t is_cond;
        uint8_t funct3;
        uint8_t rs1;
        uint8_t rs2;
    } patches[RISCV_SSA_MAX_PATCHES];
    uint16_t patch_count;
    uint8_t has_call;
    uint16_t direct_call_sites;
} RiscvSsaCompileScratch;

typedef struct {
    uint8_t is_spill;
    uint8_t phys_reg;
    uint16_t spill_off;
} RiscvSsaLoc;

typedef struct {
    RiscvSsaLoc dst;
    RiscvSsaLoc src;
} RiscvSsaMove;

static inline bool ssa_loc_eq(RiscvSsaLoc a, RiscvSsaLoc b) {
    if (a.is_spill != b.is_spill) return false;
    return a.is_spill ? (a.spill_off == b.spill_off) : (a.phys_reg == b.phys_reg);
}

static void ssa_emit_li32(JitContext *ctx, uint8_t rd, int32_t imm) {
    if (imm >= -2048 && imm < 2048) {
        emit_addi_phys(ctx, rd, 0, (int16_t)imm);
    } else {
        uint32_t hi = ((uint32_t)imm + 0x800u) & 0xFFFFF000u;
        int16_t lo = (int16_t)((uint32_t)imm - hi);
        emit_lui_phys(ctx, rd, hi);
        if (lo != 0) emit_addi_phys(ctx, rd, rd, lo);
    }
}

static void ssa_emit_xor(JitContext *ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    uint8_t rd_p, rs2_p;
    if (rd == rs1 && reg_is_compressed(rd, &rd_p) && reg_is_compressed(rs2, &rs2_p)) {
        emit_c_xor(ctx, rd_p, rs2_p);
        return;
    }
    emit_instr(ctx, ((uint32_t)rs2 << 20) | ((uint32_t)rs1 << 15) | (0b100u << 12) | ((uint32_t)rd << 7) | 0b0110011u);
}

static void ssa_emit_slt(JitContext *ctx, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    emit_instr(ctx, ((uint32_t)rs2 << 20) | ((uint32_t)rs1 << 15) | (0b010u << 12) | ((uint32_t)rd << 7) | 0b0110011u);
}

static void ssa_emit_sltiu(JitContext *ctx, uint8_t rd, uint8_t rs1, int16_t imm12) {
    uint32_t imm_bits = ((uint32_t)imm12 & 0xFFFu) << 20;
    emit_instr(ctx, imm_bits | ((uint32_t)rs1 << 15) | (0b011u << 12) | ((uint32_t)rd << 7) | 0b0010011u);
}

static void ssa_emit_andi(JitContext *ctx, uint8_t rd, uint8_t rs1, int8_t imm) {
    uint8_t rd_p;
    if (rd == rs1 && reg_is_compressed(rd, &rd_p) && imm_fits_6bit(imm)) {
        emit_c_andi(ctx, rd_p, imm);
        return;
    }
    uint32_t imm_bits = ((uint32_t)(int32_t)imm & 0xFFFu) << 20;
    emit_instr(ctx, imm_bits | ((uint32_t)rs1 << 15) | (0b111u << 12) | ((uint32_t)rd << 7) | 0b0010011u);
}

static void ssa_emit_ori(JitContext *ctx, uint8_t rd, uint8_t rs1, int16_t imm) {
    uint32_t imm_bits = ((uint32_t)(int32_t)imm & 0xFFFu) << 20;
    emit_instr(ctx, imm_bits | ((uint32_t)rs1 << 15) | (0b110u << 12) | ((uint32_t)rd << 7) | 0b0010011u);
}

static void ssa_emit_xori(JitContext *ctx, uint8_t rd, uint8_t rs1, int16_t imm) {
    uint32_t imm_bits = ((uint32_t)(int32_t)imm & 0xFFFu) << 20;
    emit_instr(ctx, imm_bits | ((uint32_t)rs1 << 15) | (0b100u << 12) | ((uint32_t)rd << 7) | 0b0010011u);
}

static void ssa_emit_shift_reg(JitContext *ctx, uint8_t funct3, uint8_t funct7,
                               uint8_t rd, uint8_t rs1, uint8_t rs2) {
    emit_instr(ctx, ((uint32_t)funct7 << 25) | ((uint32_t)rs2 << 20) |
               ((uint32_t)rs1 << 15) | ((uint32_t)funct3 << 12) |
               ((uint32_t)rd << 7) | 0b0110011u);
}

static void ssa_emit_m_ext(JitContext *ctx, uint8_t funct3,
                           uint8_t rd, uint8_t rs1, uint8_t rs2) {
    emit_instr(ctx, (0x01u << 25) | ((uint32_t)rs2 << 20) |
               ((uint32_t)rs1 << 15) | ((uint32_t)funct3 << 12) |
               ((uint32_t)rd << 7) | 0b0110011u);
}

/* Uses scratch t2 (x7) when |offset| > 2047; never touches t3 (x28). */
static void ssa_emit_mem_load(JitContext *ctx, uint8_t funct3,
                              uint8_t rd, uint8_t base, int16_t off) {
    if (funct3 == 2u && off >= -2048 && off <= 2047) {
        emit_lw_phys(ctx, rd, off, base);
        return;
    }
    if (off >= -2048 && off <= 2047) {
        uint32_t imm_bits = ((uint32_t)(int32_t)off & 0xFFFu) << 20;
        emit_instr(ctx, imm_bits | ((uint32_t)base << 15) | ((uint32_t)funct3 << 12) |
                   ((uint32_t)rd << 7) | 0b0000011u);
        return;
    }
    ssa_emit_li32(ctx, 7, (int32_t)off);
    emit_add_phys(ctx, 7, base, 7);
    if (funct3 == 2u) emit_lw_phys(ctx, rd, 0, 7);
    else emit_instr(ctx, ((uint32_t)7u << 15) | ((uint32_t)funct3 << 12) | ((uint32_t)rd << 7) | 0b0000011u);
}

static void ssa_emit_mem_store(JitContext *ctx, uint8_t funct3,
                               uint8_t val, uint8_t base, int16_t off) {
    if (funct3 == 2u && off >= -2048 && off <= 2047) {
        emit_sw_phys(ctx, val, off, base);
        return;
    }
    if (off >= -2048 && off <= 2047) {
        uint32_t uoff = (uint32_t)(int32_t)off & 0xFFFu;
        uint32_t imm11_5 = (uoff >> 5) & 0x7Fu;
        uint32_t imm4_0 = uoff & 0x1Fu;
        emit_instr(ctx, (imm11_5 << 25) | ((uint32_t)val << 20) | ((uint32_t)base << 15) |
                   ((uint32_t)funct3 << 12) | (imm4_0 << 7) | 0b0100011u);
        return;
    }
    ssa_emit_li32(ctx, 7, (int32_t)off);
    emit_add_phys(ctx, 7, base, 7);
    if (funct3 == 2u) {
        emit_sw_phys(ctx, val, 0, 7);
    } else {
        emit_instr(ctx, ((uint32_t)val << 20) | ((uint32_t)7u << 15) |
                   ((uint32_t)funct3 << 12) | 0b0100011u);
    }
}

static RiscvSsaLoc ssa_val_loc(const RiscvSsaCompileScratch *sc, uint16_t v, bool hi) {
    if (sc->physical_lo[v] != ESPB_RISCV_SSA_NO_PHYS) {
        uint8_t reg = hi ? sc->physical_hi[v] : sc->physical_lo[v];
        return (RiscvSsaLoc){0u, reg, 0u};
    }
    return (RiscvSsaLoc){1u, 0u, (uint16_t)(sc->spill_slots[v] * 8u + (hi ? 4u : 0u))};
}

static void ssa_emit_move_loc(JitContext *ctx, RiscvSsaLoc dst, RiscvSsaLoc src) {
    if (ssa_loc_eq(dst, src)) return;
    if (!dst.is_spill && !src.is_spill) {
        emit_addi_phys(ctx, dst.phys_reg, src.phys_reg, 0);
    } else if (!dst.is_spill && src.is_spill) {
        emit_lw_phys(ctx, dst.phys_reg, (int16_t)src.spill_off, 2);
    } else if (dst.is_spill && !src.is_spill) {
        emit_sw_phys(ctx, src.phys_reg, (int16_t)dst.spill_off, 2);
    } else {
        emit_lw_phys(ctx, 6, (int16_t)src.spill_off, 2);
        emit_sw_phys(ctx, 6, (int16_t)dst.spill_off, 2);
    }
}

static uint16_t ssa_collect_edge_moves(const RiscvSsaCompileScratch *sc,
                                       const EspbJitIR *ir,
                                       uint16_t pred, uint16_t succ,
                                       RiscvSsaMove *moves) {
    if (succ >= ir->block_count) return 0u;
    const EspbJitIRBlock *sb = &ir->blocks[succ];
    uint16_t count = 0u;
    for (uint16_t p = 0; p < sb->phi_count; ++p) {
        const EspbJitIRPhi *phi = &ir->phis[sb->first_phi + p];
        uint16_t src_val = ESPB_JIT_IR_NO_VALUE;
        for (uint16_t k = 0; k < phi->input_count; ++k) {
            if (ir->phi_inputs[phi->first_input + k].pred == pred) {
                src_val = ir->phi_inputs[phi->first_input + k].value;
                break;
            }
        }
        if (src_val == ESPB_JIT_IR_NO_VALUE || src_val == phi->result) continue;
        RiscvSsaLoc dst_lo = ssa_val_loc(sc, phi->result, false);
        RiscvSsaLoc src_lo = ssa_val_loc(sc, src_val, false);
        if (!ssa_loc_eq(dst_lo, src_lo) && count < RISCV_SSA_MAX_MOVES)
            moves[count++] = (RiscvSsaMove){dst_lo, src_lo};
        if (sc->intervals[phi->result].width == 64u) {
            RiscvSsaLoc dst_hi = ssa_val_loc(sc, phi->result, true);
            RiscvSsaLoc src_hi = ssa_val_loc(sc, src_val, true);
            if (!ssa_loc_eq(dst_hi, src_hi) && count < RISCV_SSA_MAX_MOVES)
                moves[count++] = (RiscvSsaMove){dst_hi, src_hi};
        }
    }
    return count;
}

static void ssa_emit_parallel_moves(JitContext *ctx, RiscvSsaMove *moves, uint16_t move_count) {
    while (move_count > 0u) {
        int ready_idx = -1;
        for (uint16_t i = 0; i < move_count; ++i) {
            bool read_later = false;
            for (uint16_t j = 0; j < move_count; ++j) {
                if (ssa_loc_eq(moves[i].dst, moves[j].src)) {
                    read_later = true;
                    break;
                }
            }
            if (!read_later) {
                ready_idx = (int)i;
                break;
            }
        }
        if (ready_idx >= 0) {
            ssa_emit_move_loc(ctx, moves[ready_idx].dst, moves[ready_idx].src);
            moves[ready_idx] = moves[--move_count];
        } else {
            /* Break cycle with reserved scratch t0 (x5). */
            const RiscvSsaLoc temp = {0u, 5u, 0u};
            const RiscvSsaLoc saved = moves[0].src;
            ssa_emit_move_loc(ctx, temp, saved);
            for (uint16_t j = 0; j < move_count; ++j) {
                if (ssa_loc_eq(moves[j].src, saved)) moves[j].src = temp;
            }
        }
    }
}

static uint8_t ssa_read_lo(JitContext *ctx, const RiscvSsaCompileScratch *sc,
                           uint16_t v, uint8_t scratch_reg) {
    if (sc->physical_lo[v] != ESPB_RISCV_SSA_NO_PHYS) return sc->physical_lo[v];
    emit_lw_phys(ctx, scratch_reg, (int16_t)(sc->spill_slots[v] * 8u), 2);
    return scratch_reg;
}

static uint8_t ssa_read_hi(JitContext *ctx, const RiscvSsaCompileScratch *sc,
                           uint16_t v, uint8_t scratch_reg) {
    if (sc->physical_lo[v] != ESPB_RISCV_SSA_NO_PHYS) return sc->physical_hi[v];
    emit_lw_phys(ctx, scratch_reg, (int16_t)(sc->spill_slots[v] * 8u + 4u), 2);
    return scratch_reg;
}

static uint8_t ssa_dest_lo(const RiscvSsaCompileScratch *sc, uint16_t v, uint8_t scratch_reg) {
    return (sc->physical_lo[v] != ESPB_RISCV_SSA_NO_PHYS) ? sc->physical_lo[v] : scratch_reg;
}

static uint8_t ssa_dest_hi(const RiscvSsaCompileScratch *sc, uint16_t v, uint8_t scratch_reg) {
    return (sc->physical_lo[v] != ESPB_RISCV_SSA_NO_PHYS) ? sc->physical_hi[v] : scratch_reg;
}

static void ssa_commit_lo(JitContext *ctx, const RiscvSsaCompileScratch *sc,
                          uint16_t v, uint8_t reg) {
    if (sc->physical_lo[v] == ESPB_RISCV_SSA_NO_PHYS) {
        emit_sw_phys(ctx, reg, (int16_t)(sc->spill_slots[v] * 8u), 2);
    } else if (sc->physical_lo[v] != reg) {
        emit_addi_phys(ctx, sc->physical_lo[v], reg, 0);
    }
}

static void ssa_commit_hi(JitContext *ctx, const RiscvSsaCompileScratch *sc,
                          uint16_t v, uint8_t reg) {
    if (sc->physical_lo[v] == ESPB_RISCV_SSA_NO_PHYS) {
        emit_sw_phys(ctx, reg, (int16_t)(sc->spill_slots[v] * 8u + 4u), 2);
    } else if (sc->physical_hi[v] != reg) {
        emit_addi_phys(ctx, sc->physical_hi[v], reg, 0);
    }
}

static bool ssa_add_patch(RiscvSsaCompileScratch *sc, uint32_t patch_off,
                          uint16_t target_block, uint8_t is_cond,
                          uint8_t funct3, uint8_t rs1, uint8_t rs2) {
    if (sc->patch_count >= RISCV_SSA_MAX_PATCHES) return false;
    sc->patches[sc->patch_count].patch_off = patch_off;
    sc->patches[sc->patch_count].target_block = target_block;
    sc->patches[sc->patch_count].is_cond = is_cond;
    sc->patches[sc->patch_count].funct3 = funct3;
    sc->patches[sc->patch_count].rs1 = rs1;
    sc->patches[sc->patch_count].rs2 = rs2;
    sc->patch_count++;
    return true;
}

static void ssa_emit_mul_imm32(JitContext *ctx, uint8_t pd, uint8_t p1, int8_t imm) {
    if (imm == 0) {
        emit_addi_phys(ctx, pd, 0, 0);
        return;
    }
    if (imm == 1) {
        if (pd != p1) emit_addi_phys(ctx, pd, p1, 0);
        return;
    }
    if (imm == -1) {
        emit_sub_phys(ctx, pd, 0, p1);
        return;
    }
    if (imm > 1 && (((uint32_t)imm & ((uint32_t)imm - 1u)) == 0u)) {
        uint8_t k = 0;
        uint32_t v = (uint32_t)imm;
        while ((v >>= 1u) != 0u) ++k;
        emit_slli_phys(ctx, pd, p1, k);
        return;
    }
    if (imm < -1) {
        uint32_t u = (uint32_t)(-(int32_t)imm);
        if ((u & (u - 1u)) == 0u) {
            uint8_t k = 0;
            while ((u >>= 1u) != 0u) ++k;
            emit_slli_phys(ctx, pd, p1, k);
            emit_sub_phys(ctx, pd, 0, pd);
            return;
        }
    }
    if (imm == 3 || imm == 5 || imm == 9) {
        uint8_t k = (imm == 3) ? 1u : ((imm == 5) ? 2u : 3u);
        emit_slli_phys(ctx, 7, p1, k);
        emit_add_phys(ctx, pd, 7, p1);
        return;
    }
    if (imm == 7 || imm == 15 || imm == 31) {
        uint8_t k = (imm == 7) ? 3u : ((imm == 15) ? 4u : 5u);
        emit_slli_phys(ctx, 7, p1, k);
        emit_sub_phys(ctx, pd, 7, p1);
        return;
    }
    emit_addi_phys(ctx, 7, 0, imm);
    ssa_emit_m_ext(ctx, 0u, pd, p1, 7u);
}

static bool ssa_cmp_branch_params(uint8_t cmp_op, uint8_t p1, uint8_t p2,
                                  uint8_t *out_funct3, uint8_t *out_lhs, uint8_t *out_rhs) {
    switch (cmp_op) {
        case 0xC0u: *out_funct3 = 0b000u; *out_lhs = p1; *out_rhs = p2; return true; /* EQ */
        case 0xC1u: *out_funct3 = 0b001u; *out_lhs = p1; *out_rhs = p2; return true; /* NE */
        case 0xC2u: *out_funct3 = 0b100u; *out_lhs = p1; *out_rhs = p2; return true; /* LTS */
        case 0xC3u: *out_funct3 = 0b100u; *out_lhs = p2; *out_rhs = p1; return true; /* GTS: p2 < p1 */
        case 0xC4u: *out_funct3 = 0b101u; *out_lhs = p2; *out_rhs = p1; return true; /* LES: p2 >= p1 */
        case 0xC5u: *out_funct3 = 0b101u; *out_lhs = p1; *out_rhs = p2; return true; /* GES */
        case 0xC6u: *out_funct3 = 0b110u; *out_lhs = p1; *out_rhs = p2; return true; /* LTU */
        case 0xC7u: *out_funct3 = 0b110u; *out_lhs = p2; *out_rhs = p1; return true; /* GTU: p2 <u p1 */
        case 0xC8u: *out_funct3 = 0b111u; *out_lhs = p2; *out_rhs = p1; return true; /* LEU: p2 >=u p1 */
        case 0xC9u: *out_funct3 = 0b111u; *out_lhs = p1; *out_rhs = p2; return true; /* GEU */
        default: return false;
    }
}

#define RISCV_SSA_REJECT() do { RISCV_JIT_LOGD("[SSA-REJECT] func=%u line=%u\n", (unsigned)func_idx, (unsigned)__LINE__); return false; } while (0)

/*
 * Opcodes whose RV32 SSA lowering emits a real machine call. The shared
 * conservative classifier also marks inline LOAD/STORE/LDC lowerings as
 * potential calls; using it here would force every live value into
 * callee-saved registers. Extend this predicate together with the emitter.
 */
static bool riscv_ssa_opcode_may_call(uint8_t opcode) {
    switch (opcode) {
        case 0x0A: /* CALL: generic jit_call_espb_function helper */
        case 0x1E: /* LD_GLOBAL: espb_jit_ld_global helper */
        case 0x1F: /* ST_GLOBAL: espb_jit_st_global helper */
        case 0x8F: /* ALLOCA: espb_jit_alloca_ex_return_regs helper */
        case 0x33: case 0x34: /* DIVS/REMS.I64: division helpers */
        case 0x36: case 0x37: /* DIVU/REMU.I64: division helpers */
        case 0x53: case 0x54: /* DIVS/DIVU.I64.IMM8: division helpers */
        case 0x55: case 0x56: /* REMS/REMU.I64.IMM8: division helpers */
            return true;
        default:
            return false;
    }
}

static bool jit_riscv_try_compile_ssa_native(
    EspbInstance *instance, uint32_t func_idx, const EspbFunctionBody *body,
    JitContext *ctx, uint8_t *exec_buffer, uint8_t num_args, uint8_t num_returns) {
    (void)func_idx;
    if (!instance || !body || !body->code || !ctx || !exec_buffer) RISCV_SSA_REJECT();
    if (body->code_size == 0u || body->code_size > 2048u) RISCV_SSA_REJECT();
    if (body->header.frame_size != 0u || body->header.max_reg_used >= RISCV_SSA_MAX_REGS ||
        num_args > RISCV_SSA_MAX_REGS) RISCV_SSA_REJECT();

    uint8_t reg_count = (uint8_t)(body->header.max_reg_used + 1u);
    if (num_args > reg_count) reg_count = num_args;
    if (reg_count == 0u || reg_count > RISCV_SSA_MAX_REGS) RISCV_SSA_REJECT();
    const uint8_t max_reg_used = (uint8_t)(reg_count - 1u);

    RiscvSsaCompileScratch *sc = (RiscvSsaCompileScratch *)heap_caps_calloc(
        1u, sizeof(*sc), MALLOC_CAP_8BIT);
    if (!sc) RISCV_SSA_REJECT();

    /* 1. Decode bytecode into EspbJitAnalysisInsn records. */
    uint16_t insn_count = 0u;
    const uint8_t *pc = body->code;
    const uint8_t *const end = body->code + body->code_size;
    while (pc < end) {
        if (insn_count >= RISCV_SSA_MAX_INSNS) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
        EspbJitAnalysisInsn *in = &sc->insns[insn_count++];
        memset(in, 0, sizeof(*in));
        in->offset = (uint16_t)(pc - body->code);
        in->decoded.target_index = -1;
        const uint8_t op = *pc++;
        in->decoded.opcode = op;
        uint8_t rd = 0, r1 = 0, r2 = 0, r3 = 0;
        int16_t rel = 0;
        switch (op) {
            case 0x00:
            case 0x01:
                break;
            case 0x0F:
                in->read_mask |= 0x0001u;
                in->decoded.operand_reg[0] = 0u;
                in->decoded.operand_count = 1u;
                in->high_read_mask |= 0x01u;
                in->decoded.branch_kind = 3u;
                break;
            case 0x02:
                if ((size_t)(end - pc) < 2u) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                memcpy(&rel, pc, sizeof(rel));
                pc += 2;
                in->decoded.branch_kind = 1u;
                break;
            case 0x03:
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                r1 = *pc++;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                memcpy(&rel, pc, sizeof(rel));
                pc += 2;
                in->decoded.branch_kind = 2u;
                break;
            case 0x04: { /* BR_TABLE Ridx(u8), count(u16), [(count+1) x i16], last = default */
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                const uint8_t ridx = pc[0];
                uint16_t num_targets;
                memcpy(&num_targets, pc + 1u, sizeof(num_targets));
                if (num_targets > ESPB_JIT_IR_MAX_BRANCH_TARGETS) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                if ((size_t)(end - pc) < 3u + (size_t)num_targets * 2u + 2u) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                in->read_mask |= (UINT64_C(1) << ridx);
                in->decoded.operand_reg[0] = ridx;
                in->decoded.operand_count = 1u;
                in->decoded.branch_kind = ESPB_JIT_IR_BRANCH_KIND_TABLE;
                in->decoded.branch_target_count = (uint8_t)num_targets;
                /* Case/default byte offsets resolve to instruction indices in
                   the dedicated pass below, from the bytecode stream. */
                pc += 3u + (size_t)num_targets * 2u + 2u;
                break;
            }
            case 0x10:
            case 0x11:
            case 0x12:
            case 0x2E:
            case 0x92: case 0x93: case 0x94: case 0x95:
            case 0x96: case 0x97: case 0x99:
            case 0x9C: case 0x9D: case 0x9F:
            case 0xBC: case 0xBD:
                if ((size_t)(end - pc) < 2u || pc[0] > max_reg_used || pc[1] > max_reg_used) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                break;
            case 0x13:
            case 0x3E:
                if ((size_t)(end - pc) < 2u || pc[0] > max_reg_used || pc[1] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->high_read_mask |= (UINT64_C(1) << r1);
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r1));
                break;
            case 0x1E: { /* LD_GLOBAL Rd(u8), global_idx(u16) */
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                sc->has_call = 1u;
                rd = *pc++;
                in->decoded.result_reg[0] = rd;
                in->write_mask |= (UINT64_C(1) << rd);
                /* Globals are stored as full 64-bit Values. */
                in->i64_mask |= (UINT64_C(1) << rd);
                pc += 2;
                break;
            }
            case 0x1F: { /* ST_GLOBAL global_idx(u16), Rs(u8) */
                if ((size_t)(end - pc) < 3u || pc[2] > max_reg_used) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                sc->has_call = 1u;
                r1 = pc[2];
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                pc += 3;
                break;
            }
            case 0x90: /* TRUNC.I64.I32 Rd, Rs */
                if ((size_t)(end - pc) < 2u || pc[0] > max_reg_used || pc[1] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->high_read_mask |= (UINT64_C(1) << r1);
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= (UINT64_C(1) << r1);
                break;
            case 0x98:
            case 0x9B:
            case 0x9E:
            case 0xA0:
            case 0xA1: /* I32 -> I64 */
                if ((size_t)(end - pc) < 2u || pc[0] > max_reg_used || pc[1] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= (UINT64_C(1) << rd);
                break;
            case 0x16: /* LDC.I16.IMM Rd, imm16 */
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                rd = *pc++; pc += 2;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                break;
            case 0x18: /* LDC.I32.IMM Rd, imm32 */
            case 0x1C: /* LDC.PTR.IMM Rd, ptr32 */
                if ((size_t)(end - pc) < 5u || pc[0] > max_reg_used) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                rd = *pc++; pc += 4;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                break;
            case 0x19: /* LDC.I64.IMM Rd, imm64 */
                if ((size_t)(end - pc) < 9u || pc[0] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; pc += 8;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= (UINT64_C(1) << rd);
                break;
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
            case 0x26: case 0x27: case 0x28: case 0x29: case 0x2A:
            case 0x2B: case 0x2C: case 0x2D:
            case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4:
            case 0xC5: case 0xC6: case 0xC7: case 0xC8: case 0xC9:
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used ||
                    pc[1] > max_reg_used || pc[2] > max_reg_used) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; r2 = *pc++;
                in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_reg[1] = r2;
                in->decoded.operand_count = 2u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                break;
            case 0x30: case 0x31: case 0x32: case 0x38: case 0x39: case 0x3A:
            case 0x3B: case 0x3C: case 0x3D:
            case 0x33: case 0x34: case 0x36: case 0x37:
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used ||
                    pc[1] > max_reg_used || pc[2] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; r2 = *pc++;
                in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_reg[1] = r2;
                in->decoded.operand_count = 2u;
                in->high_read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                /* DIV/REM lowerings route through 64-bit division helpers. */
                if (op == 0x33u || op == 0x34u || op == 0x36u || op == 0x37u)
                    sc->has_call = 1u;
                break;
            case 0xCA: case 0xCB:
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used ||
                    pc[1] > max_reg_used || pc[2] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; r2 = *pc++;
                in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_reg[1] = r2;
                in->decoded.operand_count = 2u;
                in->high_read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                break;
            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44:
            case 0x45: case 0x46: case 0x47: case 0x48: case 0x49:
            case 0x4A: case 0x4B:
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used || pc[1] > max_reg_used) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; pc++;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                break;
            case 0x50: case 0x51: case 0x52: case 0x58:
            case 0x53: case 0x54: case 0x55: case 0x56:
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used || pc[1] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; pc++;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->high_read_mask |= (UINT64_C(1) << r1);
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r1));
                /* DIV/REM lowerings route through 64-bit division helpers. */
                if (op == 0x53u || op == 0x54u || op == 0x55u || op == 0x56u)
                    sc->has_call = 1u;
                break;
            case 0x80: case 0x81: case 0x82: case 0x83:
            case 0x84: case 0x88: case 0x89:
                if ((size_t)(end - pc) < 4u || pc[0] > max_reg_used || pc[1] > max_reg_used) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; pc += 2;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                break;
            case 0x85: /* LOAD.I64 */
                if ((size_t)(end - pc) < 4u || pc[0] > max_reg_used || pc[1] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; pc += 2;
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= (UINT64_C(1) << rd);
                break;
            case 0x8F: /* ALLOCA Rd, size_reg, alignment */
                if ((size_t)(end - pc) < 3u || pc[0] > max_reg_used ||
                    pc[1] > max_reg_used) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++;
                r1 = *pc++;
                pc++; /* alignment immediate */
                in->read_mask |= (UINT64_C(1) << r1);
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                /* The ALLOCA lowering routes through the Value[] helper, so
                   the call-barrier frame words (t6/a0/ra) are required and
                   every value live across it must be callee-saved or spilled. */
                sc->has_call = 1u;
                break;

            case 0x70: case 0x71: case 0x72: case 0x73: case 0x74:
                if ((size_t)(end - pc) < 4u || pc[0] > max_reg_used || pc[1] > max_reg_used) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                r1 = *pc++; r2 = *pc++; pc += 2; /* Rs, Ra, offset */
                in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_reg[1] = r2;
                in->decoded.operand_count = 2u;
                break;
            case 0x76: /* STORE.I64 */
                if ((size_t)(end - pc) < 4u || pc[0] > max_reg_used || pc[1] > max_reg_used ) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                r1 = *pc++; r2 = *pc++; pc += 2;
                in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2));
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_reg[1] = r2;
                in->decoded.operand_count = 2u;
                in->high_read_mask |= (UINT64_C(1) << r1);
                in->i64_mask |= (UINT64_C(1) << r1);
                break;
            case 0xBE: case 0xD4: case 0xD6: /* SELECT.I32/F32/PTR */
                if ((size_t)(end - pc) < 4u || pc[0] > max_reg_used ||
                    pc[1] > max_reg_used || pc[2] > max_reg_used || pc[3] > max_reg_used) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; r2 = *pc++; r3 = *pc++;
                in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | (UINT64_C(1) << r3));
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_reg[1] = r2;
                in->decoded.operand_reg[2] = r3;
                in->decoded.operand_count = 3u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                break;
            case 0xBF: case 0xD5: /* SELECT.I64/F64: low/high halves share vreg ids */
                if ((size_t)(end - pc) < 4u || pc[0] > max_reg_used ||
                    pc[1] > max_reg_used || pc[2] > max_reg_used || pc[3] > max_reg_used) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                rd = *pc++; r1 = *pc++; r2 = *pc++; r3 = *pc++;
                in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | (UINT64_C(1) << r3));
                in->high_read_mask |= ((UINT64_C(1) << r2) | (UINT64_C(1) << r3));
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_reg[1] = r2;
                in->decoded.operand_reg[2] = r3;
                in->decoded.operand_count = 3u;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r2) | (UINT64_C(1) << r3));
                break;
            case 0x0A: { /* CALL local_func_idx(u16): args in v_regs[0..n),
                          * result in v_regs[0] (64-bit Value). */
                if ((size_t)(end - pc) < 2u) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                uint16_t callee_local;
                memcpy(&callee_local, pc, sizeof(callee_local));
                pc += 2u;
                if (!instance || !instance->module ||
                    callee_local >= instance->module->num_functions) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                const EspbModule *call_module = instance->module;
                const uint16_t call_sig_idx =
                    call_module->function_signature_indices[callee_local];
                if (call_sig_idx >= call_module->num_signatures) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                const EspbFuncSignature *call_sig =
                    &call_module->signatures[call_sig_idx];
                if (call_sig->num_params > 3u || call_sig->num_returns > 1u ||
                    (call_sig->num_params != 0u &&
                     call_sig->num_params - 1u > max_reg_used)) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                sc->has_call = 1u;
                for (uint8_t ai = 0; ai < call_sig->num_params; ++ai) {
                    in->read_mask |= (UINT64_C(1) << ai);
                    in->decoded.operand_reg[ai] = ai;
                }
                in->decoded.operand_count = call_sig->num_params;
                if (call_sig->num_returns != 0u) {
                    rd = 0u;
                    in->write_mask |= (UINT64_C(1) << rd);
                    in->i64_mask |= (UINT64_C(1) << rd);
                }
                break;
            }
            default:
                RISCV_JIT_LOGD("[SSA-REJECT-OP] func=%u offset=%u opcode=0x%02x code_size=%u\n",
                       (unsigned)func_idx, (unsigned)in->offset, (unsigned)op,
                       (unsigned)body->code_size);
                heap_caps_free(sc);
                RISCV_SSA_REJECT();
        }
        in->decoded.result_reg[0] = rd;
        in->decoded.result_count = (in->write_mask != 0u) ? 1u : 0u;
        in->target_offset = (uint16_t)(pc - body->code);
        if (in->decoded.branch_kind == 1u || in->decoded.branch_kind == 2u) {
            int32_t target = (int32_t)in->offset + (int32_t)rel;
            if (target < 0 || target > (int32_t)body->code_size) {
                heap_caps_free(sc);
                RISCV_SSA_REJECT();
            }
            in->target_offset = (uint16_t)target;
            if (target == (int32_t)body->code_size) {
                in->read_mask |= 0x0001u;
                in->high_read_mask |= 0x01u;
                if (op == 0x02u) {
                    in->decoded.operand_reg[0] = 0u;
                    in->decoded.operand_count = 1u;
                } else {
                    in->decoded.operand_reg[1] = 0u;
                    in->decoded.operand_count = 2u;
                }
            }
        }
        if (!espb_jit_analysis_materialize_widths(in, max_reg_used)) {
            heap_caps_free(sc);
            RISCV_SSA_REJECT();
        }
    }
    /* Cross-check the decoded offsets against the shared authoritative
     * operand-size table: the SSA decoder must consume every instruction as
     * 1 + operand bytes and never accept an opcode outside the runtime
     * contract (variable-length 0x04/0x09/0xFC are rejected above). */
    {
        size_t expected_offset = 0u;
        for (uint16_t i = 0; i < insn_count; ++i) {
            const uint8_t table_op = sc->insns[i].decoded.opcode;
            if (sc->insns[i].offset != expected_offset) {
                heap_caps_free(sc);
                RISCV_SSA_REJECT();
            }
            if (table_op != 0x04u &&
                espb_jit_opcode_operand_size(table_op) == ESPB_JIT_OPCODE_OPERAND_UNKNOWN) {
                heap_caps_free(sc);
                RISCV_SSA_REJECT();
            }
            if (table_op == 0x04u) {
                /* BR_TABLE: 1 + 1 + 2 + N*2 + 2, N recorded during decode. */
                expected_offset = (size_t)sc->insns[i].offset + 1u + 3u +
                                  (size_t)sc->insns[i].decoded.branch_target_count * 2u + 2u;
            } else {
                expected_offset = (size_t)sc->insns[i].offset + 1u +
                                  espb_jit_opcode_operand_size(table_op);
            }
        }
        if (expected_offset != body->code_size) {
            heap_caps_free(sc);
            RISCV_SSA_REJECT();
        }
    }
    if (insn_count == 0u || !espb_jit_analysis_validate_operands(sc->insns, insn_count, max_reg_used)) {
        heap_caps_free(sc);
        RISCV_SSA_REJECT();
    }

    /* Resolve branch target byte offsets -> decoded instruction indices. */
    for (uint16_t i = 0; i < insn_count; ++i) {
        EspbJitAnalysisInsn *bi = &sc->insns[i];
        if (bi->decoded.branch_kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
            /* Layout: [0x04][ridx u8][count u16][(N+1) x i16], the last entry
             * being the default; every rel is relative to the table end. */
            const uint16_t n = bi->decoded.branch_target_count;
            const int32_t table_end = (int32_t)bi->offset + 4 + (int32_t)n * 2 + 2;
            for (uint16_t k = 0; k <= (uint16_t)n; ++k) {
                int16_t rel;
                memcpy(&rel, body->code + bi->offset + 4u + (size_t)k * 2u, sizeof(rel));
                const int32_t target = table_end + (int32_t)rel;
                if (target < 0 || target >= (int32_t)body->code_size) {
                    heap_caps_free(sc); RISCV_SSA_REJECT();
                }
                int16_t target_idx = -1;
                for (uint16_t j = 0; j < insn_count; ++j) {
                    if (sc->insns[j].offset == target) { target_idx = (int16_t)j; break; }
                }
                if (target_idx < 0) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
                if (k < (uint16_t)n) {
                    bi->decoded.branch_targets[k] = target_idx;
                } else {
                    bi->decoded.target_index = target_idx;
                }
            }
            continue;
        }
        if (bi->decoded.branch_kind != 1u && bi->decoded.branch_kind != 2u) continue;
        if (bi->target_offset == body->code_size) continue;
        int16_t target_idx = -1;
        for (uint16_t j = 0; j < insn_count; ++j) {
            if (sc->insns[j].offset == bi->target_offset) {
                target_idx = (int16_t)j;
                break;
            }
        }
        if (target_idx < 0) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
        bi->decoded.target_index = target_idx;
    }

    if (!espb_jit_analysis_build_reachable(sc->insns, insn_count, sc->reachable_insns, sc->queue)) {
        heap_caps_free(sc);
        RISCV_SSA_REJECT();
    }

    /* Compute register widths from reachable instructions; reject mixed-width slots. */
    uint64_t agg_i64_mask = 0u;
    for (uint16_t i = 0; i < insn_count; ++i) {
        if (!espb_jit_analysis_reachable(sc->reachable_insns, i)) continue;
        agg_i64_mask |= sc->insns[i].i64_mask;
    }
    /*
     * A bytecode register is a mutable storage slot, not a fixed-width SSA
     * value. Different definitions may legitimately change width (for
     * example an I32 loop counter sharing a slot with an I64 temporary).
     * The SSA builder below validates each definition/use width separately;
     * only the default slot width remains the widest observed representation.
     */
    for (uint8_t r = 0; r < reg_count; ++r) {
        const bool is_64 = (agg_i64_mask & (UINT64_C(1) << r)) != 0u;
        sc->register_types[r] = is_64 ? 2u : 1u;
        sc->register_widths[r] = is_64 ? 64u : 32u;
    }

    /* Identify uninitialized locals read before any definite write. */
    const uint64_t arg_mask = (num_args >= 64u) ? UINT64_MAX : ((UINT64_C(1) << num_args) - 1u);
    if (!espb_jit_analysis_definite_init(sc->insns, insn_count, sc->reachable_insns, arg_mask, sc->in_mask, sc->initialized)) {
        heap_caps_free(sc);
        RISCV_SSA_REJECT();
    }
    uint64_t zero_mask = 0u;
    for (uint16_t i = 0; i < insn_count; ++i) {
        if (!espb_jit_analysis_reachable(sc->reachable_insns, i)) continue;
        zero_mask |= sc->insns[i].read_mask & ~sc->in_mask[i];
    }
    zero_mask &= ~arg_mask;
    const uint64_t valid_mask = (reg_count >= 64u) ? UINT64_MAX : ((UINT64_C(1) << reg_count) - 1u);
    zero_mask &= valid_mask;
    /* Only arguments and locals read before a definite write need entry SSA values. */
    const uint64_t entry_mask = arg_mask | zero_mask;
    EspbJitRegMask ssa_entry_mask;
    espb_jit_reg_mask_zero(&ssa_entry_mask);
    for (uint8_t r = 0; r < reg_count; ++r)
        if ((entry_mask >> r) & 1u) espb_jit_reg_mask_set(&ssa_entry_mask, r);

    /* 2. Build pruned SSA IR. */
    sc->ws = (EspbJitIRBuildWorkspace){
        .blocks = sc->blocks,
        .block_capacity = RISCV_SSA_MAX_BLOCKS,
        .instruction_capacity = RISCV_SSA_MAX_INSNS,
        .reachable_insns_byte_capacity = sizeof(sc->reachable_insns),
        .leaders_byte_capacity = sizeof(sc->leaders),
        .queue_capacity = RISCV_SSA_MAX_INSNS,
        .register_capacity = RISCV_SSA_MAX_REGS,
        .out_value_capacity = sizeof(sc->out_values) / sizeof(sc->out_values[0]),
        .frontier_offset_capacity = RISCV_SSA_MAX_BLOCKS + 1u,
        .frontier_edge_capacity = RISCV_SSA_MAX_FRONTIER,
        .frontier_cursor_capacity = RISCV_SSA_MAX_BLOCKS,
        .frontier_mark_capacity = RISCV_SSA_MAX_BLOCKS,
        .reachable_insns = sc->reachable_insns,
        .leaders = sc->leaders,
        .phi_queued = sc->phi_queued,
        .processed = sc->processed,
        .queue = sc->queue,
        .insn_to_block = sc->insn_to_block,
        .rpo_index = sc->rpo_index,
        .idom = sc->idom,
        .def_mask = sc->def_mask,
        .phi_mask = sc->phi_mask,
        .phi_worklist = sc->phi_worklist,
        .phi_regs = sc->phi_regs,
        .current = sc->current,
        .out_values = sc->out_values,
        .frontier_offsets = sc->frontier_offsets,
        .frontier_cursor = sc->frontier_cursor,
        .frontier_blocks = sc->frontier_blocks,
        .frontier_marks = sc->frontier_marks,
        .use_masks = sc->use_masks,
        .live_in_masks = sc->live_in_masks,
        .insns = sc->ir_insns,
        .semantics = sc->semantics,
        .phis = sc->phis,
        .phi_capacity = RISCV_SSA_MAX_PHIS,
        .phi_inputs = sc->phi_inputs,
        .phi_input_capacity = RISCV_SSA_MAX_PHI_INPUTS,
        .values = sc->values,
        .value_capacity = RISCV_SSA_MAX_VALUES
    };

    uint16_t block_count = 0u, value_count = 0u;
    EspbJitIR ir = {0};
    if (!espb_jit_ir_build_ssa_strided_ex(
            sc->insns, sizeof(sc->insns[0]), offsetof(EspbJitAnalysisInsn, decoded),
            insn_count, reg_count, ssa_entry_mask, sc->register_types, sc->register_widths,
            true, &sc->ws, &block_count, &value_count, &ir)) {
        RISCV_JIT_LOGD("[SSA-BUILD-REJECT] func=%u stage=%u detail=%u insns=%u regs=%u\n",
               (unsigned)func_idx, (unsigned)sc->ws.failure_stage,
               (unsigned)sc->ws.failure_detail,
               (unsigned)insn_count, (unsigned)reg_count);
        heap_caps_free(sc);
        RISCV_SSA_REJECT();
    }

    uint32_t position_count = 0u;
    if (!espb_jit_ir_compute_cfg_idom_compact(
            sc->blocks, block_count, sc->cfg_visited, sc->cfg_stack,
            sc->cfg_stack_edge, sc->cfg_postorder, sc->rpo_index, sc->idom) ||
        !espb_jit_ir_build_rpo_subslot_intervals(
            &ir, sc->rpo_index, RISCV_SSA_MAX_BLOCKS,
            sc->block_positions, RISCV_SSA_MAX_BLOCKS,
            sc->intervals, RISCV_SSA_MAX_VALUES, &position_count)) {
        heap_caps_free(sc);
        RISCV_SSA_REJECT();
    }

    /* Extend live intervals across loop backedges using exact SSA CFG liveness. */
    const size_t words_per_block = ((size_t)value_count + 63u) / 64u;
    if (words_per_block > 0u) {
        const size_t live_words = (size_t)block_count * words_per_block;
        const size_t scratch_words = espb_jit_ir_liveness_scratch_words(block_count, value_count);
        uint64_t *live_buf = (uint64_t *)heap_caps_calloc(
            scratch_words + live_words * 2u, sizeof(uint64_t), MALLOC_CAP_8BIT);
        if (!live_buf) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
        uint64_t *live_scratch = live_buf;
        uint64_t *live_in = live_buf + scratch_words;
        uint64_t *live_out = live_in + live_words;
        if (!espb_jit_ir_liveness(&ir, live_scratch, live_in, live_out)) {
            heap_caps_free(live_buf);
            heap_caps_free(sc);
            RISCV_SSA_REJECT();
        }
        for (uint16_t b = 0; b < block_count; ++b) {
            const uint32_t end_pos =
                (sc->block_positions[b] + (uint32_t)ir.blocks[b].insn_count + 1u) * 2u;
            const uint64_t *out_row = &live_out[(size_t)b * words_per_block];
            for (size_t w = 0; w < words_per_block; ++w) {
                uint64_t bits = out_row[w];
                while (bits != 0u) {
                    const uint32_t bit = (uint32_t)__builtin_ctzll(bits);
                    const uint16_t v = (uint16_t)(w * 64u + bit);
                    if (v < value_count && sc->intervals[v].last < end_pos)
                        sc->intervals[v].last = end_pos;
                    bits &= bits - 1u;
                }
            }
        }
        heap_caps_free(live_buf);
    }

    /* Mark SSA values live across an emitted machine call so the allocator
       keeps them in callee-saved registers or spill slots. */
    if (!espb_jit_ir_mark_call_crossings_pred(
            &ir, sc->block_positions, RISCV_SSA_MAX_BLOCKS,
            sc->intervals, RISCV_SSA_MAX_VALUES,
            sc->crosses_call, RISCV_SSA_MAX_VALUES,
            riscv_ssa_opcode_may_call)) {
        heap_caps_free(sc);
        RISCV_SSA_REJECT();
    }

    /* Count SSA uses for CMP+BR_IF single-use fusion. */
    for (uint16_t i = 0; i < insn_count; ++i) {
        if (sc->insn_to_block[i] == ESPB_JIT_IR_NO_BLOCK) continue;
        for (uint8_t opi = 0; opi < ir.insns[i].operand_count; ++opi) {
            const uint16_t uv = ir.insns[i].operand[opi];
            if (uv < value_count && sc->use_counts[uv] < UINT16_MAX) sc->use_counts[uv]++;
        }
    }
    for (uint16_t p = 0; p < ir.phi_count; ++p) {
        for (uint16_t k = 0; k < ir.phis[p].input_count; ++k) {
            const uint16_t uv = ir.phi_inputs[ir.phis[p].first_input + k].value;
            if (uv < value_count && sc->use_counts[uv] < UINT16_MAX) sc->use_counts[uv]++;
        }
    }

    /* 3. Allocate physical registers & spill slots directly over SSA intervals. */
    uint16_t spill_count = 0u;
    uint32_t used_callee_saved = 0u;
    if (!espb_riscv_ssa_allocate_native_cfg(
            &ir, sc->intervals, value_count, sc->crosses_call,
            sc->order, RISCV_SSA_MAX_VALUES,
            sc->active, RISCV_SSA_MAX_VALUES,
            sc->physical_lo, sc->physical_hi, RISCV_SSA_MAX_VALUES,
            sc->spill_slots, RISCV_SSA_MAX_VALUES,
            &spill_count, &used_callee_saved) ||
        !espb_jit_ir_validate_allocation(
            sc->intervals, value_count, sc->physical_lo, sc->physical_hi,
            sc->spill_slots, ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_SPILL)) {
        heap_caps_free(sc);
        RISCV_SSA_REJECT();
    }

    uint8_t saved_regs[8] = {0};
    uint8_t saved_count = 0u;
    for (uint8_t r = 19u; r <= 26u; ++r) {
        if (used_callee_saved & (UINT32_C(1) << r)) saved_regs[saved_count++] = r;
    }

    const uint16_t spill_bytes = (uint16_t)(spill_count * 8u);
    /*
     * Functions with CALL keep three extra frame words: the v_regs base (t6/x31
     * is caller-saved and clobbered by every helper/callee), the instance
     * pointer (the entry a0 is reused by the ABI for the return value) and the
     * original ra — the helper stub preserves only the return address into
     * this function, so without a frame slot the epilogue would return into
     * the middle of the body instead of the dispatcher.
     */
    const uint16_t call_save_bytes = sc->has_call ? 12u : 0u;
    const uint16_t raw_frame =
        (uint16_t)(spill_bytes + saved_count * 4u + call_save_bytes);
    const uint16_t total_frame_size = (uint16_t)((raw_frame + 15u) & ~15u);
    const int16_t call_vregs_off = (int16_t)(spill_bytes + saved_count * 4u);
    const int16_t call_inst_off = (int16_t)(call_vregs_off + 4);
    const int16_t call_ra_off = (int16_t)(call_inst_off + 4);
    if (total_frame_size > 2047u) { heap_caps_free(sc); RISCV_SSA_REJECT(); }

    /* Recover initial SSA value IDs per entry register. */
    uint16_t entry_vals[RISCV_SSA_MAX_REGS];
    for (uint8_t r = 0; r < RISCV_SSA_MAX_REGS; ++r) entry_vals[r] = ESPB_JIT_IR_NO_VALUE;
    {
        uint16_t av = 0u;
        for (uint8_t r = 0; r < reg_count; ++r) {
            if (!(entry_mask & (UINT64_C(1) << r))) continue;
            while (av < value_count && !(ir.values[av].flags & ESPB_JIT_IR_VALUE_ARGUMENT)) ++av;
            if (av >= value_count) { heap_caps_free(sc); RISCV_SSA_REJECT(); }
            entry_vals[r] = av++;
        }
    }

    EspbFunctionBody *jit_body = (EspbFunctionBody *)body;
    bool internal_abi = (total_frame_size == 0u && num_args <= 4u && num_returns <= 1u);
    if (internal_abi) {
        for (uint8_t a = 0; a < num_args; ++a) {
            const uint16_t ev = entry_vals[a];
            if (ev == ESPB_JIT_IR_NO_VALUE || sc->physical_lo[ev] == ESPB_RISCV_SSA_NO_PHYS) {
                internal_abi = false;
                break;
            }
            if (sc->intervals[ev].width == 64u && sc->physical_hi[ev] == ESPB_RISCV_SSA_NO_PHYS) {
                internal_abi = false;
                break;
            }
        }
    }

    /* 4. Emit RV32IMC machine code directly from SSA IR. */
    jit_context_init(ctx, exec_buffer, ctx->capacity);
    if (total_frame_size != 0u) emit_addi_phys(ctx, 2, 2, -(int16_t)total_frame_size);
    for (uint8_t k = 0; k < saved_count; ++k) {
        emit_sw_phys(ctx, saved_regs[k], (int16_t)(spill_bytes + k * 4u), 2);
    }
    if (sc->has_call) {
        emit_sw_phys(ctx, 10, call_inst_off, 2); /* a0 = instance at entry */
        emit_sw_phys(ctx, 1, call_ra_off, 2);    /* ra = return into dispatcher */
    }

    /* Reserve t6 (x31) as v_regs pointer (0 for internal register-only calls). */
    emit_c_mv(ctx, 31, 11);
    for (uint8_t a = 0; a < num_args; ++a) {
        const uint16_t ev = entry_vals[a];
        if (ev == ESPB_JIT_IR_NO_VALUE) continue;
        if (sc->physical_lo[ev] != ESPB_RISCV_SSA_NO_PHYS) {
            emit_lw_phys(ctx, sc->physical_lo[ev], (int16_t)(a * 8u), 11);
            if (sc->intervals[ev].width == 64u)
                emit_lw_phys(ctx, sc->physical_hi[ev], (int16_t)(a * 8u + 4u), 11);
        } else {
            emit_lw_phys(ctx, 5, (int16_t)(a * 8u), 11);
            emit_sw_phys(ctx, 5, (int16_t)(sc->spill_slots[ev] * 8u), 2);
            if (sc->intervals[ev].width == 64u) {
                emit_lw_phys(ctx, 5, (int16_t)(a * 8u + 4u), 11);
                emit_sw_phys(ctx, 5, (int16_t)(sc->spill_slots[ev] * 8u + 4u), 2);
            }
        }
    }

    size_t internal_entry_offset = SIZE_MAX;
    if (internal_abi) {
        const size_t skip_jal_off = ctx->offset;
        emit_jal_phys(ctx, 0, 0);
        internal_entry_offset = ctx->offset;
        emit_addi_phys(ctx, 31, 0, 0); /* x31 = 0: skip v_regs[0] writeback */
        uint32_t j_ins = encode_jal_instr(0, (int32_t)(ctx->offset - skip_jal_off));
        memcpy(ctx->buffer + skip_jal_off, &j_ins, sizeof(j_ins));
    }

    for (uint8_t r = num_args; r < reg_count; ++r) {
        if (!(zero_mask & (UINT64_C(1) << r))) continue;
        const uint16_t ev = entry_vals[r];
        if (ev == ESPB_JIT_IR_NO_VALUE) continue;
        if (sc->physical_lo[ev] != ESPB_RISCV_SSA_NO_PHYS) {
            emit_addi_phys(ctx, sc->physical_lo[ev], 0, 0);
            if (sc->intervals[ev].width == 64u)
                emit_addi_phys(ctx, sc->physical_hi[ev], 0, 0);
        } else {
            emit_sw_phys(ctx, 0, (int16_t)(sc->spill_slots[ev] * 8u), 2);
            if (sc->intervals[ev].width == 64u)
                emit_sw_phys(ctx, 0, (int16_t)(sc->spill_slots[ev] * 8u + 4u), 2);
        }
    }

    bool ok = true;
    RiscvSsaMove moves[RISCV_SSA_MAX_MOVES];

    for (uint16_t emit_index = 0; emit_index < block_count && ok; ++emit_index) {
        uint16_t b = ESPB_JIT_IR_NO_BLOCK;
        uint16_t next_emitted_block = ESPB_JIT_IR_NO_BLOCK;
        for (uint16_t candidate = 0; candidate < block_count; ++candidate) {
            if (sc->rpo_index[candidate] == emit_index) b = candidate;
            if (emit_index + 1u < block_count &&
                sc->rpo_index[candidate] == emit_index + 1u)
                next_emitted_block = candidate;
        }
        if (b == ESPB_JIT_IR_NO_BLOCK ||
            (emit_index + 1u < block_count &&
             next_emitted_block == ESPB_JIT_IR_NO_BLOCK)) {
            ok = false;
            break;
        }
        if (ctx->offset + 128u > ctx->capacity) { ok = false; break; }
        sc->block_native_off[b] = (uint32_t)ctx->offset;
        const EspbJitIRBlock *blk = &ir.blocks[b];
        const uint16_t first = blk->first_insn;
        const uint16_t last = (uint16_t)(first + blk->insn_count - 1u);

        for (uint16_t idx = first; idx <= last && ok; ++idx) {
            if (ctx->offset + 96u > ctx->capacity) { ok = false; break; }
            const EspbJitAnalysisInsn *an = &sc->insns[idx];
            const EspbJitIRInsn *in = &ir.insns[idx];
            const uint8_t op = an->decoded.opcode;
            const uint8_t *opc_bytes = body->code + an->offset;

            /* Single-use CMP + BR_IF fusion within the same basic block. */
            if (block_count == 1u && idx + 1u == last && op >= 0xC0u && op <= 0xC9u &&
                in->result < value_count && sc->use_counts[in->result] == 1u &&
                ir.insns[last].opcode == 0x03u && ir.insns[last].operand[0] == in->result) {
                const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                const uint8_t p2 = (in->operand[1] == in->operand[0]) ? p1 : ssa_read_lo(ctx, sc, in->operand[1], 6);
                uint8_t f3 = 0, lhs = 0, rhs = 0;
                if (!ssa_cmp_branch_params(op, p1, p2, &f3, &lhs, &rhs)) { ok = false; break; }

                const EspbJitAnalysisInsn *br_an = &sc->insns[last];
                const EspbJitIRInsn *br_in = &ir.insns[last];
                const bool taken_is_exit = (br_an->target_offset == body->code_size);
                const uint16_t taken_blk = taken_is_exit ? UINT16_MAX : blk->succ0;
                const uint16_t fall_blk = (last + 1u < insn_count && sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                    ? sc->insn_to_block[last + 1u] : UINT16_MAX;
                const uint16_t taken_moves = (!taken_is_exit)
                    ? ssa_collect_edge_moves(sc, &ir, b, taken_blk, moves) : 0u;

                if (!taken_is_exit && taken_moves == 0u) {
                    const uint32_t br_off = (uint32_t)ctx->offset;
                    emit_instr(ctx, encode_branch_instr(f3, lhs, rhs, 0));
                    if (!ssa_add_patch(sc, br_off, taken_blk, 1u, f3, lhs, rhs)) { ok = false; break; }
                } else {
                    const uint32_t inv_off = (uint32_t)ctx->offset;
                    emit_instr(ctx, encode_branch_instr((uint8_t)(f3 ^ 1u), lhs, rhs, 0));
                    if (taken_is_exit) {
                        const uint16_t ev = br_in->operand[1];
                        const uint8_t rlo = ssa_read_lo(ctx, sc, ev, 10);
                        if (rlo != 10u) emit_addi_phys(ctx, 10, rlo, 0);
                        if (sc->intervals[ev].width == 64u) {
                            const uint8_t rhi = ssa_read_hi(ctx, sc, ev, 11);
                            if (rhi != 11u) emit_addi_phys(ctx, 11, rhi, 0);
                        } else {
                            emit_addi_phys(ctx, 11, 0, 0);
                        }
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u, 0u, 0u, 0u)) { ok = false; break; }
                    } else {
                        ssa_emit_parallel_moves(ctx, moves, taken_moves);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, taken_blk, 0u, 0u, 0u, 0u)) { ok = false; break; }
                    }
                    const int32_t skip_rel = (int32_t)(ctx->offset - inv_off);
                    if (skip_rel >= 4096) { ok = false; break; }
                    uint32_t inv_ins = encode_branch_instr((uint8_t)(f3 ^ 1u), lhs, rhs, (int16_t)skip_rel);
                    memcpy(ctx->buffer + inv_off, &inv_ins, sizeof(inv_ins));
                }

                if (fall_blk == UINT16_MAX) {
                    emit_addi_phys(ctx, 10, 0, 0);
                    emit_addi_phys(ctx, 11, 0, 0);
                    const uint32_t j_off = (uint32_t)ctx->offset;
                    emit_jal_phys(ctx, 0, 0);
                    if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u, 0u, 0u, 0u)) { ok = false; break; }
                } else {
                    const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                    ssa_emit_parallel_moves(ctx, moves, fall_moves);
                    if (fall_blk != next_emitted_block) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, fall_blk, 0u, 0u, 0u, 0u)) { ok = false; break; }
                    }
                }
                break; /* consumed both CMP and BR_IF */
            }

            switch (op) {
                case 0x00:
                case 0x01:
                    break;
                case 0x0F: {
                    const uint16_t ev = in->operand[0];
                    const uint8_t rlo = ssa_read_lo(ctx, sc, ev, 10);
                    if (rlo != 10u) emit_addi_phys(ctx, 10, rlo, 0);
                    if (sc->intervals[ev].width == 64u) {
                        const uint8_t rhi = ssa_read_hi(ctx, sc, ev, 11);
                        if (rhi != 11u) emit_addi_phys(ctx, 11, rhi, 0);
                    } else {
                        emit_addi_phys(ctx, 11, 0, 0);
                    }
                    if (emit_index + 1u != block_count) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u, 0u, 0u, 0u)) ok = false;
                    }
                    break;
                }
                case 0x02: {
                    if (an->target_offset == body->code_size) {
                        const uint16_t ev = in->operand[0];
                        const uint8_t rlo = ssa_read_lo(ctx, sc, ev, 10);
                        if (rlo != 10u) emit_addi_phys(ctx, 10, rlo, 0);
                        if (sc->intervals[ev].width == 64u) {
                            const uint8_t rhi = ssa_read_hi(ctx, sc, ev, 11);
                            if (rhi != 11u) emit_addi_phys(ctx, 11, rhi, 0);
                        } else {
                            emit_addi_phys(ctx, 11, 0, 0);
                        }
                        if (emit_index + 1u != block_count) {
                            const uint32_t j_off = (uint32_t)ctx->offset;
                            emit_jal_phys(ctx, 0, 0);
                            if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u, 0u, 0u, 0u)) ok = false;
                        }
                    } else {
                        const uint16_t succ = blk->succ0;
                        const uint16_t mc = ssa_collect_edge_moves(sc, &ir, b, succ, moves);
                        ssa_emit_parallel_moves(ctx, moves, mc);
                        if (succ != next_emitted_block) {
                            const uint32_t j_off = (uint32_t)ctx->offset;
                            emit_jal_phys(ctx, 0, 0);
                            if (!ssa_add_patch(sc, j_off, succ, 0u, 0u, 0u, 0u)) ok = false;
                        }
                    }
                    break;
                }
                case 0x03: {
                    const uint8_t cond_r = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const bool taken_is_exit = (an->target_offset == body->code_size);
                    const uint16_t taken_blk = taken_is_exit ? UINT16_MAX : blk->succ0;
                    const uint16_t fall_blk = (last + 1u < insn_count && sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                        ? sc->insn_to_block[last + 1u] : UINT16_MAX;
                    const uint16_t taken_moves = (!taken_is_exit)
                        ? ssa_collect_edge_moves(sc, &ir, b, taken_blk, moves) : 0u;
                    if (!taken_is_exit && taken_moves == 0u) {
                        const uint32_t br_off = (uint32_t)ctx->offset;
                        emit_bne_phys(ctx, cond_r, 0u, 0);
                        if (!ssa_add_patch(sc, br_off, taken_blk, 1u, 0b001u, cond_r, 0u)) { ok = false; break; }
                    } else {
                        const uint32_t beq_off = (uint32_t)ctx->offset;
                        emit_beq_phys(ctx, cond_r, 0u, 0);
                        if (taken_is_exit) {
                            const uint16_t ev = in->operand[1];
                            const uint8_t rlo = ssa_read_lo(ctx, sc, ev, 10);
                            if (rlo != 10u) emit_addi_phys(ctx, 10, rlo, 0);
                            if (sc->intervals[ev].width == 64u) {
                                const uint8_t rhi = ssa_read_hi(ctx, sc, ev, 11);
                                if (rhi != 11u) emit_addi_phys(ctx, 11, rhi, 0);
                            } else {
                                emit_addi_phys(ctx, 11, 0, 0);
                            }
                            const uint32_t j_off = (uint32_t)ctx->offset;
                            emit_jal_phys(ctx, 0, 0);
                            if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u, 0u, 0u, 0u)) { ok = false; break; }
                        } else {
                            ssa_emit_parallel_moves(ctx, moves, taken_moves);
                            const uint32_t j_off = (uint32_t)ctx->offset;
                            emit_jal_phys(ctx, 0, 0);
                            if (!ssa_add_patch(sc, j_off, taken_blk, 0u, 0u, 0u, 0u)) { ok = false; break; }
                        }
                        const int32_t skip_rel = (int32_t)(ctx->offset - beq_off);
                        if (skip_rel >= 4096) { ok = false; break; }
                        uint32_t beq_ins = encode_branch_instr(0b000u, cond_r, 0u, (int16_t)skip_rel);
                        memcpy(ctx->buffer + beq_off, &beq_ins, sizeof(beq_ins));
                    }
                    if (fall_blk == UINT16_MAX) {
                        emit_addi_phys(ctx, 10, 0, 0);
                        emit_addi_phys(ctx, 11, 0, 0);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u, 0u, 0u, 0u)) { ok = false; break; }
                    } else {
                        const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                        ssa_emit_parallel_moves(ctx, moves, fall_moves);
                        if (fall_blk != next_emitted_block) {
                            const uint32_t j_off = (uint32_t)ctx->offset;
                            emit_jal_phys(ctx, 0, 0);
                            if (!ssa_add_patch(sc, j_off, fall_blk, 0u, 0u, 0u, 0u)) ok = false;
                        }
                    }
                    break;
                }
                case 0x04: { /* BR_TABLE: compare the index against each case value */
                    const uint8_t idx_r = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint16_t case_count = an->decoded.branch_target_count;
                    for (uint16_t k = 0; k < case_count; ++k) {
                        emit_addi_phys(ctx, 6, 0, (int16_t)k);
                        const uint32_t bne_off = (uint32_t)ctx->offset;
                        emit_bne_phys(ctx, idx_r, 6u, 0);
                        const uint16_t case_blk = blk->extra_succ[k];
                        const uint16_t case_moves = ssa_collect_edge_moves(sc, &ir, b, case_blk, moves);
                        ssa_emit_parallel_moves(ctx, moves, case_moves);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, case_blk, 0u, 0u, 0u, 0u)) { ok = false; break; }
                        const int32_t skip_rel = (int32_t)(ctx->offset - bne_off);
                        if (skip_rel >= 4096) { ok = false; break; }
                        const uint32_t bne_ins =
                            encode_branch_instr(0b001u, idx_r, 6u, (int16_t)skip_rel);
                        memcpy(ctx->buffer + bne_off, &bne_ins, sizeof(bne_ins));
                    }
                    if (!ok) break;
                    const uint16_t dflt_blk = blk->succ0;
                    const uint16_t dflt_moves = ssa_collect_edge_moves(sc, &ir, b, dflt_blk, moves);
                    ssa_emit_parallel_moves(ctx, moves, dflt_moves);
                    if (dflt_blk != next_emitted_block) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, dflt_blk, 0u, 0u, 0u, 0u)) ok = false;
                    }
                    break;
                }
                case 0x10: case 0x11: case 0x12: case 0xBC: case 0xBD: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (pd != p1) emit_addi_phys(ctx, pd, p1, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x13: {
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                    if (pd_lo == p1_hi && pd_hi == p1_lo) {
                        emit_addi_phys(ctx, 7, p1_lo, 0);
                        emit_addi_phys(ctx, pd_lo, p1_hi, 0);
                        emit_addi_phys(ctx, pd_hi, 7, 0);
                    } else if (pd_lo == p1_hi) {
                        emit_addi_phys(ctx, pd_hi, p1_hi, 0);
                        if (pd_lo != p1_lo) emit_addi_phys(ctx, pd_lo, p1_lo, 0);
                    } else {
                        if (pd_lo != p1_lo) emit_addi_phys(ctx, pd_lo, p1_lo, 0);
                        if (pd_hi != p1_hi) emit_addi_phys(ctx, pd_hi, p1_hi, 0);
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x16: {
                    int16_t imm16;
                    memcpy(&imm16, opc_bytes + 2, sizeof(imm16));
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    emit_addi_phys(ctx, pd, 0, imm16);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x18:
                case 0x1C: {
                    int32_t imm32;
                    memcpy(&imm32, opc_bytes + 2, sizeof(imm32));
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    ssa_emit_li32(ctx, pd, imm32);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x19: {
                    uint64_t imm64;
                    memcpy(&imm64, opc_bytes + 2, sizeof(imm64));
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                    ssa_emit_li32(ctx, pd_lo, (int32_t)(uint32_t)imm64);
                    ssa_emit_li32(ctx, pd_hi, (int32_t)(uint32_t)(imm64 >> 32));
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x0A: { /* CALL local_func_idx(u16) */
                    uint16_t callee_local;
                    memcpy(&callee_local, opc_bytes + 1, sizeof(callee_local));
                    const uint8_t call_arg_count = in->operand_count;
                    bool emitted_direct_ssa_call = false;
                    const EspbModule *call_module = instance->module;
                    if (call_module && callee_local < call_module->num_functions) {
                        EspbFunctionBody *callee =
                            &((EspbModule *)call_module)->function_bodies[callee_local];
                        const uint16_t call_sig_idx =
                            call_module->function_signature_indices[callee_local];
                        const EspbFuncSignature *call_sig =
                            &call_module->signatures[call_sig_idx];
                        /* Direct register-ABI call into an internal-entry SSA or
                           NO_SPILL leaf: the caller stages arguments into the
                           callee's entry physical registers and the result comes
                           back in a0/a1. Values live across the call are already
                           restricted to callee-saved registers or spill slots by
                           the call-crossing mark. */
                        if (callee->is_jit_compiled && callee->jit_internal_abi &&
                            callee->jit_code_internal &&
                            call_arg_count == callee->jit_num_args &&
                            call_arg_count <= 4u && call_sig->num_returns <= 1u) {
                            emit_sw_phys(ctx, 31, call_vregs_off, 2);
                            RiscvSsaMove call_moves[8];
                            uint16_t call_move_count = 0u;
                            for (uint8_t ai = 0; ai < call_arg_count; ++ai) {
                                const uint16_t av = in->operand[ai];
                                call_moves[call_move_count++] = (RiscvSsaMove){
                                    (RiscvSsaLoc){0u, callee->jit_vreg_phys_lo[ai], 0u},
                                    ssa_val_loc(sc, av, false)};
                                if (sc->intervals[av].width == 64u &&
                                    callee->jit_vreg_phys_hi[ai] != 0u) {
                                    call_moves[call_move_count++] = (RiscvSsaMove){
                                        (RiscvSsaLoc){0u, callee->jit_vreg_phys_hi[ai], 0u},
                                        ssa_val_loc(sc, av, true)};
                                }
                            }
                            ssa_emit_parallel_moves(ctx, call_moves, call_move_count);
                            const uintptr_t direct_target =
                                (uintptr_t)callee->jit_code_internal;
                            const uint32_t direct_call_off = (uint32_t)ctx->offset;
                            const int64_t direct_delta = (int64_t)direct_target -
                                (int64_t)((uintptr_t)ctx->buffer + ctx->offset);
                            if ((direct_delta & 1) == 0 &&
                                direct_delta >= -1048576 && direct_delta <= 1048574) {
                                emit_jal_phys(ctx, 1, (int32_t)direct_delta);
                            } else {
                                emit_call_helper(ctx, direct_target);
                            }
                            emit_lw_phys(ctx, 31, call_vregs_off, 2);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                                if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                                ssa_commit_lo(ctx, sc, in->result, pd_lo);
                                if (sc->intervals[in->result].width == 64u) {
                                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                                    if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                                }
                            }
                            emitted_direct_ssa_call = true;
                            ++sc->direct_call_sites;
#ifdef HOST_JIT_DEBUG
                            if (getenv("ESPB_JIT_TRACE_HELPERS")) {
                                fprintf(stderr,
                                        "[SSA-DIRECT-CALL] func_off=%u callee=%u entry=%zu\n",
                                        direct_call_off, (unsigned)callee_local,
                                        (size_t)((const uint8_t *)callee->jit_code_internal -
                                                 (const uint8_t *)callee->jit_code));
                            }
#endif
                        }
                    }
                    if (emitted_direct_ssa_call) break;

                    for (uint8_t ai = 0; ai < call_arg_count; ++ai) {
                        const uint16_t av = in->operand[ai];
                        const uint8_t plo = ssa_read_lo(ctx, sc, av, 5);
                        emit_sw_phys(ctx, plo, (int16_t)(ai * 8u), 31);
                        if (sc->intervals[av].width == 64u) {
                            const uint8_t arg_hi = ssa_read_hi(ctx, sc, av, 6);
                            emit_sw_phys(ctx, arg_hi, (int16_t)(ai * 8u + 4u), 31);
                        } else {
                            emit_sw_phys(ctx, 0, (int16_t)(ai * 8u + 4u), 31);
                        }
                    }
                    /*
                     * jit_call_espb_function(instance, local_idx, v_regs)
                     * reads the arguments from v_regs, writes the result to
                     * v_regs[0] and clobbers ra plus every caller-saved
                     * register including t6 (x31, the v_regs base).
                     */
                    emit_sw_phys(ctx, 31, call_vregs_off, 2);
                    emit_lw_phys(ctx, 10, call_inst_off, 2);
                    ssa_emit_li32(ctx, 11, (int32_t)callee_local);
                    emit_addi_phys(ctx, 12, 31, 0);
                    emit_call_helper(ctx, (uintptr_t)&jit_call_espb_function);
                    emit_lw_phys(ctx, 31, call_vregs_off, 2);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                        emit_lw_phys(ctx, pd_lo, 0, 31);
                        emit_lw_phys(ctx, pd_hi, 4, 31);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0x8F: { /* ALLOCA Rd, size_reg, align via the Value[] helper */
                    const uint8_t rd_byte = an->decoded.result_reg[0];
                    const uint8_t rs_byte = an->decoded.operand_reg[0];
                    const uint8_t align_byte = body->code[an->offset + 3u];
                    /* The helper reads the byte size from v_regs[rs]; publish
                       the current SSA value there first. */
                    const uint16_t size_val = in->operand[0];
                    const uint8_t size_lo = ssa_read_lo(ctx, sc, size_val, 5);
                    emit_sw_phys(ctx, size_lo, (int16_t)(rs_byte * 8u), 31);
                    if (sc->intervals[size_val].width == 64u) {
                        const uint8_t size_hi = ssa_read_hi(ctx, sc, size_val, 6);
                        emit_sw_phys(ctx, size_hi, (int16_t)(rs_byte * 8u + 4u), 31);
                    } else {
                        emit_sw_phys(ctx, 0, (int16_t)(rs_byte * 8u + 4u), 31);
                    }
                    uint16_t num_regs_allocated = body->header.num_virtual_regs;
                    if (num_regs_allocated == 0u || num_regs_allocated > 256u) {
                        num_regs_allocated = 256u;
                    }
                    if ((uint16_t)(max_reg_used + 1u) > num_regs_allocated) {
                        num_regs_allocated = (uint16_t)(max_reg_used + 1u);
                    }
                    if (num_regs_allocated < 24u) num_regs_allocated = 24u;
                    emit_sw_phys(ctx, 31, call_vregs_off, 2);
                    emit_lw_phys(ctx, 10, call_inst_off, 2);
                    ssa_emit_li32(ctx, 12, (int32_t)num_regs_allocated);
                    ssa_emit_li32(ctx, 13, (int32_t)rd_byte);
                    ssa_emit_li32(ctx, 14, (int32_t)rs_byte);
                    ssa_emit_li32(ctx, 15, (int32_t)align_byte);
                    emit_addi_phys(ctx, 11, 31, 0);
                    emit_call_helper(ctx, (uintptr_t)&espb_jit_alloca_ex_return_regs);
                    emit_lw_phys(ctx, 31, call_vregs_off, 2);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                        emit_lw_phys(ctx, pd, (int16_t)(rd_byte * 8u), 31);
                        ssa_commit_lo(ctx, sc, in->result, pd);
                    }
                    break;
                }
                case 0x1E: { /* LD_GLOBAL Rd(u8), global_idx(u16) via the Value[] helper */
                    const uint8_t rd_byte = an->decoded.result_reg[0];
                    uint16_t global_idx;
                    memcpy(&global_idx, opc_bytes + 1, sizeof(global_idx));
                    uint16_t num_regs_allocated = body->header.num_virtual_regs;
                    if (num_regs_allocated == 0u || num_regs_allocated > 256u) {
                        num_regs_allocated = 256u;
                    }
                    if ((uint16_t)(max_reg_used + 1u) > num_regs_allocated) {
                        num_regs_allocated = (uint16_t)(max_reg_used + 1u);
                    }
                    if (num_regs_allocated < 24u) num_regs_allocated = 24u;
                    emit_sw_phys(ctx, 31, call_vregs_off, 2);
                    emit_lw_phys(ctx, 10, call_inst_off, 2);
                    ssa_emit_li32(ctx, 11, (int32_t)global_idx);
                    emit_addi_phys(ctx, 12, 31, 0);
                    ssa_emit_li32(ctx, 13, (int32_t)num_regs_allocated);
                    ssa_emit_li32(ctx, 14, (int32_t)rd_byte);
                    emit_call_helper(ctx, (uintptr_t)&espb_jit_ld_global);
                    emit_lw_phys(ctx, 31, call_vregs_off, 2);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                        emit_lw_phys(ctx, pd_lo, (int16_t)(rd_byte * 8u), 31);
                        emit_lw_phys(ctx, pd_hi, (int16_t)(rd_byte * 8u + 4u), 31);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0x1F: { /* ST_GLOBAL global_idx(u16), Rs(u8) via the Value[] helper */
                    const uint8_t rs_byte = an->decoded.operand_reg[0];
                    uint16_t global_idx;
                    memcpy(&global_idx, opc_bytes + 1, sizeof(global_idx));
                    const uint16_t sv = in->operand[0];
                    const uint8_t s_lo = ssa_read_lo(ctx, sc, sv, 5);
                    emit_sw_phys(ctx, s_lo, (int16_t)(rs_byte * 8u), 31);
                    if (sc->intervals[sv].width == 64u) {
                        const uint8_t s_hi = ssa_read_hi(ctx, sc, sv, 6);
                        emit_sw_phys(ctx, s_hi, (int16_t)(rs_byte * 8u + 4u), 31);
                    } else {
                        emit_sw_phys(ctx, 0, (int16_t)(rs_byte * 8u + 4u), 31);
                    }
                    uint16_t num_regs_allocated = body->header.num_virtual_regs;
                    if (num_regs_allocated == 0u || num_regs_allocated > 256u) {
                        num_regs_allocated = 256u;
                    }
                    if ((uint16_t)(max_reg_used + 1u) > num_regs_allocated) {
                        num_regs_allocated = (uint16_t)(max_reg_used + 1u);
                    }
                    if (num_regs_allocated < 24u) num_regs_allocated = 24u;
                    emit_sw_phys(ctx, 31, call_vregs_off, 2);
                    emit_lw_phys(ctx, 10, call_inst_off, 2);
                    ssa_emit_li32(ctx, 11, (int32_t)global_idx);
                    emit_addi_phys(ctx, 12, 31, 0);
                    ssa_emit_li32(ctx, 13, (int32_t)num_regs_allocated);
                    ssa_emit_li32(ctx, 14, (int32_t)rs_byte);
                    emit_call_helper(ctx, (uintptr_t)&espb_jit_st_global);
                    emit_lw_phys(ctx, 31, call_vregs_off, 2);
                    break;
                }
                case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
                case 0x26: case 0x27: case 0x28: case 0x29: case 0x2A:
                case 0x2B: case 0x2C: case 0x2D: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p2 = (in->operand[1] == in->operand[0]) ? p1 : ssa_read_lo(ctx, sc, in->operand[1], 6);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    switch (op) {
                        case 0x20: emit_add_phys(ctx, pd, p1, p2); break;
                        case 0x21: emit_sub_phys(ctx, pd, p1, p2); break;
                        case 0x22: ssa_emit_m_ext(ctx, 0u, pd, p1, p2); break;
                        case 0x23: ssa_emit_m_ext(ctx, 4u, pd, p1, p2); break;
                        case 0x24: ssa_emit_m_ext(ctx, 6u, pd, p1, p2); break;
                        case 0x26: ssa_emit_m_ext(ctx, 5u, pd, p1, p2); break;
                        case 0x27: ssa_emit_m_ext(ctx, 7u, pd, p1, p2); break;
                        case 0x28: emit_and_phys(ctx, pd, p1, p2); break;
                        case 0x29: emit_or_phys(ctx, pd, p1, p2); break;
                        case 0x2A: ssa_emit_xor(ctx, pd, p1, p2); break;
                        case 0x2B: ssa_emit_shift_reg(ctx, 0b001u, 0x00u, pd, p1, p2); break;
                        case 0x2C: ssa_emit_shift_reg(ctx, 0b101u, 0x20u, pd, p1, p2); break;
                        case 0x2D: ssa_emit_shift_reg(ctx, 0b101u, 0x00u, pd, p1, p2); break;
                        default: ok = false; break;
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x2E: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    ssa_emit_xori(ctx, pd, p1, -1);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x40: case 0x41: case 0x42: case 0x43: case 0x44:
                case 0x45: case 0x46: case 0x47: case 0x48: case 0x49:
                case 0x4A: case 0x4B: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    const int8_t simm = (int8_t)opc_bytes[3];
                    const uint8_t uimm = opc_bytes[3];
                    switch (op) {
                        case 0x40: emit_addi_phys(ctx, pd, p1, simm); break;
                        case 0x41: emit_addi_phys(ctx, pd, p1, (int16_t)(-simm)); break;
                        case 0x42: ssa_emit_mul_imm32(ctx, pd, p1, simm); break;
                        case 0x43:
                            if (simm == 0) emit_addi_phys(ctx, pd, 0, 0);
                            else { emit_addi_phys(ctx, 7, 0, simm); ssa_emit_m_ext(ctx, 4u, pd, p1, 7u); }
                            break;
                        case 0x44:
                            if (uimm == 0u) emit_addi_phys(ctx, pd, 0, 0);
                            else { emit_addi_phys(ctx, 7, 0, (int16_t)uimm); ssa_emit_m_ext(ctx, 5u, pd, p1, 7u); }
                            break;
                        case 0x45:
                            if (simm == 0) emit_addi_phys(ctx, pd, 0, 0);
                            else { emit_addi_phys(ctx, 7, 0, simm); ssa_emit_m_ext(ctx, 6u, pd, p1, 7u); }
                            break;
                        case 0x46:
                            if (uimm == 0u) emit_addi_phys(ctx, pd, 0, 0);
                            else { emit_addi_phys(ctx, 7, 0, (int16_t)uimm); ssa_emit_m_ext(ctx, 7u, pd, p1, 7u); }
                            break;
                        case 0x47: emit_srai_phys(ctx, pd, p1, (uint8_t)(uimm & 0x1Fu)); break;
                        case 0x48: emit_srli_phys(ctx, pd, p1, (uint8_t)(uimm & 0x1Fu)); break;
                        case 0x49: ssa_emit_andi(ctx, pd, p1, simm); break;
                        case 0x4A: ssa_emit_ori(ctx, pd, p1, simm); break;
                        case 0x4B: ssa_emit_xori(ctx, pd, p1, simm); break;
                        default: ok = false; break;
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x30: { /* ADD.I64 */
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    if (in->operand[1] == in->operand[0]) {
                        emit_srli_phys(ctx, 7, p1_lo, 31u);
                        emit_add_phys(ctx, 5, p1_lo, p1_lo);
                        ssa_commit_lo(ctx, sc, in->result, 5);
                        const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                        emit_add_phys(ctx, 6, p1_hi, p1_hi);
                        emit_add_phys(ctx, 6, 6, 7);
                        ssa_commit_hi(ctx, sc, in->result, 6);
                    } else if (sc->physical_lo[in->operand[1]] == ESPB_RISCV_SSA_NO_PHYS) {
                        const uint8_t p2_lo = ssa_read_lo(ctx, sc, in->operand[1], 7);
                        emit_add_phys(ctx, 5, p1_lo, p2_lo);
                        emit_sltu_phys(ctx, 7, 5, p2_lo);
                        ssa_commit_lo(ctx, sc, in->result, 5);
                        const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 5);
                        const uint8_t p2_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                        emit_add_phys(ctx, 6, p1_hi, p2_hi);
                        emit_add_phys(ctx, 6, 6, 7);
                        ssa_commit_hi(ctx, sc, in->result, 6);
                    } else {
                        const uint8_t p2_lo = sc->physical_lo[in->operand[1]];
                        const uint8_t p2_hi = sc->physical_hi[in->operand[1]];
                        emit_add_phys(ctx, 5, p1_lo, p2_lo);
                        emit_sltu_phys(ctx, 7, 5, p2_lo);
                        const bool op0_spill = (sc->physical_lo[in->operand[0]] == ESPB_RISCV_SSA_NO_PHYS);
                        if (op0_spill) ssa_commit_lo(ctx, sc, in->result, 5);
                        const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                        emit_add_phys(ctx, 6, p1_hi, p2_hi);
                        emit_add_phys(ctx, 6, 6, 7);
                        if (!op0_spill) ssa_commit_lo(ctx, sc, in->result, 5);
                        ssa_commit_hi(ctx, sc, in->result, 6);
                    }
                    break;
                }
                case 0x31: { /* SUB.I64 */
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p2_lo = (in->operand[1] == in->operand[0]) ? p1_lo : ssa_read_lo(ctx, sc, in->operand[1], 6);
                    emit_sltu_phys(ctx, 7, p1_lo, p2_lo); /* t2 = borrow */
                    emit_sub_phys(ctx, 5, p1_lo, p2_lo);  /* t0 = lo_diff */
                    const bool any_spill =
                        (sc->physical_lo[in->result] == ESPB_RISCV_SSA_NO_PHYS) ||
                        (sc->physical_lo[in->operand[0]] == ESPB_RISCV_SSA_NO_PHYS) ||
                        (sc->physical_lo[in->operand[1]] == ESPB_RISCV_SSA_NO_PHYS);
                    if (any_spill) ssa_commit_lo(ctx, sc, in->result, 5);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 5);
                    const uint8_t p2_hi = (in->operand[1] == in->operand[0]) ? p1_hi : ssa_read_hi(ctx, sc, in->operand[1], 6);
                    emit_sub_phys(ctx, 6, p1_hi, p2_hi);
                    emit_sub_phys(ctx, 6, 6, 7);
                    if (!any_spill) ssa_commit_lo(ctx, sc, in->result, 5);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x32: { /* MUL.I64: hi = mulhu(lo,lo) + hi0*lo1 + hi1*lo0 */
                    const bool op0_spill =
                        (sc->physical_lo[in->operand[0]] == ESPB_RISCV_SSA_NO_PHYS);
                    const bool op1_spill =
                        (sc->physical_lo[in->operand[1]] == ESPB_RISCV_SSA_NO_PHYS);
                    const bool res_spill =
                        (sc->physical_lo[in->result] == ESPB_RISCV_SSA_NO_PHYS);
                    /* When op0 is spilled, x5/x6 carry its lo/hi words for the
                       spill branches below; physical sources skip the loads. */
                    (void)ssa_read_lo(ctx, sc, in->operand[0], 5);
                    (void)ssa_read_hi(ctx, sc, in->operand[0], 6);
                    if (!op0_spill && !op1_spill) {
                        const uint8_t a_lo = sc->physical_lo[in->operand[0]];
                        const uint8_t a_hi = sc->physical_hi[in->operand[0]];
                        const uint8_t b_lo = sc->physical_lo[in->operand[1]];
                        const uint8_t b_hi = sc->physical_hi[in->operand[1]];
                        ssa_emit_m_ext(ctx, 3u, 7, a_lo, b_lo);   /* mulhu */
                        ssa_emit_m_ext(ctx, 0u, 5, a_hi, b_lo);
                        emit_add_phys(ctx, 7, 7, 5);
                        ssa_emit_m_ext(ctx, 0u, 5, b_hi, a_lo);
                        emit_add_phys(ctx, 7, 7, 5);
                        ssa_emit_m_ext(ctx, 0u, 5, a_lo, b_lo);   /* lo */
                        ssa_commit_lo(ctx, sc, in->result, 5);
                        ssa_commit_hi(ctx, sc, in->result, 7);
                    } else if (op0_spill && !op1_spill) {
                        const uint8_t b_lo = sc->physical_lo[in->operand[1]];
                        const uint8_t b_hi = sc->physical_hi[in->operand[1]];
                        /* x5 = a_lo, x6 = a_hi (spill loads already emitted) */
                        ssa_emit_m_ext(ctx, 3u, 7, 5, b_lo);      /* acc = mulhu(a_lo,b_lo) */
                        ssa_emit_m_ext(ctx, 0u, 6, 6, b_lo);      /* a_hi*b_lo */
                        emit_add_phys(ctx, 7, 7, 6);
                        ssa_emit_m_ext(ctx, 0u, 6, b_hi, 5);      /* b_hi*a_lo */
                        emit_add_phys(ctx, 7, 7, 6);
                        ssa_emit_m_ext(ctx, 0u, 5, 5, b_lo);      /* lo */
                        ssa_commit_lo(ctx, sc, in->result, 5);
                        ssa_commit_hi(ctx, sc, in->result, 7);
                    } else if (!op0_spill && op1_spill) {
                        const uint8_t a_lo = sc->physical_lo[in->operand[0]];
                        const uint8_t a_hi = sc->physical_hi[in->operand[0]];
                        const uint8_t b_lo = ssa_read_lo(ctx, sc, in->operand[1], 7);
                        ssa_emit_m_ext(ctx, 3u, 5, a_lo, b_lo);   /* acc in x5 */
                        ssa_emit_m_ext(ctx, 0u, 6, a_hi, b_lo);
                        emit_add_phys(ctx, 5, 5, 6);
                        const uint8_t b_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                        ssa_emit_m_ext(ctx, 0u, 6, b_hi, a_lo);
                        emit_add_phys(ctx, 5, 5, 6);
                        ssa_emit_m_ext(ctx, 0u, 6, b_lo, a_lo);   /* lo in x6 */
                        ssa_commit_lo(ctx, sc, in->result, 6);
                        ssa_commit_hi(ctx, sc, in->result, 5);
                    } else {
                        /* Both operands spilled: x5/x6/x7 plus the result's own
                           spill slot (never read before the final commit) or,
                           when the result lives in physical registers, the hi
                           destination register as accumulator. */
                        const uint8_t b_lo = ssa_read_lo(ctx, sc, in->operand[1], 7);
                        if (!res_spill) {
                            const uint8_t acc = sc->physical_hi[in->result];
                            ssa_emit_m_ext(ctx, 3u, acc, 5, b_lo);    /* acc = mulhu(a_lo,b_lo) */
                            const uint8_t a_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                            ssa_emit_m_ext(ctx, 0u, 7, a_hi, b_lo);
                            emit_add_phys(ctx, acc, acc, 7);
                            const uint8_t b_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                            ssa_emit_m_ext(ctx, 0u, 7, b_hi, 5);
                            emit_add_phys(ctx, acc, acc, 7);
                            const uint8_t a_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                            const uint8_t b_lo2 = ssa_read_lo(ctx, sc, in->operand[1], 6);
                            ssa_emit_m_ext(ctx, 0u, 5, a_lo, b_lo2);  /* lo */
                            ssa_commit_lo(ctx, sc, in->result, 5);
                            ssa_commit_hi(ctx, sc, in->result, acc);
                        } else {
                            const int16_t slot = (int16_t)(sc->spill_slots[in->result] * 8u);
                            emit_sw_phys(ctx, b_lo, slot, 2);          /* save b_lo */
                            ssa_emit_m_ext(ctx, 3u, 7, 5, 7);          /* acc = mulhu(a_lo,b_lo) */
                            emit_sw_phys(ctx, 7, (int16_t)(slot + 4), 2);
                            emit_lw_phys(ctx, 7, slot, 2);             /* b_lo */
                            ssa_emit_m_ext(ctx, 0u, 7, 6, 7);          /* a_hi*b_lo */
                            emit_lw_phys(ctx, 6, (int16_t)(slot + 4), 2);
                            emit_add_phys(ctx, 7, 6, 7);               /* acc + term2 */
                            const uint8_t b_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                            ssa_emit_m_ext(ctx, 0u, 6, b_hi, 5);       /* b_hi*a_lo */
                            emit_add_phys(ctx, 7, 7, 6);
                            emit_lw_phys(ctx, 6, slot, 2);             /* b_lo */
                            ssa_emit_m_ext(ctx, 0u, 5, 5, 6);          /* lo */
                            ssa_commit_lo(ctx, sc, in->result, 5);
                            ssa_commit_hi(ctx, sc, in->result, 7);
                        }
                    }
                    break;
                }
                case 0x33: case 0x34: case 0x36: case 0x37: { /* DIVS/REMS/DIVU/REMU.I64 via helpers */
                    const uint8_t p0_lo = ssa_read_lo(ctx, sc, in->operand[0], 10);
                    if (p0_lo != 10u) emit_addi_phys(ctx, 10, p0_lo, 0);
                    const uint8_t p0_hi = ssa_read_hi(ctx, sc, in->operand[0], 11);
                    if (p0_hi != 11u) emit_addi_phys(ctx, 11, p0_hi, 0);
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[1], 12);
                    if (p1_lo != 12u) emit_addi_phys(ctx, 12, p1_lo, 0);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[1], 13);
                    if (p1_hi != 13u) emit_addi_phys(ctx, 13, p1_hi, 0);
                    if (op == 0x33u) emit_call_helper(ctx, (uintptr_t)&jit_helper_divs64);
                    else if (op == 0x34u) emit_call_helper(ctx, (uintptr_t)&jit_helper_rems64);
                    else if (op == 0x36u) emit_call_helper(ctx, (uintptr_t)&jit_helper_divu64);
                    else emit_call_helper(ctx, (uintptr_t)&jit_helper_remu64);
                    ssa_commit_lo(ctx, sc, in->result, 10);
                    ssa_commit_hi(ctx, sc, in->result, 11);
                    break;
                }
                case 0x3B: case 0x3C: case 0x3D: { /* SHL/SHR/USHR.I64: shamt = lo(op1) & 63 */
                    if (sc->physical_lo[in->operand[0]] == ESPB_RISCV_SSA_NO_PHYS) {
                        const int16_t s0 = (int16_t)(sc->spill_slots[in->operand[0]] * 8u);
                        emit_lw_phys(ctx, 5, s0, 2);
                        emit_lw_phys(ctx, 6, (int16_t)(s0 + 4), 2);
                    } else {
                        emit_addi_phys(ctx, 5, sc->physical_lo[in->operand[0]], 0);
                        emit_addi_phys(ctx, 6, sc->physical_hi[in->operand[0]], 0);
                    }
                    if (sc->physical_lo[in->operand[1]] == ESPB_RISCV_SSA_NO_PHYS) {
                        emit_lw_phys(ctx, 7, (int16_t)(sc->spill_slots[in->operand[1]] * 8u), 2);
                    } else {
                        emit_addi_phys(ctx, 7, sc->physical_lo[in->operand[1]], 0);
                    }
                    ssa_emit_andi(ctx, 7, 7, 63);
                    emit_addi_phys(ctx, 10, 0, 32);

                    const uint32_t brz_off = (uint32_t)ctx->offset;
                    emit_beq_phys(ctx, 7, 0, 0);            /* sh == 0 -> END */
                    const uint32_t brlt_off = (uint32_t)ctx->offset;
                    emit_bltu_phys(ctx, 7, 10, 0);          /* sh < 32 -> LT32 */
                    const uint32_t breq_off = (uint32_t)ctx->offset;
                    emit_beq_phys(ctx, 7, 10, 0);           /* sh == 32 -> EQ32 */

                    /* GT32: sh > 32 */
                    emit_sub_phys(ctx, 7, 7, 10);
                    if (op == 0x3Bu) {
                        emit_sll_phys(ctx, 6, 5, 7);        /* hi = lo << (sh-32) */
                        emit_addi_phys(ctx, 5, 0, 0);       /* lo = 0 */
                    } else if (op == 0x3Cu) {
                        emit_sra_phys(ctx, 5, 6, 7);        /* lo = hi >>a (sh-32) */
                        emit_srai_phys(ctx, 6, 6, 31u);     /* hi = sign */
                    } else {
                        emit_srl_phys(ctx, 5, 6, 7);        /* lo = hi >>l (sh-32) */
                        emit_addi_phys(ctx, 6, 0, 0);       /* hi = 0 */
                    }
                    const uint32_t j1_off = (uint32_t)ctx->offset;
                    emit_jal_phys(ctx, 0, 0);

                    /* LT32: 0 < sh < 32 */
                    if (op == 0x3Bu) {
                        emit_sub_phys(ctx, 11, 10, 7);      /* 32 - sh */
                        emit_srl_phys(ctx, 11, 5, 11);      /* carry = lo >> (32-sh) */
                        emit_sll_phys(ctx, 6, 6, 7);        /* hi <<= sh */
                        emit_or_phys(ctx, 6, 6, 11);
                        emit_sll_phys(ctx, 5, 5, 7);        /* lo <<= sh */
                    } else {
                        emit_sub_phys(ctx, 11, 10, 7);      /* 32 - sh */
                        emit_sll_phys(ctx, 11, 6, 11);      /* carry = hi << (32-sh) */
                        emit_srl_phys(ctx, 5, 5, 7);        /* lo >>l sh */
                        emit_or_phys(ctx, 5, 5, 11);
                        if (op == 0x3Cu) emit_sra_phys(ctx, 6, 6, 7);
                        else emit_srl_phys(ctx, 6, 6, 7);
                    }
                    const uint32_t j2_off = (uint32_t)ctx->offset;
                    emit_jal_phys(ctx, 0, 0);

                    /* EQ32: sh == 32 */
                    if (op == 0x3Bu) {
                        emit_addi_phys(ctx, 6, 5, 0);       /* hi = lo */
                        emit_addi_phys(ctx, 5, 0, 0);       /* lo = 0 */
                    } else if (op == 0x3Cu) {
                        emit_srai_phys(ctx, 5, 6, 31u);
                        emit_srai_phys(ctx, 6, 6, 31u);
                    } else {
                        emit_addi_phys(ctx, 5, 6, 0);       /* lo = hi */
                        emit_addi_phys(ctx, 6, 0, 0);       /* hi = 0 */
                    }

                    const uint32_t lt32_off = j1_off + 4u;      /* LT32 entry */
                    const uint32_t eq32_off = j2_off + 4u;      /* EQ32 entry */
                    const uint32_t end_off = (uint32_t)ctx->offset;
                    const int32_t brz_rel = (int32_t)(end_off - brz_off);
                    const int32_t brlt_rel = (int32_t)(lt32_off - brlt_off);
                    const int32_t breq_rel = (int32_t)(eq32_off - breq_off);
                    if (brz_rel >= 4096 || brlt_rel >= 4096 || breq_rel >= 4096) {
                        ok = false;
                        break;
                    }
                    uint32_t ins = encode_branch_instr(0b000, 7, 0, (int16_t)brz_rel);
                    memcpy(ctx->buffer + brz_off, &ins, sizeof(ins));
                    ins = encode_branch_instr(0b110, 7, 10, (int16_t)brlt_rel);
                    memcpy(ctx->buffer + brlt_off, &ins, sizeof(ins));
                    ins = encode_branch_instr(0b000, 7, 10, (int16_t)breq_rel);
                    memcpy(ctx->buffer + breq_off, &ins, sizeof(ins));
                    ins = encode_jal_instr(0, (int32_t)(end_off - j1_off));
                    memcpy(ctx->buffer + j1_off, &ins, sizeof(ins));
                    ins = encode_jal_instr(0, (int32_t)(end_off - j2_off));
                    memcpy(ctx->buffer + j2_off, &ins, sizeof(ins));

                    ssa_commit_lo(ctx, sc, in->result, 5);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x38: case 0x39: case 0x3A: {
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p2_lo = (in->operand[1] == in->operand[0]) ? p1_lo : ssa_read_lo(ctx, sc, in->operand[1], 6);
                    if (op == 0x38) emit_and_phys(ctx, 7, p1_lo, p2_lo);
                    else if (op == 0x39) emit_or_phys(ctx, 7, p1_lo, p2_lo);
                    else ssa_emit_xor(ctx, 7, p1_lo, p2_lo);
                    const bool any_spill =
                        (sc->physical_lo[in->result] == ESPB_RISCV_SSA_NO_PHYS) ||
                        (sc->physical_lo[in->operand[0]] == ESPB_RISCV_SSA_NO_PHYS) ||
                        (sc->physical_lo[in->operand[1]] == ESPB_RISCV_SSA_NO_PHYS);
                    if (any_spill) ssa_commit_lo(ctx, sc, in->result, 7);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 5);
                    const uint8_t p2_hi = (in->operand[1] == in->operand[0]) ? p1_hi : ssa_read_hi(ctx, sc, in->operand[1], 6);
                    if (op == 0x38) emit_and_phys(ctx, 6, p1_hi, p2_hi);
                    else if (op == 0x39) emit_or_phys(ctx, 6, p1_hi, p2_hi);
                    else ssa_emit_xor(ctx, 6, p1_hi, p2_hi);
                    if (!any_spill) ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x3E: {
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    ssa_emit_xori(ctx, 7, p1_lo, -1);
                    ssa_emit_xori(ctx, 6, p1_hi, -1);
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x50: { /* ADD.I64.IMM8 */
                    const int8_t simm = (int8_t)opc_bytes[3];
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    emit_addi_phys(ctx, 7, p1_lo, simm);
                    if (simm > 0) {
                        emit_sltu_phys(ctx, 5, 7, p1_lo); /* carry */
                        emit_add_phys(ctx, 6, p1_hi, 5);
                    } else if (simm < 0) {
                        emit_sltu_phys(ctx, 5, p1_lo, 7); /* borrow */
                        emit_sub_phys(ctx, 6, p1_hi, 5);
                    } else {
                        if (p1_hi != 6u) emit_addi_phys(ctx, 6, p1_hi, 0);
                    }
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x51: { /* SUB.I64.IMM8 */
                    const int8_t simm = (int8_t)opc_bytes[3];
                    const int16_t neg_imm = (int16_t)(-simm);
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    emit_addi_phys(ctx, 7, p1_lo, neg_imm);
                    if (simm > 0) {
                        emit_sltu_phys(ctx, 5, p1_lo, 7); /* borrow */
                        emit_sub_phys(ctx, 6, p1_hi, 5);
                    } else if (simm < 0) {
                        emit_sltu_phys(ctx, 5, 7, p1_lo); /* carry */
                        emit_add_phys(ctx, 6, p1_hi, 5);
                    } else {
                        if (p1_hi != 6u) emit_addi_phys(ctx, 6, p1_hi, 0);
                    }
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x52: { /* MUL.I64.IMM8 */
                    const int8_t simm = (int8_t)opc_bytes[3];
                    const bool op0_spill =
                        (sc->physical_lo[in->operand[0]] == ESPB_RISCV_SSA_NO_PHYS);
                    if (op0_spill) {
                        (void)ssa_read_lo(ctx, sc, in->operand[0], 5);  /* x5 = lo */
                        emit_addi_phys(ctx, 6, 0, (int16_t)simm);       /* x6 = imm (sext) */
                        ssa_emit_m_ext(ctx, 3u, 7, 5, 6);               /* acc = mulhu(lo, imm) */
                        if (simm < 0) emit_sub_phys(ctx, 7, 7, 5);      /* acc += (-1)*lo */
                        (void)ssa_read_hi(ctx, sc, in->operand[0], 5);  /* x5 = hi */
                        ssa_emit_m_ext(ctx, 0u, 5, 5, 6);               /* hi * imm */
                        emit_add_phys(ctx, 7, 7, 5);
                        (void)ssa_read_lo(ctx, sc, in->operand[0], 5);  /* x5 = lo */
                        ssa_emit_m_ext(ctx, 0u, 5, 5, 6);               /* lo * imm */
                    } else {
                        const uint8_t a_lo = sc->physical_lo[in->operand[0]];
                        const uint8_t a_hi = sc->physical_hi[in->operand[0]];
                        emit_addi_phys(ctx, 6, 0, (int16_t)simm);       /* x6 = imm (sext) */
                        ssa_emit_m_ext(ctx, 3u, 7, a_lo, 6);            /* acc = mulhu(lo, imm) */
                        if (simm < 0) emit_sub_phys(ctx, 7, 7, a_lo);   /* acc += (-1)*lo */
                        ssa_emit_m_ext(ctx, 0u, 5, a_hi, 6);            /* hi * imm */
                        emit_add_phys(ctx, 7, 7, 5);
                        ssa_emit_m_ext(ctx, 0u, 5, a_lo, 6);            /* lo * imm */
                    }
                    ssa_commit_lo(ctx, sc, in->result, 5);
                    ssa_commit_hi(ctx, sc, in->result, 7);
                    break;
                }
                case 0x53: case 0x54: case 0x55: case 0x56: { /* DIVS/DIVU/REMS/REMU.I64.IMM8 via helpers */
                    const int8_t simm = (int8_t)opc_bytes[3];
                    if (simm == 0) { /* legacy path raises the divide-by-zero error */
                        ok = false;
                        break;
                    }
                    const uint8_t p0_lo = ssa_read_lo(ctx, sc, in->operand[0], 10);
                    if (p0_lo != 10u) emit_addi_phys(ctx, 10, p0_lo, 0);
                    const uint8_t p0_hi = ssa_read_hi(ctx, sc, in->operand[0], 11);
                    if (p0_hi != 11u) emit_addi_phys(ctx, 11, p0_hi, 0);
                    if (op == 0x54u || op == 0x56u) {
                        ssa_emit_li32(ctx, 12, (int32_t)(uint8_t)opc_bytes[3]); /* zext */
                        emit_addi_phys(ctx, 13, 0, 0);
                    } else {
                        ssa_emit_li32(ctx, 12, (int32_t)simm); /* sext */
                        if (simm < 0) emit_addi_phys(ctx, 13, 0, -1);
                        else emit_addi_phys(ctx, 13, 0, 0);
                    }
                    if (op == 0x53u) emit_call_helper(ctx, (uintptr_t)&jit_helper_divs64);
                    else if (op == 0x54u) emit_call_helper(ctx, (uintptr_t)&jit_helper_divu64);
                    else if (op == 0x55u) emit_call_helper(ctx, (uintptr_t)&jit_helper_rems64);
                    else emit_call_helper(ctx, (uintptr_t)&jit_helper_remu64);
                    ssa_commit_lo(ctx, sc, in->result, 10);
                    ssa_commit_hi(ctx, sc, in->result, 11);
                    break;
                }
                case 0x58: { /* SHRU.I64.IMM8 */
                    const uint8_t sh = (uint8_t)(opc_bytes[3] & 63u);
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    if (sh == 0u) {
                        emit_addi_phys(ctx, 7, p1_lo, 0);
                        if (p1_hi != 6u) emit_addi_phys(ctx, 6, p1_hi, 0);
                    } else if (sh < 32u) {
                        emit_srli_phys(ctx, 7, p1_lo, sh);
                        emit_slli_phys(ctx, 5, p1_hi, (uint8_t)(32u - sh));
                        emit_or_phys(ctx, 7, 7, 5);
                        emit_srli_phys(ctx, 6, p1_hi, sh);
                    } else if (sh == 32u) {
                        emit_addi_phys(ctx, 7, p1_hi, 0);
                        emit_addi_phys(ctx, 6, 0, 0);
                    } else {
                        emit_srli_phys(ctx, 7, p1_hi, (uint8_t)(sh - 32u));
                        emit_addi_phys(ctx, 6, 0, 0);
                    }
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x90: { /* TRUNC.I64.I32 */
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (pd != p1_lo) emit_addi_phys(ctx, pd, p1_lo, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x92: case 0x94: case 0x95: case 0x9C: case 0x9D: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    emit_slli_phys(ctx, pd, p1, 24u);
                    emit_srai_phys(ctx, pd, pd, 24u);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x93: case 0x9F: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    emit_slli_phys(ctx, pd, p1, 16u);
                    emit_srai_phys(ctx, pd, pd, 16u);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x96: case 0x97: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    emit_instr(ctx, (0xFFu << 20) | ((uint32_t)p1 << 15) | (0b111u << 12) | ((uint32_t)pd << 7) | 0b0010011u);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x99: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    emit_slli_phys(ctx, pd, p1, 16u);
                    emit_srli_phys(ctx, pd, pd, 16u);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x98: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_instr(ctx, (0xFFu << 20) | ((uint32_t)p1 << 15) | (0b111u << 12) | (7u << 7) | 0b0010011u);
                    emit_addi_phys(ctx, 6, 0, 0);
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x9B: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 7, p1, 0);
                    emit_addi_phys(ctx, 6, 0, 0);
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x9E: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_slli_phys(ctx, 7, p1, 24u);
                    emit_srai_phys(ctx, 7, 7, 24u);
                    emit_srai_phys(ctx, 6, 7, 31u);
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0xA0: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_slli_phys(ctx, 7, p1, 16u);
                    emit_srai_phys(ctx, 7, 7, 16u);
                    emit_srai_phys(ctx, 6, 7, 31u);
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0xA1: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 7, p1, 0);
                    emit_srai_phys(ctx, 6, p1, 31u);
                    ssa_commit_lo(ctx, sc, in->result, 7);
                    ssa_commit_hi(ctx, sc, in->result, 6);
                    break;
                }
                case 0x80: case 0x81: case 0x82: case 0x83:
                case 0x84: case 0x88: case 0x89: {
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 6);
                    uint8_t f3 = 2u;
                    if (op == 0x80u) f3 = 0u;
                    else if (op == 0x81u || op == 0x89u) f3 = 4u;
                    else if (op == 0x82u) f3 = 1u;
                    else if (op == 0x83u) f3 = 5u;
                    ssa_emit_mem_load(ctx, f3, pd, base, off);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x85: {
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    if (off < -2048 || off + 4 > 2047) {
                        const uint8_t base = ssa_read_lo(ctx, sc, in->operand[0], 5);
                        ssa_emit_li32(ctx, 7, (int32_t)off);
                        emit_add_phys(ctx, 7, base, 7);
                        emit_lw_phys(ctx, 5, 0, 7);
                        emit_lw_phys(ctx, 6, 4, 7);
                        ssa_commit_lo(ctx, sc, in->result, 5);
                        ssa_commit_hi(ctx, sc, in->result, 6);
                    } else {
                        const uint8_t base = ssa_read_lo(ctx, sc, in->operand[0], 5);
                        emit_lw_phys(ctx, 7, off, base);
                        emit_lw_phys(ctx, 6, (int16_t)(off + 4), base);
                        ssa_commit_lo(ctx, sc, in->result, 7);
                        ssa_commit_hi(ctx, sc, in->result, 6);
                    }
                    break;
                }
                case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: {
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base = ssa_read_lo(ctx, sc, in->operand[1], 5);
                    const uint8_t val = ssa_read_lo(ctx, sc, in->operand[0], 6);
                    const uint8_t f3 = (op == 0x70u || op == 0x71u) ? 0u : ((op == 0x72u || op == 0x73u) ? 1u : 2u);
                    ssa_emit_mem_store(ctx, f3, val, base, off);
                    break;
                }
                case 0x76: {
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    if (off < -2048 || off + 4 > 2047) {
                        const uint8_t base = ssa_read_lo(ctx, sc, in->operand[1], 5);
                        ssa_emit_li32(ctx, 7, (int32_t)off);
                        emit_add_phys(ctx, 7, base, 7);
                        const uint8_t v_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                        const uint8_t v_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                        emit_sw_phys(ctx, v_lo, 0, 7);
                        emit_sw_phys(ctx, v_hi, 4, 7);
                    } else {
                        const uint8_t base = ssa_read_lo(ctx, sc, in->operand[1], 5);
                        const uint8_t v_lo = ssa_read_lo(ctx, sc, in->operand[0], 6);
                        emit_sw_phys(ctx, v_lo, off, base);
                        const uint8_t v_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                        emit_sw_phys(ctx, v_hi, (int16_t)(off + 4), base);
                    }
                    break;
                }
                case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4:
                case 0xC5: case 0xC6: case 0xC7: case 0xC8: case 0xC9: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p2 = (in->operand[1] == in->operand[0]) ? p1 : ssa_read_lo(ctx, sc, in->operand[1], 6);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    switch (op) {
                        case 0xC0: ssa_emit_xor(ctx, 7, p1, p2); ssa_emit_sltiu(ctx, pd, 7, 1); break;
                        case 0xC1: ssa_emit_xor(ctx, 7, p1, p2); emit_sltu_phys(ctx, pd, 0u, 7u); break;
                        case 0xC2: ssa_emit_slt(ctx, pd, p1, p2); break;
                        case 0xC3: ssa_emit_slt(ctx, pd, p2, p1); break;
                        case 0xC4: ssa_emit_slt(ctx, 7, p2, p1); ssa_emit_xori(ctx, pd, 7, 1); break;
                        case 0xC5: ssa_emit_slt(ctx, 7, p1, p2); ssa_emit_xori(ctx, pd, 7, 1); break;
                        case 0xC6: emit_sltu_phys(ctx, pd, p1, p2); break;
                        case 0xC7: emit_sltu_phys(ctx, pd, p2, p1); break;
                        case 0xC8: emit_sltu_phys(ctx, 7, p2, p1); ssa_emit_xori(ctx, pd, 7, 1); break;
                        case 0xC9: emit_sltu_phys(ctx, 7, p1, p2); ssa_emit_xori(ctx, pd, 7, 1); break;
                        default: ok = false; break;
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xCA: case 0xCB: {
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t p2_lo = (in->operand[1] == in->operand[0]) ? p1_lo : ssa_read_lo(ctx, sc, in->operand[1], 6);
                    ssa_emit_xor(ctx, 7, p1_lo, p2_lo);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], 5);
                    const uint8_t p2_hi = (in->operand[1] == in->operand[0]) ? p1_hi : ssa_read_hi(ctx, sc, in->operand[1], 6);
                    ssa_emit_xor(ctx, 6, p1_hi, p2_hi);
                    emit_or_phys(ctx, 7, 7, 6);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (op == 0xCAu) ssa_emit_sltiu(ctx, pd, 7, 1);
                    else emit_sltu_phys(ctx, pd, 0u, 7u);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xBE: case 0xD4: case 0xD6: {
                    const uint8_t pcond = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pt = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    const uint8_t pf = ssa_read_lo(ctx, sc, in->operand[2], 7);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    const uint32_t beq_off = (uint32_t)ctx->offset;
                    emit_beq_phys(ctx, pcond, 0u, 0);
                    if (pd != pt) emit_addi_phys(ctx, pd, pt, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    const uint32_t j_done = (uint32_t)ctx->offset;
                    emit_jal_phys(ctx, 0, 0);
                    const int32_t false_rel = (int32_t)(ctx->offset - beq_off);
                    uint32_t beq_ins = encode_branch_instr(0b000u, pcond, 0u, (int16_t)false_rel);
                    memcpy(ctx->buffer + beq_off, &beq_ins, sizeof(beq_ins));
                    if (pd != pf) emit_addi_phys(ctx, pd, pf, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    uint32_t jal_ins = encode_jal_instr(0, (int32_t)(ctx->offset - j_done));
                    memcpy(ctx->buffer + j_done, &jal_ins, sizeof(jal_ins));
                    break;
                }
                case 0xBF: case 0xD5: {
                    const uint8_t pcond = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint8_t pt_lo = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    const uint8_t pf_lo = ssa_read_lo(ctx, sc, in->operand[2], 7);
                    const uint8_t pt_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                    const uint8_t pf_hi = ssa_read_hi(ctx, sc, in->operand[2], 7);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 5);
                    const uint32_t beq_off = (uint32_t)ctx->offset;
                    emit_beq_phys(ctx, pcond, 0u, 0);
                    if (pd_lo != pt_lo) emit_addi_phys(ctx, pd_lo, pt_lo, 0);
                    if (pd_hi != pt_hi) emit_addi_phys(ctx, pd_hi, pt_hi, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    const uint32_t j_done = (uint32_t)ctx->offset;
                    emit_jal_phys(ctx, 0, 0);
                    const int32_t false_rel = (int32_t)(ctx->offset - beq_off);
                    uint32_t beq_ins = encode_branch_instr(0b000u, pcond, 0u, (int16_t)false_rel);
                    memcpy(ctx->buffer + beq_off, &beq_ins, sizeof(beq_ins));
                    if (pd_lo != pf_lo) emit_addi_phys(ctx, pd_lo, pf_lo, 0);
                    if (pd_hi != pf_hi) emit_addi_phys(ctx, pd_hi, pf_hi, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    uint32_t jal_ins = encode_jal_instr(0, (int32_t)(ctx->offset - j_done));
                    memcpy(ctx->buffer + j_done, &jal_ins, sizeof(jal_ins));
                    break;
                }
                default:
                    ok = false;
                    break;
            }

            /* Non-branch block end: resolve edge moves and fallthrough/jump. */
            if (ok && idx == last && an->decoded.branch_kind == 0u) {
                const uint16_t fall_blk = (last + 1u < insn_count && sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                    ? sc->insn_to_block[last + 1u] : UINT16_MAX;
                if (fall_blk == UINT16_MAX) {
                    emit_addi_phys(ctx, 10, 0, 0);
                    emit_addi_phys(ctx, 11, 0, 0);
                    if (emit_index + 1u != block_count) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u, 0u, 0u, 0u)) ok = false;
                    }
                } else {
                    const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                    ssa_emit_parallel_moves(ctx, moves, fall_moves);
                    if (fall_blk != next_emitted_block) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_jal_phys(ctx, 0, 0);
                        if (!ssa_add_patch(sc, j_off, fall_blk, 0u, 0u, 0u, 0u)) ok = false;
                    }
                }
            }
        }
    }

    if (!ok || ctx->offset + 48u > ctx->capacity) {
        heap_caps_free(sc);
        RISCV_SSA_REJECT();
    }

    /* 5. Shared epilogue + branch patching. */
    const uint32_t epilogue_off = (uint32_t)ctx->offset;
    uint32_t skip_wb_off = UINT32_MAX;
    if (internal_abi) {
        skip_wb_off = (uint32_t)ctx->offset;
        emit_beq_phys(ctx, 31u, 0u, 0);
    }
    emit_sw_phys(ctx, 10, 0, 31);
    emit_sw_phys(ctx, 11u, 4, 31);
    if (skip_wb_off != UINT32_MAX) {
        uint32_t beq_ins = encode_branch_instr(0b000u, 31u, 0u, (int16_t)(ctx->offset - skip_wb_off));
        memcpy(ctx->buffer + skip_wb_off, &beq_ins, sizeof(beq_ins));
    }
    for (uint8_t k = saved_count; k > 0u; --k) {
        const uint8_t idx_s = (uint8_t)(k - 1u);
        emit_lw_phys(ctx, saved_regs[idx_s], (int16_t)(spill_bytes + idx_s * 4u), 2);
    }
    if (sc->has_call) {
        emit_lw_phys(ctx, 1, call_ra_off, 2);
    }
    if (total_frame_size != 0u) emit_addi_phys(ctx, 2, 2, (int16_t)total_frame_size);
    emit_jalr_phys(ctx, 0, 1, 0);

    for (uint16_t p = 0; p < sc->patch_count; ++p) {
        const uint32_t target = (sc->patches[p].target_block == UINT16_MAX)
            ? epilogue_off : sc->block_native_off[sc->patches[p].target_block];
        const int32_t rel = (int32_t)target - (int32_t)sc->patches[p].patch_off;
        if (sc->patches[p].is_cond) {
            if (rel < -4096 || rel >= 4096) {
                heap_caps_free(sc);
                RISCV_SSA_REJECT();
            }
            uint32_t ins = encode_branch_instr(
                sc->patches[p].funct3, sc->patches[p].rs1, sc->patches[p].rs2, (int16_t)rel);
            memcpy(ctx->buffer + sc->patches[p].patch_off, &ins, sizeof(ins));
        } else {
            if (rel < -1048576 || rel >= 1048576) {
                heap_caps_free(sc);
                RISCV_SSA_REJECT();
            }
            uint32_t ins = encode_jal_instr(0, rel);
            memcpy(ctx->buffer + sc->patches[p].patch_off, &ins, sizeof(ins));
        }
    }

    const bool all_i32 = (agg_i64_mask == 0u);
    const bool fn_has_call = (sc->has_call != 0u);
    for (uint8_t v = 0; v < 16u; ++v) {
        if (v < num_args && entry_vals[v] != ESPB_JIT_IR_NO_VALUE &&
            sc->physical_lo[entry_vals[v]] != ESPB_RISCV_SSA_NO_PHYS) {
            jit_body->jit_vreg_phys_lo[v] = sc->physical_lo[entry_vals[v]];
            jit_body->jit_vreg_phys_hi[v] = (sc->intervals[entry_vals[v]].width == 64u)
                ? sc->physical_hi[entry_vals[v]] : 0u;
        } else {
            jit_body->jit_vreg_phys_lo[v] = 0u;
            jit_body->jit_vreg_phys_hi[v] = 0u;
        }
    }
    jit_body->jit_code_internal = (internal_abi && internal_entry_offset != SIZE_MAX)
        ? (void *)(exec_buffer + internal_entry_offset) : NULL;
    jit_body->jit_internal_abi = internal_abi ? 1u : 0u;
    jit_body->jit_num_args = num_args;
    jit_body->jit_max_reg_used = max_reg_used;
    jit_body->jit_internal_i32_abi = all_i32 ? 1u : 0u;
    jit_body->jit_compact_call_frame = true;
    jit_body->jit_call_zero_mask = fn_has_call ? 0xFFu : 0u;
    jit_body->jit_i32_high_clear_mask = 0u;

    RISCV_JIT_LOGI("[SSA-NATIVE] RISC-V SSA selected: func=%u blocks=%u insns=%u values=%u phis=%u spills=%u saved=0x%08" PRIx32 " bytes=%u\n",
           (unsigned)func_idx, (unsigned)block_count, (unsigned)insn_count,
           (unsigned)value_count, (unsigned)ir.phi_count, (unsigned)spill_count,
           used_callee_saved, (unsigned)ctx->offset);
    /* Function-level summary, always on: CI parses these lines from the QEMU
     * logs to verify the native SSA allocator actually ran, including its
     * PHI, spill and CALL coverage. */
    printf("[RISCV-SSA-USE] func=%u path=ssa_native phis=%u spills=%u call=%u direct=%u bytes=%u\n",
           (unsigned)func_idx, (unsigned)ir.phi_count, (unsigned)spill_count,
           (unsigned)sc->has_call, (unsigned)sc->direct_call_sites, (unsigned)ctx->offset);
    {
        /* TEMP DEBUG: dump generated SSA machine code for offline diffing. */
        printf("[SSA-CODE] func=%u bytes=%u\n", (unsigned)func_idx, (unsigned)ctx->offset);
        for (uint32_t off = 0; off < ctx->offset; off += 16) {
            printf("[SSA-BYTES] func=%u off=%04x", (unsigned)func_idx, off);
            for (uint32_t k = off; k < ctx->offset && k < off + 16; ++k) {
                printf(" %02x", exec_buffer[k]);
            }
            printf("\n");
        }
        fflush(stdout);
    }
    heap_caps_free(sc);
    return true;
}
#undef RISCV_SSA_REJECT
static bool jit_riscv_analyze_no_spill_and_allocate(const EspbFunctionBody *body,
                                                   uint8_t max_reg_used,
                                                   uint8_t num_args,
                                                   bool require_i64,
                                                   uint16_t *out_zero_mask,
                                                   uint8_t *out_high_clear_mask,
                                                   uint16_t *out_cmp_fuse_offsets,
                                                   uint16_t *out_cmp_fuse_count,
                                                   uint8_t *out_i64_mask,
                                                   uint8_t *out_phys_map,
                                                   uint8_t *out_saved_reg_count)
{
    enum { MAX_FASTPATH_INSNS = 128 };
    typedef EspbJitAnalysisInsn FastInsn;
    if (out_zero_mask) *out_zero_mask = 0xFFFFu;
    if (out_high_clear_mask) *out_high_clear_mask = 0xFF;
    if (out_cmp_fuse_count) *out_cmp_fuse_count = 0;
    if (out_i64_mask) *out_i64_mask = 0xFF;
    if (!body || !body->code || body->code_size == 0 || body->code_size > 1024 ||
        max_reg_used > 15 || num_args > 16 || (require_i64 && max_reg_used > 7) || num_args > (uint8_t)(max_reg_used + 1)) {
        return false;
    }

    FastInsn *insns = (FastInsn *)heap_caps_calloc(
        MAX_FASTPATH_INSNS, sizeof(*insns), MALLOC_CAP_8BIT);
    if (!insns) return false;
#define FASTPATH_REJECT() do { heap_caps_free(insns); return false; } while (0)


    uint16_t count = 0;
    const uint8_t *pc = body->code;
    const uint8_t *end = body->code + body->code_size;
    bool saw_i64 = false;

    while (pc < end) {
        if (count >= MAX_FASTPATH_INSNS) FASTPATH_REJECT();
        FastInsn *in = &insns[count++];
        memset(in, 0, sizeof(*in));
        in->offset = (uint16_t)(pc - body->code);
        in->decoded.target_index = -1;
        const uint8_t op = *pc++;
        in->decoded.opcode = op;
        uint8_t rd = 0, rs1 = 0, rs2 = 0;
        int16_t rel = 0;

        switch (op) {
            case 0x00: // NOP
            case 0x01: // NOP
                break;
            case 0x0F: // END returns v0; low and high halves are observable
                in->read_mask |= 0x0001u;
                in->decoded.operand_reg[0] = 0; in->decoded.operand_count = 1;
                in->high_read_mask |= 0x01;
                in->i64_mask |= 0x01;
                in->decoded.branch_kind = 3;
                break;
            case 0x02: // BR offset16
                if ((size_t)(end - pc) < 2) FASTPATH_REJECT();
                memcpy(&rel, pc, sizeof(rel));
                pc += 2;
                in->decoded.branch_kind = 1;
                break;
            case 0x03: // BR_IF Rcond, offset16
                if ((size_t)(end - pc) < 3 || pc[0] > max_reg_used) FASTPATH_REJECT();
                rs1 = *pc++;
                in->read_mask |= (UINT64_C(1) << rs1);
                in->decoded.operand_reg[0] = rs1; in->decoded.operand_count = 1;
                memcpy(&rel, pc, sizeof(rel));
                pc += 2;
                in->decoded.branch_kind = 2;
                break;
            case 0x18: // LDC.I32.IMM Rd, imm32
                if ((size_t)(end - pc) < 5 || pc[0] > max_reg_used) FASTPATH_REJECT();
                rd = *pc++;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                pc += 4;
                break;
            case 0x19: // LDC.I64.IMM Rd, imm64
                if ((size_t)(end - pc) < 9 || pc[0] > max_reg_used) FASTPATH_REJECT();
                rd = *pc++;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= (UINT64_C(1) << rd);
                pc += 8;
                saw_i64 = true;
                break;
            case 0x13: // MOV.64 Rd, Rs
                if ((size_t)(end - pc) < 2 || pc[0] > max_reg_used || pc[1] > max_reg_used) FASTPATH_REJECT();
                rd = *pc++; rs1 = *pc++;
                in->read_mask |= (UINT64_C(1) << rs1);
                in->decoded.operand_reg[0] = rs1; in->decoded.operand_count = 1;
                in->high_read_mask |= (UINT64_C(1) << rs1);
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << rs1));
                saw_i64 = true;
                break;
            case 0x21: // SUB.I32 Rd, Rs1, Rs2
            case 0x30: // ADD.I64 Rd, Rs1, Rs2
            case 0xC0: // CMP.EQ.I32 Rd, Rs1, Rs2
            case 0xC2: // CMP.LTS.I32 Rd, Rs1, Rs2
                if ((size_t)(end - pc) < 3 || pc[0] > max_reg_used || pc[1] > max_reg_used || pc[2] > max_reg_used) FASTPATH_REJECT();
                rd = *pc++; rs1 = *pc++; rs2 = *pc++;
                in->read_mask |= ((UINT64_C(1) << rs1) | (UINT64_C(1) << rs2));
                in->decoded.operand_reg[0] = rs1; in->decoded.operand_reg[1] = rs2; in->decoded.operand_count = 2;
                in->write_mask |= (UINT64_C(1) << rd);
                if (op == 0x30) {
                    in->high_read_mask |= ((UINT64_C(1) << rs1) | (UINT64_C(1) << rs2));
                    in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << rs1) | (UINT64_C(1) << rs2));
                    saw_i64 = true;
                } else {
                    in->i32_write_mask |= (UINT64_C(1) << rd);
                }
                break;
            case 0x40: // ADD.I32.IMM8 Rd, Rs, imm8
                if ((size_t)(end - pc) < 3 || pc[0] > max_reg_used || pc[1] > max_reg_used) FASTPATH_REJECT();
                rd = *pc++; rs1 = *pc++;
                in->read_mask |= (UINT64_C(1) << rs1);
                in->decoded.operand_reg[0] = rs1; in->decoded.operand_count = 1;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i32_write_mask |= (UINT64_C(1) << rd);
                pc++;
                break;
            case 0xA1: // SEXT.I32.I64 Rd, Rs
                if ((size_t)(end - pc) < 2 || pc[0] > max_reg_used || pc[1] > max_reg_used) FASTPATH_REJECT();
                rd = *pc++; rs1 = *pc++;
                in->read_mask |= (UINT64_C(1) << rs1);
                in->decoded.operand_reg[0] = rs1; in->decoded.operand_count = 1;
                in->write_mask |= (UINT64_C(1) << rd);
                in->i64_mask |= (UINT64_C(1) << rd);
                saw_i64 = true;
                break;
            default:
                FASTPATH_REJECT();
        }

        in->decoded.result_reg[0] = rd;
        in->decoded.result_count = (in->write_mask != 0u);
        in->target_offset = (uint16_t)(pc - body->code);
        if (in->decoded.branch_kind == 1 || in->decoded.branch_kind == 2) {
            int32_t target = (int32_t)in->offset + (int32_t)rel;
            if (target < 0 || target > (int32_t)body->code_size) FASTPATH_REJECT();
            in->target_offset = (uint16_t)target;
            if (target == (int32_t)body->code_size) {
                in->read_mask |= 0x0001u;
                in->decoded.operand_reg[0] = 0; in->decoded.operand_count = 1;
                in->high_read_mask |= 0x01;
            }
        }
        /* Materialize widths only after control-flow decoding has added
           synthetic exit operands. Otherwise a branch to function exit could
           reach SSA lowering with a source slot whose width is still zero. */
        if (!espb_jit_analysis_materialize_widths(in, max_reg_used)) FASTPATH_REJECT();
        /* Validate the persistent shared record in place; do not keep a
           second normalized instruction stream beside the analysis records. */
        {
            EspbJitIRInsn lowered;
            EspbJitIRInsnSemantics semantics;
            if (!espb_jit_ir_lower_decoded_insns(
                    &in->decoded, 1u, (uint8_t)(max_reg_used + 1u),
                    &lowered, &semantics)) FASTPATH_REJECT();
        }
    }

    if ((require_i64 && !saw_i64) || count == 0) FASTPATH_REJECT();
    if (!espb_jit_analysis_validate_operands(insns, count, max_reg_used)) FASTPATH_REJECT();

    // Resolve branch targets to instruction indices; branches to code end are exits.
    for (uint16_t i = 0; i < count; i++) {
        if (insns[i].decoded.branch_kind != 1 && insns[i].decoded.branch_kind != 2) continue;
        if (insns[i].target_offset == body->code_size) continue;
        bool found = false;
        for (uint16_t j = 0; j < count; j++) {
            if (insns[j].offset == insns[i].target_offset) {
                insns[i].decoded.target_index = (int16_t)j;
                found = true;
                break;
            }
        }
        if (!found) FASTPATH_REJECT();
    }

    // Forward must-analysis: a bit is set only when the vreg is initialized on
    // every path reaching the instruction. This permits safe selective zeroing.
    uint64_t in_mask[MAX_FASTPATH_INSNS] = {0};
    uint8_t reachable[(MAX_FASTPATH_INSNS + 7u) / 8u] = {0};
    uint8_t initialized[(MAX_FASTPATH_INSNS + 7u) / 8u] = {0};
    uint16_t reach_queue[MAX_FASTPATH_INSNS];
    if (!espb_jit_analysis_build_reachable(insns, count, reachable, reach_queue)) FASTPATH_REJECT();

    const uint64_t entry_mask = num_args >= 64u
        ? UINT64_MAX : ((UINT64_C(1) << num_args) - 1u);
    if (!espb_jit_analysis_definite_init(insns, count, reachable,
                                         entry_mask, in_mask, initialized)) FASTPATH_REJECT();

    uint64_t zero_mask = 0;
    for (uint16_t i = 0; i < count; i++) {
        if (espb_jit_analysis_reachable(reachable, i)) zero_mask |= insns[i].read_mask & ~in_mask[i];
    }
    const uint64_t valid_mask = max_reg_used == 63u ? UINT64_MAX : ((UINT64_C(1) << (max_reg_used + 1u)) - 1u);
    if (out_zero_mask) *out_zero_mask = (uint16_t)(zero_mask & valid_mask);

    // Backward liveness of the high 32-bit word. An I32 write only needs an
    // explicit high-word clear when that high word is read before the next write.
    /* The forward definite-init array is dead after zero_mask extraction.
       Reuse it for high-word liveness instead of another 128-byte stack array. */
    uint64_t *high_in = in_mask;
    if (!espb_jit_analysis_high_liveness(insns, count, reachable, high_in)) FASTPATH_REJECT();

    uint8_t high_clear_mask = 0;
    for (uint16_t i = 0; i < count; i++) {
        if (!espb_jit_analysis_reachable(reachable, i)) continue;
        uint64_t high_live_out = 0;
        if (insns[i].decoded.branch_kind == 1 || insns[i].decoded.branch_kind == 2) {
            int16_t dst = insns[i].decoded.target_index;
            if (dst >= 0 && dst < (int16_t)count &&
                espb_jit_analysis_reachable(reachable, (uint16_t)dst)) high_live_out |= high_in[dst];
        }
        if ((insns[i].decoded.branch_kind == 0 || insns[i].decoded.branch_kind == 2) && i + 1 < count &&
            espb_jit_analysis_reachable(reachable, (uint16_t)(i + 1))) high_live_out |= high_in[i + 1];
        high_clear_mask |= (uint8_t)(insns[i].i32_write_mask & high_live_out);
    }
    if (out_high_clear_mask) *out_high_clear_mask = (uint8_t)(high_clear_mask & valid_mask);

    /* high_in is dead after high_clear_mask extraction; reuse the same storage
       for full-register liveness. */
    uint64_t *live_in = in_mask;
    if (!espb_jit_analysis_liveness(insns, count, reachable, live_in)) FASTPATH_REJECT();

    uint8_t i64_mask = 0;
    for (uint16_t i = 0; i < count; i++) if (espb_jit_analysis_reachable(reachable, i)) i64_mask |= insns[i].i64_mask;
    if (out_i64_mask) *out_i64_mask = (uint8_t)(i64_mask & valid_mask);

    /* For the I32-only subset, build a real whole-function register
       assignment from CFG liveness. Bytecode vreg numbers are names only:
       simultaneously-live values get distinct physical registers, while
       disjoint live ranges reuse them. Keep a0 fixed for the ABI return v0. */
    if (!require_i64 && out_phys_map) {
        static const uint8_t phys_pool[16] = {
            10, 11, 12, 13, 14, 15, 16, 17,
            19, 20, 21, 22, 23, 24, 25, 26
        };
        uint16_t interference[16] = {0};
        uint16_t active_mask = ((UINT64_C(1) << (max_reg_used + 1u)) - 1u);
        memset(out_phys_map, 0, 16);
        if (out_saved_reg_count) *out_saved_reg_count = 0;
        live_in[0] |= (num_args >= 64u) ? UINT64_MAX : ((UINT64_C(1) << num_args) - 1u);

        for (uint16_t i = 0; i < count; ++i) {
            if (!espb_jit_analysis_reachable(reachable, i)) continue;
            uint16_t live = live_in[i] & active_mask;
            for (uint8_t v = 0; v <= max_reg_used; ++v) {
                if (!(live & (UINT64_C(1) << v))) continue;
                interference[v] |= (uint16_t)(live & (uint16_t)~(1u << v));
            }
            uint64_t live_out = 0;
            if (insns[i].decoded.branch_kind == 1 || insns[i].decoded.branch_kind == 2) {
                int16_t dst = insns[i].decoded.target_index;
                if (dst >= 0 && dst < (int16_t)count &&
                    espb_jit_analysis_reachable(reachable, (uint16_t)dst)) live_out |= live_in[dst];
            }
            if ((insns[i].decoded.branch_kind == 0 || insns[i].decoded.branch_kind == 2) &&
                i + 1u < count && espb_jit_analysis_reachable(reachable, (uint16_t)(i + 1u))) {
                live_out |= live_in[i + 1u];
            }
            live_out &= active_mask;
            for (uint8_t d = 0; d <= max_reg_used; ++d) {
                if (!(insns[i].write_mask & (UINT64_C(1) << d))) continue;
                uint16_t conflicts = (uint16_t)(live_out & ~(UINT64_C(1) << d));
                interference[d] |= conflicts;
                for (uint8_t v = 0; v <= max_reg_used; ++v) {
                    if (conflicts & (UINT64_C(1) << v))
                        interference[v] |= (UINT64_C(1) << d);
                }
            }
        }

        uint8_t colored[16] = {0};
        /* v0 is returned in a0 by the public JIT ABI. */
        colored[0] = 1u;
        out_phys_map[0] = phys_pool[0];
        for (uint8_t pass = 0; pass <= max_reg_used; ++pass) {
            int best = -1;
            uint8_t best_sat = 0, best_degree = 0;
            for (uint8_t v = 1; v <= max_reg_used; ++v) {
                if (colored[v]) continue;
                uint16_t neighbor_colors = 0;
                uint8_t degree = 0;
                for (uint8_t n = 0; n <= max_reg_used; ++n) {
                    if (interference[v] & (UINT64_C(1) << n)) {
                        degree++;
                        if (colored[n]) {
                            for (uint8_t c = 0; c < 16; ++c)
                                if (out_phys_map[n] == phys_pool[c]) neighbor_colors |= (UINT64_C(1) << c);
                        }
                    }
                }
                uint8_t saturation = 0;
                for (uint8_t c = 0; c < 16; ++c)
                    if (neighbor_colors & (UINT64_C(1) << c)) saturation++;
                if (best < 0 || saturation > best_sat ||
                    (saturation == best_sat && degree > best_degree)) {
                    best = v;
                    best_sat = saturation;
                    best_degree = degree;
                }
            }
            if (best < 0) break;
            uint16_t unavailable = 0;
            for (uint8_t n = 0; n <= max_reg_used; ++n) {
                if (!(interference[best] & (UINT64_C(1) << n)) || !colored[n]) continue;
                for (uint8_t c = 0; c < 16; ++c)
                    if (out_phys_map[n] == phys_pool[c]) unavailable |= (UINT64_C(1) << c);
            }
            uint8_t chosen = 0xFF;
            for (uint8_t c = 0; c < 16; ++c) {
                if (!(unavailable & (UINT64_C(1) << c))) { chosen = c; break; }
            }
            if (chosen == 0xFF) FASTPATH_REJECT();
            out_phys_map[best] = phys_pool[chosen];
            colored[best] = 1u;
        }
        uint8_t max_saved = 0;
        for (uint8_t v = 0; v <= max_reg_used; ++v) {
            if (!colored[v]) FASTPATH_REJECT();
            if (out_phys_map[v] >= 19u) {
                const uint8_t count = (uint8_t)(out_phys_map[v] - 18u);
                if (count > max_saved) max_saved = count;
            }
        }
        if (out_saved_reg_count) *out_saved_reg_count = max_saved;
    }

    if (out_cmp_fuse_offsets && out_cmp_fuse_count) {
        uint16_t fused = 0;
        for (uint16_t i = 0; i + 1 < count; i++) {
            if (!espb_jit_analysis_reachable(reachable, i) || !espb_jit_analysis_reachable(reachable, (uint16_t)(i + 1)) || insns[i].decoded.opcode != 0xC0 || insns[i + 1].decoded.branch_kind != 2) continue;
            const uint16_t result_bit = (UINT64_C(1) << insns[i].decoded.result_reg[0]);
            uint16_t branch_live_out = 0;
            const FastInsn *branch = &insns[i + 1];
            if (branch->decoded.branch_kind == 1 || branch->decoded.branch_kind == 2) {
                int16_t dst = branch->decoded.target_index;
                if (dst >= 0 && dst < (int16_t)count &&
                    espb_jit_analysis_reachable(reachable, (uint16_t)dst)) branch_live_out |= live_in[dst];
            }
            if ((branch->decoded.branch_kind == 0 || branch->decoded.branch_kind == 2) && i + 2 < count &&
                espb_jit_analysis_reachable(reachable, (uint16_t)(i + 2))) branch_live_out |= live_in[i + 2];
            if ((branch->read_mask & result_bit) && !(branch_live_out & result_bit)) {
                if (fused < MAX_FASTPATH_INSNS) out_cmp_fuse_offsets[fused++] = insns[i].offset;
            }
        }
        *out_cmp_fuse_count = fused;
    }
    heap_caps_free(insns);
#undef FASTPATH_REJECT
    return true;
}
EspbResult espb_jit_compile_function(EspbInstance* instance, uint32_t func_idx, const EspbFunctionBody *body, void **out_code, size_t *out_size) {
    if (!instance || !body || !out_code || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    if (body->is_jit_compiled) {
        *out_code = body->jit_code;
        *out_size = body->jit_code_size;
        return ESPB_OK;
    }

    ((EspbFunctionBody*)body)->jit_compact_call_frame = false;
    ((EspbFunctionBody*)body)->jit_call_zero_mask = 0xFF;
    ((EspbFunctionBody*)body)->jit_i32_high_clear_mask = 0xFF;
    const uint8_t* bytecode = body->code;
    const uint8_t* end = bytecode + body->code_size;
    
    // Reduce to 20x and cap at 32KB to avoid heap exhaustion on large functions
    size_t jit_buffer_size = body->code_size * 20u;
    // Tiny functions still need room for the fixed ABI prologue/epilogue and helper stubs.
    if (jit_buffer_size < 256) jit_buffer_size = 256;
    const size_t MAX_JIT_BUFFER = 32 * 1024;
    if (jit_buffer_size > MAX_JIT_BUFFER) jit_buffer_size = MAX_JIT_BUFFER;
    if (jit_buffer_size == 0) {
        *out_code = NULL;
        *out_size = 0;
        return ESPB_OK;
    }

    uint8_t* exec_buffer = (uint8_t*)espb_exec_alloc(jit_buffer_size);
    if (!exec_buffer) {
        printf("JIT ERROR: Failed to allocate %zu bytes of executable memory\n", jit_buffer_size);
        return ESPB_ERR_MEMORY_ALLOC;
    }
    
    // Проверяем, что память действительно в IRAM/ROM.
    // На ESP32-C6 esp_ptr_in_dram() может возвращать true даже для IRAM-адресов,
    // поэтому запрещаем только если адрес НЕ в IRAM и НЕ в ROM.
    if (!esp_ptr_in_iram(exec_buffer) && !esp_ptr_in_rom(exec_buffer)) {
        printf("JIT: exec_buffer not in IRAM/ROM: %p\n", exec_buffer);
        heap_caps_free(exec_buffer);
        return ESPB_ERR_MEMORY_ALLOC;
    }
    
    // Проверяем выравнивание (RISC-V требует 4-byte alignment)
    if (((uintptr_t)exec_buffer & 0x3) != 0) {
        printf("JIT WARNING: exec_buffer not 4-byte aligned: %p\n", exec_buffer);
    }

    JitContext ctx;
    jit_context_init(&ctx, exec_buffer, jit_buffer_size);
#if defined(ESPB_JIT_ALLOCA_TRACE) && ESPB_JIT_ALLOCA_TRACE
    size_t trace_alloca_native_start[8] = {0};
    size_t trace_alloca_native_end[8] = {0};
    size_t trace_alloca_bc_offset[8] = {0};
    uint32_t trace_alloca_func[8] = {0};
    size_t trace_alloca_count = 0;
#endif
    
    // CMP+BR_IF: Инициализация трекера
    ctx.last_cmp_result_reg = 0xFF;  // Нет последнего CMP
    ctx.last_cmp_fused = false;
    ctx.last_cmp_in_t0 = false;

    // ✅ Извлекаем JIT метаданные из заголовка
    const EspbFuncHeader *header = &body->header;
    uint8_t flags = header->flags;
    uint8_t max_reg_used = header->max_reg_used;
    uint16_t frame_size = header->frame_size;
    uint16_t num_virtual_regs = header->num_virtual_regs;
    
    
    // ✅ Вычисляем размер стек фрейма с учетом spill area и saved registers
    // Базовый размер: ra(4) + fp(4) + s1(4) + s2(4) + s9(4) + frame_size (spill area)
    bool is_leaf = (flags & ESPB_FUNC_FLAG_IS_LEAF) != 0;
    bool no_spill = (flags & ESPB_FUNC_FLAG_NO_SPILL) != 0;  // 🔥 регистры без spill

    // NO_SPILL fast-path eligibility: only for leaf + i32-only + small vreg count
    bool i32_only = true;
    if (no_spill) {
        // быстрый скан байткода на наличие 64-bit/F64 опкодов
        const uint8_t* scan = body->code;
        const uint8_t* scan_end = body->code + body->code_size;
        while (scan < scan_end) {
            uint8_t op = *scan++;
            switch (op) {
                case 0x85: // LOAD.I64
                case 0x76: // STORE.I64
                case 0x19: // LDC.I64.IMM
                case 0x1B: // LDC.F64.IMM
                case 0x30: // ADD.I64
                case 0x31: // SUB.I64
                case 0x32: // MUL.I64
                case 0x33: // DIVS.I64
                case 0x34: // REMS.I64
                case 0x36: // DIVU.I64
                case 0x37: // REMU.I64
                case 0x38: // AND.I64
                case 0x39: // OR.I64
                case 0x3A: // XOR.I64
                case 0x3B: // SHL.I64
                case 0x3C: // SHR.I64
                case 0x3D: // USHR.I64
                case 0x3E: // NOT.I64
                case 0x68: // ADD.F64
                case 0x69: // SUB.F64
                case 0x6A: // MUL.F64
                case 0x6B: // DIV.F64
                case 0xAF: // CVT.U32.F64
                case 0xB1: // CVT.U64.F64
                case 0x9B: // ZEXT.I32.I64
                case 0xA0: // SEXT.I32.I64
                case 0xA1:
                case 0x90: // TRUNC.I64.I32
                    i32_only = false;
                    scan = scan_end;
                    break;
                default:
                    // skip immediate payloads (minimal, only handle known immediate-length ops)
                    if (op == 0x18) { // LDC.I32.IMM: op, rd, imm32
                        scan += 1 + 4;
                    } else if (op == 0x02) { // BR: op, off16
                        scan += 2;
                    } else if (op == 0x03) { // BR_IF: op, r, off16
                        scan += 1 + 2;
                    } else if (op == 0x0A) { // CALL: op, u16
                        scan += 2;
                    } else if (op == 0x0F) { // END
                        // no payload
                    } else {
                        // fallback: most ops are 3-reg (rd,rs1,rs2)
                        scan += 3;
                    }
                    break;
            }
        }
    }

    // NO_SPILL is deliberately narrow: only verified leaf bytecode with the
    // exact opcode subset implemented by the I32 or paired-register mixed-I64 path.
    // The old general NO_SPILL path remains disabled for all other functions.
    uint16_t no_spill_zero_mask = 0xFFFF;
    uint8_t no_spill_i32_high_clear_mask = 0xFF;
    uint16_t no_spill_cmp_fuse_offsets[128] = {0};
    uint16_t no_spill_cmp_fuse_count = 0;
    uint8_t no_spill_i64_mask = 0xFF;
    uint8_t no_spill_phys_map[16] = {0};
    uint8_t no_spill_i32_saved_reg_count = 0;
    // Use the actual function signature: arguments are live at entry; the verifier
    // adds any non-argument vregs that are read before their first definition.
    uint8_t no_spill_num_args = 0;
    uint8_t no_spill_num_returns = 0;
    if (instance && instance->module && instance->module->function_signature_indices &&
        func_idx >= instance->module->num_imported_funcs) {
        const uint32_t local_func_idx = func_idx - instance->module->num_imported_funcs;
        if (local_func_idx < instance->module->num_functions) {
            const uint16_t sig_idx = instance->module->function_signature_indices[local_func_idx];
            if (sig_idx < instance->module->num_signatures) {
                no_spill_num_args = instance->module->signatures[sig_idx].num_params;
                no_spill_num_returns = instance->module->signatures[sig_idx].num_returns;
            }
        }
    }
    if (jit_riscv_try_compile_ssa_native(instance, func_idx, body, &ctx, exec_buffer,
                                         no_spill_num_args, no_spill_num_returns)) {
        jit_context_free(&ctx);
        if (ctx.offset >= 4) {
            uint32_t first_instr;
            memcpy(&first_instr, exec_buffer, 4);
            if (first_instr == 0 || first_instr == 0xFFFFFFFF) {
                free(exec_buffer);
                *out_code = NULL;
                *out_size = 0;
                return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
            }
        }
#if defined(ESP_PLATFORM) && !defined(HOST_JIT_DEBUG)
        __asm__ volatile("fence.i" ::: "memory");
#endif
        *out_code = exec_buffer;
        *out_size = ctx.offset;
        return ESPB_OK;
    }
    ctx.offset = 0;
    jit_context_free(&ctx);
    printf("[RISCV-SSA-USE] func=%u path=legacy\n", (unsigned)func_idx);

    bool no_spill_fastpath =
        no_spill &&
        is_leaf &&
        /* I32 values are admitted only after CFG liveness and physical
           allocation have completed successfully for the whole function. */
        max_reg_used <= 15 &&
        num_virtual_regs > max_reg_used &&
        num_virtual_regs <= 16 &&
        jit_riscv_analyze_no_spill_and_allocate(body, max_reg_used, no_spill_num_args,
                                               !i32_only, &no_spill_zero_mask, &no_spill_i32_high_clear_mask,
                                               no_spill_cmp_fuse_offsets, &no_spill_cmp_fuse_count,
                                               &no_spill_i64_mask, no_spill_phys_map,
                                               &no_spill_i32_saved_reg_count);
    /* I32 values have no live high-word register in this allocation class.
       The public return materializes a zero high word directly to Value[]. */
    if (no_spill_fastpath && i32_only) no_spill_i32_high_clear_mask = 0;

    const bool no_spill_stackless = no_spill_fastpath &&
        (i32_only ? no_spill_i32_saved_reg_count == 0 : max_reg_used <= 6) && frame_size == 0 &&
        (i32_only || (!(no_spill_i64_mask & 0x40) && !(no_spill_i32_high_clear_mask & 0x40)));
    const uint8_t no_spill_vregs_base_reg = no_spill_stackless ? 31 : 18;
    const bool no_spill_internal_abi =
        no_spill_stackless && max_reg_used <= 7 &&
        no_spill_num_args <= 4 && no_spill_num_returns <= 1;
    uint8_t no_spill_saved_reg_count = no_spill_fastpath && !no_spill_stackless ?
        (i32_only ? no_spill_i32_saved_reg_count :
         (uint8_t)((max_reg_used >= 6 ? 2 : 0) + (max_reg_used >= 7 ? 2 : 0))) : 0;
    const uint16_t no_spill_arg_mask = no_spill_num_args >= 16 ? 0xFFFFu : ((UINT64_C(1) << no_spill_num_args) - 1u);
    const uint16_t no_spill_entry_load_mask = (uint16_t)(no_spill_arg_mask | no_spill_zero_mask);

    if (no_spill_fastpath) {
        printf("[JIT-OPT] %s NO_SPILL enabled func=%u max_reg=%u vregs=%u zero_mask=0x%02x i32_hi_clear=0x%02x code_bytes=%u\n",
               i32_only ? "I32" : "mixed-I64", (unsigned)func_idx, (unsigned)max_reg_used,
               (unsigned)num_virtual_regs, (unsigned)no_spill_zero_mask,
               (unsigned)no_spill_i32_high_clear_mask, (unsigned)body->code_size);
    }

    // The I32 allocator supplies a whole-function vreg -> physical-GPR map.
    // Mixed-I64 retains its existing paired-register assignment. x18/s2 stays
    // reserved for the Value[] base in framed functions.
    // x18/s2 is reserved for the Value[] frame pointer and must never be allocated.
    // v4/v5 use caller-saved t0/t1 and t2/t3; v6 uses t5/t6 only if its high half is dead.
    #define FP_I64_LO(v) ((v) < 4 ? (10 + (v) * 2) : ((v) == 4 ? 5 : ((v) == 5 ? 7 : ((v) == 6 ? (no_spill_stackless ? 30 : 19) : 21))))
    #define FP_I64_HI(v) ((v) < 4 ? (11 + (v) * 2) : ((v) == 4 ? 6 : ((v) == 5 ? 28 : ((v) == 6 ? (no_spill_stackless ? 31 : 20) : 22))))
    #define FP_MAP_VREG(vreg) (i32_only ? (((vreg) <= max_reg_used) ? no_spill_phys_map[(vreg)] : (uint8_t)0) : (((vreg) <= 7) ? (uint8_t)FP_I64_LO(vreg) : (uint8_t)0))
    EspbFunctionBody *jit_body = (EspbFunctionBody*)body;
    jit_body->jit_code_internal = NULL;
    jit_body->jit_internal_abi = no_spill_internal_abi ? 1 : 0;
    jit_body->jit_num_args = no_spill_num_args;
    jit_body->jit_max_reg_used = max_reg_used;
    jit_body->jit_internal_i32_abi = i32_only ? 1 : 0;
    /* Store the allocator's final physical assignment for internal calls.
       Mixed-I64 retains its existing paired-register mapping for now. */
    for (uint8_t v = 0; v < 16; v++) {
        jit_body->jit_vreg_phys_lo[v] = (uint8_t)FP_MAP_VREG(v);
        jit_body->jit_vreg_phys_hi[v] = i32_only ? 0 :
            ((v < 8) ? (uint8_t)FP_I64_HI(v) : 0);
    }
    
    // КРИТИЧНО: нужно выделить достаточно места для:
    // 1. Сохраненных callee-saved регистров: s0, s1, s2 = 12 байт
    // 2. ra если не leaf = 4 байта
    // 3. frame_size для spills
    // 4. Временное пространство для CALL_IMPORT (до 60 байт!)
    bool stable_cache_enabled = !no_spill_fastpath;

    // The verified leaf NO_SPILL path only needs s2 (v_regs base); s0/s1 are helper/frame state.
    uint16_t saved_regs_size = no_spill_stackless ? 0 : (no_spill_fastpath ? 4 : 12);
    if (stable_cache_enabled) {
        saved_regs_size += 16; // s4..s7 (stable cache regs, 2-entry cache)
    }
    (void)is_leaf;
    if (!no_spill_fastpath) {
        saved_regs_size += 4; // General JIT paths may call helpers and clobber ra
    }

    // NO_SPILL fast-path: save s3..s10 (8 regs * 4)
    if (no_spill_fastpath) {
        saved_regs_size += (uint16_t)no_spill_saved_reg_count * 4;
    }
    
    // Для функций с вызовами нужно больше места (для сохранения caller-saved регистров).
    // ВАЖНО: ALLOCA тоже вызывает хелперы и сохраняет t0-t6+ra (8 рег * 4 = 32 байта).
    // Минимум 48 байт (с выравниванием до 16) резервируем всегда, чтобы ALLOCA
    // мог безопасно сохранять регистры в JIT-фрейм (s0+offset), а не ниже sp,
    // где располагается массив v_regs вызывающей функции.
    uint16_t temp_space = no_spill_fastpath ? 0 : ((flags & ESPB_FUNC_FLAG_HAS_CALLS) ? 64 : 48);
    
    uint16_t total_frame_size = saved_regs_size + frame_size + temp_space;
    
    // Выравниваем до 16 байт (RISC-V ABI требует)
    total_frame_size = (total_frame_size + 15) & ~15;
    

    // --- PROLOGUE ---
    // Сохраняем стек фрейм
    if (total_frame_size != 0) emit_addi_phys(&ctx, 2, 2, -(int16_t)total_frame_size); // sp -= frame_size

    int offset = total_frame_size;

    // NO_SPILL fast-path: сохраняем s3..s10 (callee-saved)
    // Загрузка vregs в физические регистры будет ПОЗЖЕ, после того как s2 (v_regs ptr) установлен.
    if (no_spill_fastpath) {
        for (uint8_t i = 0; i < no_spill_saved_reg_count; i++) {
            offset -= 4;
            emit_sw_phys(&ctx, (uint8_t)(19 + i), offset, 2);
        }
    }
    
    // The verified mixed-I64 leaf subset has no helper/direct calls, so ra stays intact.
    if (!no_spill_fastpath) {
        offset -= 4;
        emit_sw_phys(&ctx, 1, offset, 2); // sw ra, offset(sp)
    }
    
    // General path needs s0/s1 for frame and instance/helper state.
    // The verified leaf NO_SPILL subset has no frame accesses or helpers.
    if (!no_spill_fastpath) {
        offset -= 4;
        emit_sw_phys(&ctx, 8, offset, 2);
        emit_addi_phys(&ctx, 8, 2, 0);
        offset -= 4;
        emit_sw_phys(&ctx, 9, offset, 2);
    }

    // Framed path preserves s2; stackless leaf uses caller-saved t6 as v_regs base.
    if (!no_spill_stackless) {
        offset -= 4;
        emit_sw_phys(&ctx, 18, offset, 2);
    }

    if (stable_cache_enabled) {
        // Save stable cache regs s4..s7 (x20..x23)
        offset -= 4;
        emit_sw_phys(&ctx, 20, offset, 2);
        offset -= 4;
        emit_sw_phys(&ctx, 21, offset, 2);
        offset -= 4;
        emit_sw_phys(&ctx, 22, offset, 2);
        offset -= 4;
        emit_sw_phys(&ctx, 23, offset, 2);
    }
    
    if (!no_spill_fastpath) emit_addi_phys(&ctx, 9, 10, 0); // s1 = a0 (instance)
    emit_addi_phys(&ctx, no_spill_vregs_base_reg, 11, 0); // v_regs base

    // NO_SPILL fast-path: загружаем v0..max_reg_used из v_regs[] один раз в физические регистры
    // КРИТИЧНО: После компакции используемые регистры могут быть в диапазоне R8-R15,
    // поэтому загружаем все регистры от 0 до max_reg_used (включительно)
    if (no_spill_fastpath) {
        if (i32_only) {
            // I32: один физический регистр на виртуальный
            for (uint8_t v = 0; v <= max_reg_used; v++) {
                uint8_t phys = FP_MAP_VREG(v);
                if (phys != 0) {
                    if (no_spill_entry_load_mask & (UINT64_C(1) << v))
                        emit_lw_phys(&ctx, phys, v * 8, no_spill_vregs_base_reg);  // Load low 32-bit word
                }
            }
        } else {
            // I64: пара физических регистров на виртуальный
            // Маппинг: v[i] → {phys[i*2], phys[i*2+1]}
            for (uint8_t v = 0; v <= max_reg_used && v <= 7; v++) {
                uint8_t phys_lo, phys_hi;
                
                phys_lo = FP_I64_LO(v);
                phys_hi = FP_I64_HI(v);
                
                // Only arguments and verifier-proven read-before-write vregs are live at entry.
                if (no_spill_entry_load_mask & (UINT64_C(1) << v)) {
                    emit_lw_phys(&ctx, phys_lo, v * 8 + 0, no_spill_vregs_base_reg);
                    if (!(no_spill_stackless && v == 6))
                        emit_lw_phys(&ctx, phys_hi, v * 8 + 4, no_spill_vregs_base_reg);
                }
            }
        }
    }

    size_t internal_entry_offset = SIZE_MAX;
    if (no_spill_internal_abi) {
        // Standard ABI entry has loaded vregs from a1's Value[]; skip the internal stub.
        emit_instr(&ctx, 0x00C0006Fu); // jal x0, +12
        internal_entry_offset = ctx.offset;
        emit_instr(&ctx, 0x00000F93u); // addi x31, x0, 0 (internal ABI: no Value[] writeback)
        emit_instr(&ctx, 0x0040006Fu); // jal x0, +4 to shared body
    }

    const uint8_t* pc = bytecode;
    const uint8_t* bytecode_start = bytecode;
    
    // NOTE: we do not stop at the first END; the bytecode can contain multiple blocks/returns.
    // We must scan the whole function so that all branch targets get labels for patching.
    bool encountered_end = false;
    
    // ОТЛАДКА: Выводим информацию о байткоде
            for (size_t i = (body->code_size > 16 ? body->code_size - 16 : 0); i < body->code_size; i++) {
    }
    printf("\n");
    
    // Peephole cache: живёт в пределах линейного участка
    PeepholeRegCache ph;
    ph_reset(&ph);

    // Phase 3: stable typed cache across helper calls (2-entry for better hit-rate).
    // slot0: s4/s5 (x20/x21), slot1: s6/s7 (x22/x23)
    typedef enum { VC_NONE = 0, VC_F32 = 1, VC_F64 = 2 } VCacheKind;
    typedef struct { VCacheKind kind; bool dirty; uint8_t vreg; } VCacheSlot;
    VCacheSlot vcache0 = {0};
    VCacheSlot vcache1 = {0};
    uint8_t vcache_mru = 0; // 0 or 1

    // Helper macros for 2-entry cache decisions (compile-time, not runtime)
    #define VC0_LO 20
    #define VC0_HI 21
    #define VC1_LO 22
    #define VC1_HI 23

    #define VCACHE_MATCH_F32(slot, reg) (stable_cache_enabled && (slot).kind == VC_F32 && (slot).vreg == (reg))
    #define VCACHE_MATCH_F64(slot, reg) (stable_cache_enabled && (slot).kind == VC_F64 && (slot).vreg == (reg))

    // Spill a slot to v_regs if dirty
    #define VCACHE_SPILL(slot, reg_lo, reg_hi) do { \
        if (stable_cache_enabled && (slot).kind != VC_NONE && (slot).dirty) { \
            if ((slot).kind == VC_F32) { \
                emit_sw_phys(&ctx, (reg_lo), (slot).vreg * 8, 18); \
            } else if ((slot).kind == VC_F64) { \
                emit_sw_phys(&ctx, (reg_lo), (slot).vreg * 8, 18); \
                emit_sw_phys(&ctx, (reg_hi), (slot).vreg * 8 + 4, 18); \
            } \
        } \
        (slot).kind = VC_NONE; \
        (slot).dirty = false; \
    } while(0)

    // Select slot for writing F64 result (prefer existing rd, then empty, else evict LRU)
    #define VCACHE_SELECT_SLOT_FOR_F64(rd_reg) \
        (VCACHE_MATCH_F64(vcache0, (rd_reg)) ? 0 : \
         VCACHE_MATCH_F64(vcache1, (rd_reg)) ? 1 : \
         (vcache0.kind == VC_NONE) ? 0 : \
         (vcache1.kind == VC_NONE) ? 1 : \
         (vcache_mru == 0 ? 1 : 0))

    // Load F64 vreg into a pair of regs (dst_lo/dst_hi)
    #define VCACHE_LOAD_F64(vreg, dst_lo, dst_hi) do { \
        if (VCACHE_MATCH_F64(vcache0, (vreg))) { \
            emit_addi_phys(&ctx, (dst_lo), VC0_LO, 0); \
            emit_addi_phys(&ctx, (dst_hi), VC0_HI, 0); \
            vcache_mru = 0; \
        } else if (VCACHE_MATCH_F64(vcache1, (vreg))) { \
            emit_addi_phys(&ctx, (dst_lo), VC1_LO, 0); \
            emit_addi_phys(&ctx, (dst_hi), VC1_HI, 0); \
            vcache_mru = 1; \
        } else { \
            emit_lw_phys(&ctx, (dst_lo), (vreg) * 8, 18); \
            emit_lw_phys(&ctx, (dst_hi), (vreg) * 8 + 4, 18); \
        } \
    } while(0)

    // Store F64 result currently in a0/a1 into cache slots.
    #define VCACHE_STORE_F64_RESULT(rd_vreg) do { \
        if (!stable_cache_enabled) { \
            emit_sw_phys(&ctx, 10, (rd_vreg) * 8, 18); \
            emit_sw_phys(&ctx, 11, (rd_vreg) * 8 + 4, 18); \
        } else { \
            uint8_t _slot = (uint8_t)VCACHE_SELECT_SLOT_FOR_F64((rd_vreg)); \
            if (_slot == 0) { \
                if (vcache0.kind != VC_NONE && vcache0.vreg != (rd_vreg) && vcache0.dirty) { \
                    VCACHE_SPILL(vcache0, VC0_LO, VC0_HI); \
                } \
                emit_addi_phys(&ctx, VC0_LO, 10, 0); \
                emit_addi_phys(&ctx, VC0_HI, 11, 0); \
                vcache0.kind = VC_F64; \
                vcache0.dirty = true; \
                vcache0.vreg = (rd_vreg); \
                vcache_mru = 0; \
            } else { \
                if (vcache1.kind != VC_NONE && vcache1.vreg != (rd_vreg) && vcache1.dirty) { \
                    VCACHE_SPILL(vcache1, VC1_LO, VC1_HI); \
                } \
                emit_addi_phys(&ctx, VC1_LO, 10, 0); \
                emit_addi_phys(&ctx, VC1_HI, 11, 0); \
                vcache1.kind = VC_F64; \
                vcache1.dirty = true; \
                vcache1.vreg = (rd_vreg); \
                vcache_mru = 1; \
            } \
        } \
    } while(0)

    // Temporary alias: existing F32 cache code still uses `vcache` (single slot).
    // We keep it mapped to slot0 while migrating F32 to 2-entry.
    #define vcache vcache0

    // Flush both cache slots to v_regs
    #define VCACHE_FLUSH_SLOT(slot, reg_lo, reg_hi) do { \
        if (stable_cache_enabled && (slot).kind != VC_NONE && (slot).dirty) { \
            if ((slot).kind == VC_F32) { \
                emit_sw_phys(&ctx, (reg_lo), (slot).vreg * 8, 18); \
            } else if ((slot).kind == VC_F64) { \
                emit_sw_phys(&ctx, (reg_lo), (slot).vreg * 8, 18); \
                emit_sw_phys(&ctx, (reg_hi), (slot).vreg * 8 + 4, 18); \
            } \
        } \
        (slot).kind = VC_NONE; \
        (slot).dirty = false; \
    } while(0)

    #define VCACHE_FLUSH_ALL() do { \
        VCACHE_FLUSH_SLOT(vcache0, 20, 21); \
        VCACHE_FLUSH_SLOT(vcache1, 22, 23); \
    } while(0)

    uint8_t *block_map = (uint8_t*)calloc(body->code_size + 1u, 1u);
    const bool block_scan_ok = (block_map != NULL) &&
        espb_riscv_scan_block_entries(bytecode, body->code_size, block_map);

    // Генерируем код и создаем метки на лету
    while (pc < end) {
        size_t bytecode_offset = pc - bytecode_start;
        uint8_t opcode = *pc++;

        const bool is_block_entry = !block_scan_ok || ((block_map[bytecode_offset] & 0x01u) != 0);
        const bool is_branch = (opcode == 0x02 || opcode == 0x03);
        const bool is_i32_peephole = !no_spill_fastpath && block_scan_ok &&
            ((opcode == 0x18) || (opcode >= 0x20 && opcode <= 0x24) ||
             (opcode >= 0x26 && opcode <= 0x2E) || (opcode >= 0x40 && opcode <= 0x4B));
        const bool is_i64_peephole = !no_spill_fastpath && block_scan_ok &&
            (opcode == 0x30 || opcode == 0x31);
        const bool peephole_alu = is_i32_peephole || is_i64_peephole;

        // Flush any dirty cached values BEFORE recording branch target labels so
        // both fallthrough and incoming jumps enter the block with coherent v_regs[].
        if (is_block_entry) {
            ph_flush(&ctx, &ph);
            ph_reset(&ph);
            VCACHE_FLUSH_ALL();
        }

        // Создаем/обновляем метку для текущей позиции в байт-коде
        jit_context_add_label(&ctx, bytecode_offset);

        if (!is_block_entry) {
            if (peephole_alu && (vcache0.kind != VC_NONE || vcache1.kind != VC_NONE)) {
                VCACHE_FLUSH_ALL();
            }
            if ((ph.i64_valid && is_i32_peephole) ||
                (!ph.i64_valid && (ph.x5_valid || ph.x6_valid) && is_i64_peephole)) {
                ph_flush(&ctx, &ph);
                ph_reset(&ph);
            }
            if (!peephole_alu && !is_branch) {
                ph_flush(&ctx, &ph);
                ph_reset(&ph);
                VCACHE_FLUSH_ALL();
            }
        }
        
        // if (bytecode_offset > 350) {
        //    printf("[jit-trace] offset: %zu opcode: 0x%02X\n", bytecode_offset, opcode);
        // }
        
        // Отладка опкодов отключена (можно включить для диагностики)
        
        switch (opcode) {
            case 0x00: { // NOP - No operation (padding)
                // Ничего не делаем, просто продолжаем
                break;
            }
            
            case 0x01: { // NOP - Alternative NOP instruction
                // Генерируем RISC-V NOP (ADDI x0, x0, 0)
                // NOP в RISC-V кодируется как: 0x00000013
                emit_instr(&ctx, 0x00000013);
                break;
            }
            
            case 0x05: { // UNREACHABLE - Trap instruction
                // Генерируем RISC-V EBREAK (вызывает trap/breakpoint exception)
                // EBREAK кодируется как: 0x00100073
                emit_instr(&ctx, 0x00100073);
                break;
            }
            
            case 0x04: { // BR_TABLE Ridx(u8), num_targets(u16), [target_offsets(i16)...], default_offset(i16)
                ctx.last_cmp_result_reg = 0xFF;
                
                uint8_t ridx = *pc++;
                uint16_t num_targets;
                memcpy(&num_targets, pc, sizeof(num_targets)); pc += sizeof(num_targets);
                
                // Сохраняем позицию таблицы смещений в байт-коде
                const uint8_t* table_start = pc;
                pc += num_targets * sizeof(int16_t); // Пропускаем таблицу
                
                // Читаем default offset
                int16_t default_offset;
                memcpy(&default_offset, pc, sizeof(default_offset)); pc += sizeof(default_offset);
                
                // ВАЖНО: В интерпретаторе offset применяется от PC ПОСЛЕ инструкции BR_TABLE.
                // pc теперь указывает на следующую инструкцию после BR_TABLE.
                // Все offset'ы в таблице относительны к этой позиции.
                size_t source_bytecode_offset = pc - bytecode_start;
                
                // Flush cache перед переходом
                ph_flush(&ctx, &ph);
                ph_reset(&ph);
                
                // Загружаем индекс из v_regs[ridx]
                emit_lw_phys(&ctx, 5, ridx * 8, 18);  // t0 = v_regs[ridx] (index)
                
                // Проверка: если index >= num_targets, используем default
                // Загружаем num_targets в t1
                if (num_targets < 2048) {
                    emit_addi_phys(&ctx, 6, 0, (int16_t)num_targets);
                } else {
                    uint32_t hi = ((num_targets + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_targets - hi);
                    emit_lui_phys(&ctx, 6, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 6, 6, lo);
                }
                
                // НЕ делаем проверку BGEU - просто пропустим, если индекс вне диапазона
                // Проверка будет неявной: если ни один BEQ не сработает, перейдем на default
                
                // Вычисляем адрес в таблице: table_start + index * 2
                // Используем таблицу переходов в JIT коде - сложный вариант
                // Упрощенный вариант: генерируем цепочку сравнений (для малого num_targets)
                // Или используем computed goto через таблицу адресов
                
                // ОПТИМИЗАЦИЯ: Для небольших таблиц (< 8 элементов) генерируем цепочку if-else
                // Для больших таблиц - используем jump table
                
                if (num_targets <= 8) {
                    // Простая цепочка сравнений для малых таблиц
                    for (uint16_t i = 0; i < num_targets; i++) {
                        int16_t target_offset;
                        memcpy(&target_offset, table_start + i * sizeof(int16_t), sizeof(int16_t));
                        size_t target_bytecode_offset = source_bytecode_offset + target_offset;
                        
                        // Сравниваем index с i
                        if (i < 2047) {
                            emit_addi_phys(&ctx, 6, 0, (int16_t)i);
                        } else {
                            uint32_t hi = ((i + 0x800) & 0xFFFFF000);
                            int16_t lo = (int16_t)(i - hi);
                            emit_lui_phys(&ctx, 6, hi);
                            if (lo != 0) emit_addi_phys(&ctx, 6, 6, lo);
                        }
                        
                        // Если index != i, пропускаем (переходим на следующую проверку)
                        size_t skip_patch_location = ctx.offset;
                        emit_bne_phys(&ctx, 5, 6, 8); // BNE t0, t1, +8 (пропустить следующий JAL)
                        
                        // Если index == i, делаем безусловный переход на target
                        size_t patch_location = ctx.offset;
                        emit_jal_phys(&ctx, 0, 0); // JAL x0, <target> (временный offset)
                        jit_context_add_patchpoint(&ctx, patch_location, source_bytecode_offset, 
                                                  target_bytecode_offset, false, 0);
                        
                        // ВАЖНО: Не добавляем code между BEQ - если BEQ не сработал, 
                        // продолжаем со следующей проверкой
                    }
                } else {
                    // Для больших таблиц используем более эффективный подход
                    // Генерируем jump через вычисляемый адрес
                    // Сохраняем таблицу адресов в памяти и делаем indirect jump
                    
                    // Упрощенная реализация: используем цепочку для любого размера
                    for (uint16_t i = 0; i < num_targets; i++) {
                        int16_t target_offset;
                        memcpy(&target_offset, table_start + i * sizeof(int16_t), sizeof(int16_t));
                        size_t target_bytecode_offset = source_bytecode_offset + target_offset;
                        
                        if (i < 2047) {
                            emit_addi_phys(&ctx, 6, 0, (int16_t)i);
                        } else {
                            uint32_t hi = ((i + 0x800) & 0xFFFFF000);
                            int16_t lo = (int16_t)(i - hi);
                            emit_lui_phys(&ctx, 6, hi);
                            if (lo != 0) emit_addi_phys(&ctx, 6, 6, lo);
                        }
                        
                        // Если index != i, пропускаем
                        emit_bne_phys(&ctx, 5, 6, 8); // BNE t0, t1, +8
                        
                        // Если index == i, переходим на target
                        size_t patch_location = ctx.offset;
                        emit_jal_phys(&ctx, 0, 0);
                        jit_context_add_patchpoint(&ctx, patch_location, source_bytecode_offset, 
                                                  target_bytecode_offset, false, 0);
                    }
                }
                
                // После всех проверок, если ни один BEQ не сработал, делаем безусловный переход на default
                size_t fallthrough_patch_location = ctx.offset;
                emit_jal_phys(&ctx, 0, 0); // Безусловный переход на default
                
                // Патчим fall-through переход на default
                size_t default_target_bytecode_offset = source_bytecode_offset + default_offset;
                jit_context_add_patchpoint(&ctx, fallthrough_patch_location, source_bytecode_offset,
                                          default_target_bytecode_offset, false, 0);
                
                break;
            }
            
            case 0x02: { // BR offset16 (безусловный переход)
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);

                ctx.last_cmp_result_reg = 0xFF;

                size_t source_bytecode_offset = (pc - bytecode_start) - 3; // Начало инструкции BR (opcode + offset)
                size_t target_bytecode_offset = source_bytecode_offset + offset;

                // Flush stable cache before branch
                VCACHE_FLUSH_ALL();

                // Correctness baseline: materialize every dirty cached value at control-flow edges.
                // Selective live-in flushing is re-enabled only after branch liveness is proven.
                ph_flush(&ctx, &ph);
                ph_reset(&ph); // Целевой offset в байт-коде
                
                // Генерируем JAL с временным offset (будет исправлен позже)
                size_t patch_location = ctx.offset;
                emit_jal_phys(&ctx, 0, 0); // rd=0 (x0), offset=0 (временно)
                
                // Добавляем patchpoint для отложенной фиксации
                jit_context_add_patchpoint(&ctx, patch_location, source_bytecode_offset, 
                                          target_bytecode_offset, false, 0);
                
                break;
            }
            
            case 0x03: { // BR_IF Rcond, offset16 (условный переход если Rcond != 0)
                VCACHE_FLUSH_ALL();
                // peephole: перед ветвлением делаем selective flush
                // (но cache в любом случае сбрасываем после BR_IF)
                if (no_spill_fastpath) {
                    uint8_t rcond = *pc++;
                    int16_t offset;
                    memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                    size_t source_bytecode_offset = (pc - bytecode_start) - 4;
                    size_t target_bytecode_offset = source_bytecode_offset + offset;

                    // Keep the branch path conservative until selective live-in flushing
                    // is validated against loops and both branch successors.
                    ph_flush(&ctx, &ph);
                    ph_reset(&ph);

                    if (ctx.last_cmp_fused && ctx.last_cmp_result_reg == rcond) {
                        size_t patch_location = ctx.offset;
                        emit_beq_phys(&ctx, ctx.last_cmp_lhs_phys, ctx.last_cmp_rhs_phys, 0);
                        jit_context_add_patchpoint(&ctx, patch_location, source_bytecode_offset,
                                                   target_bytecode_offset, true, ctx.last_cmp_lhs_phys);
                        ctx.last_cmp_fused = false;
                        ctx.last_cmp_result_reg = 0xFF;
                        break;
                    }
                    uint8_t pcnd = FP_MAP_VREG(rcond);

                    // If register is out of range (returns 0), fall back to slow path
                    if (pcnd != 0) {
                        // bne pcnd, x0, <patch>
                        size_t patch_location = ctx.offset;
                        emit_bne_phys(&ctx, pcnd, 0, 0);
                        jit_context_add_patchpoint(&ctx, patch_location, source_bytecode_offset, target_bytecode_offset, true, pcnd);
                        break;
                    }
                    // Fall through to slow path if register out of range
                    pc -= 4; // Rewind pc to re-read operands
                }
                uint8_t rcond = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);

                size_t source_bytecode_offset = (pc - bytecode_start) - 4; // Начало инструкции BR_IF (opcode + rcond + offset)
                size_t target_bytecode_offset = source_bytecode_offset + offset;

                ph_flush(&ctx, &ph);
                ph_reset(&ph);

                // Целевой offset в байт-коде
                
                // CMP+BR_IF ОПТИМИЗАЦИЯ: Если rcond == last_cmp_result_reg и результат в t0
                // то не нужен load!
                // Для корректности: всегда загружаем условие из памяти
                emit_lw_phys(&ctx, 5, rcond * 8, 18);  // t0 = v_regs[rcond]
                ctx.last_cmp_result_reg = 0xFF;  // сброс трекера
                
                // Генерируем BNE с временным offset (будет исправлен позже)
                // BNE t0, x0, target (если t0 != 0, прыгаем)
                size_t patch_location = ctx.offset;
                emit_bne_phys(&ctx, 5, 0, 0); // offset=0 (временно)
                
                // Добавляем patchpoint для отложенной фиксации
                // ВАЖНО: условие реально в регистре t0 (x5), не в виртуальном rcond
                jit_context_add_patchpoint(&ctx, patch_location, source_bytecode_offset, 
                                          target_bytecode_offset, true, 5);
                
                break;
            }
            
            case 0x09: { // CALL_IMPORT (через JIT helper)
                uint16_t import_idx;
                memcpy(&import_idx, pc, sizeof(import_idx));
                pc += sizeof(import_idx);

                // Extended format (0xAA) provides variadic type info.
                // If absent, use signature's param count.
                uint8_t has_variadic_info = 0;
                uint8_t num_args = 0;
                uint8_t arg_types_u8[16] = {0};

                if (pc < end && *pc == 0xAA) {
                    has_variadic_info = 1;
                    pc++;
                    num_args = *pc++;
                    if (num_args > 16) {
                        printf("[JIT ERROR] CALL_IMPORT with num_args=%u > 16 in func_idx=%u\n", num_args, func_idx);
                        free(exec_buffer);
                        *out_code = NULL;
                        *out_size = 0;
                        free(block_map);
                        return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
                    }
                    // Read type info (needed for variadic printf)
                    for (uint8_t i = 0; i < num_args; i++) {
                        arg_types_u8[i] = *pc++;
                    }
                } else {
                    // No extended format: use import signature's param count
                    if (import_idx < instance->module->num_imports) {
                        EspbImportDesc *imp_desc = &instance->module->imports[import_idx];
                        if (imp_desc->kind == ESPB_IMPORT_KIND_FUNC) {
                            uint16_t sig_idx = imp_desc->desc.func.type_idx;
                            if (sig_idx < instance->module->num_signatures) {
                                num_args = instance->module->signatures[sig_idx].num_params;
                            }
                        }
                    }
                }

                // OPTIMIZED: Minimal frame + space for arg_types[16] if variadic
                int frame_size_import = has_variadic_info ? 32 : 16;
                emit_addi_phys(&ctx, 2, 2, (int16_t)(-frame_size_import));
                emit_sw_phys(&ctx, 18, 0, 2);   // s2
                emit_sw_phys(&ctx, 1, 4, 2);    // ra

                // If variadic, store arg_types[16] at sp+8
                if (has_variadic_info) {
                    for (int i = 0; i < num_args && i < 16; ++i) {
                        emit_addi_phys(&ctx, 5, 0, (int16_t)(uint16_t)arg_types_u8[i]);
                        emit_sb_phys(&ctx, 5, (int16_t)(8 + i), 2);
                    }
                }

                // a0 = instance (s1)
                emit_addi_phys(&ctx, 10, 9, 0);

                // a1 = import_idx
                if (import_idx < 2048) {
                    emit_addi_phys(&ctx, 11, 0, (int16_t)import_idx);
                } else {
                    uint32_t hi = ((import_idx + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(import_idx - hi);
                    emit_lui_phys(&ctx, 11, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 11, 11, lo);
                }

                // a2 = v_regs (s2)
                emit_addi_phys(&ctx, 12, 18, 0);

                // a3 = num_virtual_regs (u16)
                if (num_virtual_regs < 2048) {
                    emit_addi_phys(&ctx, 13, 0, (int16_t)num_virtual_regs);
                } else {
                    uint32_t hi = ((num_virtual_regs + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_virtual_regs - hi);
                    emit_lui_phys(&ctx, 13, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 13, 13, lo);
                }

                // a4 = has_variadic_info
                emit_addi_phys(&ctx, 14, 0, (int16_t)has_variadic_info);
                // a5 = num_total_args
                emit_addi_phys(&ctx, 15, 0, (int16_t)num_args);

                // a6 = &arg_types[0] or NULL
                if (has_variadic_info) {
                    emit_addi_phys(&ctx, 16, 2, 8);  // sp+8
                } else {
                    emit_addi_phys(&ctx, 16, 0, 0);
                }

                // NOTE: Debug call removed - it was clobbering R0-R7 before CALL_IMPORT!
                // Setup args for espb_jit_call_import
                emit_addi_phys(&ctx, 10, 9, 0);     // a0=instance
                if (import_idx < 2048) {
                    emit_addi_phys(&ctx, 11, 0, (int16_t)import_idx);
                } else {
                    uint32_t hi = ((import_idx + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(import_idx - hi);
                    emit_lui_phys(&ctx, 11, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 11, 11, lo);
                }
                emit_addi_phys(&ctx, 12, 18, 0);    // a2=v_regs
                if (num_virtual_regs < 2048) {
                    emit_addi_phys(&ctx, 13, 0, (int16_t)num_virtual_regs);
                } else {
                    uint32_t hi = ((num_virtual_regs + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_virtual_regs - hi);
                    emit_lui_phys(&ctx, 13, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 13, 13, lo);
                }
                emit_addi_phys(&ctx, 14, 0, (int16_t)has_variadic_info);
                emit_addi_phys(&ctx, 15, 0, (int16_t)num_args);
                if (has_variadic_info) {
                    emit_addi_phys(&ctx, 16, 2, 8);
                } else {
                    emit_addi_phys(&ctx, 16, 0, 0);
                }

                // Call helper: espb_jit_call_import(instance, import_idx, v_regs, num_virtual_regs,
                //                                 has_variadic_info, num_total_args, arg_types_ptr)
                emit_call_helper(&ctx, (uintptr_t)&espb_jit_call_import);

                // Restore
                emit_lw_phys(&ctx, 18, 0, 2);   // s2
                emit_lw_phys(&ctx, 1, 4, 2);    // ra
                emit_addi_phys(&ctx, 2, 2, (int16_t)frame_size_import);

                break;
            }
            
            case 0x0A: { // CALL func_idx (internal function call)
                ctx.last_cmp_result_reg = 0xFF;

                uint16_t local_func_idx;
                memcpy(&local_func_idx, pc, sizeof(local_func_idx)); pc += sizeof(local_func_idx);

                bool emitted_direct_compact_call = false;
                const EspbModule *call_module = instance->module;
                if (call_module && local_func_idx < call_module->num_functions) {
                    EspbFunctionBody *callee = &((EspbModule*)call_module)->function_bodies[local_func_idx];
                    const uint16_t callee_regs = callee->header.num_virtual_regs;
                    const uint16_t sig_idx = call_module->function_signature_indices[local_func_idx];
                    const EspbFuncSignature *sig = &call_module->signatures[sig_idx];
                    const uint8_t num_args = sig->num_params;

                    // Register-only internal ABI for verified stackless NO_SPILL leaves.
                    // Arguments already occupy v_regs[0..n); load them straight into a0..a7.
                    // The callee's internal entry skips Value[] loads/writeback and returns in a0/a1.
                    if (callee->is_jit_compiled && callee->jit_internal_abi && callee->jit_code_internal &&
                        num_args == callee->jit_num_args && num_args <= 4 && sig->num_returns <= 1) {
                        ph_flush(&ctx, &ph);
                        ph_reset(&ph);

                        for (uint8_t i = 0; i < num_args; i++) {
                            const int16_t off = (int16_t)(i * sizeof(Value));
                            const uint8_t arg_lo = callee->jit_vreg_phys_lo[i];
                            emit_lw_phys(&ctx, arg_lo, off, 18);
                            if (!callee->jit_internal_i32_abi)
                                emit_lw_phys(&ctx, callee->jit_vreg_phys_hi[i], (int16_t)(off + 4), 18);
                        }
                        for (uint8_t i = num_args; i <= callee->jit_max_reg_used && i < 8; i++) {
                            if (callee->jit_call_zero_mask & (UINT64_C(1) << i)) {
                                emit_addi_phys(&ctx, callee->jit_vreg_phys_lo[i], 0, 0);
                                if (!callee->jit_internal_i32_abi && callee->jit_vreg_phys_hi[i] != 31)
                                    emit_addi_phys(&ctx, callee->jit_vreg_phys_hi[i], 0, 0);
                            }
                        }

                        const uintptr_t call_pc = (uintptr_t)exec_buffer + ctx.offset;
                        const int64_t call_delta = (int64_t)(uintptr_t)callee->jit_code_internal - (int64_t)call_pc;
                        if ((call_delta & 1) == 0 && call_delta >= -1048576 && call_delta <= 1048574) {
                            const uint32_t imm = (uint32_t)call_delta;
                            const uint32_t jal_instr =
                                (((imm >> 20) & 1u) << 31) |
                                (((imm >> 1) & 0x3FFu) << 21) |
                                (((imm >> 11) & 1u) << 20) |
                                (((imm >> 12) & 0xFFu) << 12) |
                                (1u << 7) | 0x6Fu;
                            emit_instr(&ctx, jal_instr);
                        } else {
                            emit_call_helper(&ctx, (uintptr_t)callee->jit_code_internal);
                        }
                        if (sig->num_returns > 0) {
                            emit_sw_phys(&ctx, 10, 0, 18);
                            emit_sw_phys(&ctx, callee->jit_internal_i32_abi ? 0 : 11, 4, 18);
                        }
                        ph_reset(&ph);
                        emitted_direct_compact_call = true;
                    }

                    // Fallback: compact Value[] ABI for verified NO_SPILL leaves that lack a register entry.
                    if (!emitted_direct_compact_call && callee->is_jit_compiled && callee->jit_code && callee->jit_compact_call_frame &&
                        callee_regs > 0 && callee_regs <= 8 && num_args <= callee_regs &&
                        temp_space >= (uint16_t)(callee_regs * sizeof(Value))) {
                        ph_flush(&ctx, &ph);
                        ph_reset(&ph);

                        // a0 = instance; a1 = compact callee Value[] at caller sp+0
                        emit_addi_phys(&ctx, 10, 9, 0);
                        emit_addi_phys(&ctx, 11, 2, 0);

                        for (uint8_t i = 0; i < num_args; i++) {
                            int16_t off = (int16_t)(i * sizeof(Value));
                            emit_lw_phys(&ctx, 5, off, 18);
                            emit_lw_phys(&ctx, 6, (int16_t)(off + 4), 18);
                            emit_sw_phys(&ctx, 5, off, 2);
                            emit_sw_phys(&ctx, 6, (int16_t)(off + 4), 2);
                        }
                        for (uint8_t i = num_args; i < callee_regs; i++) {
                            if (callee->jit_call_zero_mask & (UINT64_C(1) << i)) {
                                int16_t off = (int16_t)(i * sizeof(Value));
                                emit_sw_phys(&ctx, 0, off, 2);
                                emit_sw_phys(&ctx, 0, (int16_t)(off + 4), 2);
                            }
                        }

                        // Prefer one-instruction JAL when the precompiled callee is in range.
                        const uintptr_t call_pc = (uintptr_t)exec_buffer + ctx.offset;
                        const int64_t call_delta = (int64_t)(uintptr_t)callee->jit_code - (int64_t)call_pc;
                        if ((call_delta & 1) == 0 && call_delta >= -1048576 && call_delta <= 1048574) {
                            const uint32_t imm = (uint32_t)call_delta;
                            const uint32_t jal_instr =
                                (((imm >> 20) & 1u) << 31) |
                                (((imm >> 1) & 0x3FFu) << 21) |
                                (((imm >> 11) & 1u) << 20) |
                                (((imm >> 12) & 0xFFu) << 12) |
                                (1u << 7) | 0x6Fu; // jal ra, callee
                            emit_instr(&ctx, jal_instr);
                        } else {
                            emit_call_helper(&ctx, (uintptr_t)callee->jit_code);
                        }
                        if (sig->num_returns > 0) {
                            emit_sw_phys(&ctx, 10, 0, 18);
                            emit_sw_phys(&ctx, 11, 4, 18);
                        }
                        ph_reset(&ph);
                        emitted_direct_compact_call = true;
                    }
                }

                if (!emitted_direct_compact_call) {
                    emit_addi_phys(&ctx, 10, 9, 0);
                    if (local_func_idx < 2048) {
                        emit_addi_phys(&ctx, 11, 0, (int16_t)local_func_idx);
                    } else {
                        uint32_t hi = ((local_func_idx + 0x800) & 0xFFFFF000);
                        int16_t lo = (int16_t)(local_func_idx - hi);
                        emit_lui_phys(&ctx, 11, hi);
                        if (lo != 0) emit_addi_phys(&ctx, 11, 11, lo);
                    }
                    emit_addi_phys(&ctx, 12, 18, 0);
                    emit_call_helper(&ctx, (uintptr_t)&jit_call_espb_function);
                }
                break;
            }
            
            case 0x0D: { // CALL_INDIRECT_PTR Rfunc_ptr(u8), type_idx(u16)
                ctx.last_cmp_result_reg = 0xFF;

                uint8_t rptr = *pc++;
                uint16_t type_idx;
                memcpy(&type_idx, pc, sizeof(type_idx)); pc += sizeof(type_idx);

                // a0 = instance
                emit_addi_phys(&ctx, 10, 9, 0);

                // a1 = target_ptr (PTR) from v_regs[rptr]
                emit_lw_phys(&ctx, 11, rptr * 8, 18);

                // a2 = type_idx
                if (type_idx < 2048) {
                    emit_addi_phys(&ctx, 12, 0, (int16_t)type_idx);
                } else {
                    uint32_t hi = ((type_idx + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(type_idx - hi);
                    emit_lui_phys(&ctx, 12, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 12, 12, lo);
                }

                // a3 = v_regs
                emit_addi_phys(&ctx, 13, 18, 0);

                // a4 = num_virtual_regs
                if (num_virtual_regs < 2048) {
                    emit_addi_phys(&ctx, 14, 0, (int16_t)num_virtual_regs);
                } else {
                    uint32_t hi = ((num_virtual_regs + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_virtual_regs - hi);
                    emit_lui_phys(&ctx, 14, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 14, 14, lo);
                }

                // a5 = func_ptr_reg
                emit_addi_phys(&ctx, 15, 0, (int16_t)rptr);

                emit_call_helper(&ctx, (uintptr_t)&espb_jit_call_indirect_ptr);
                break;
            }

            case 0x0B: { // CALL_INDIRECT Rfunc(u8), type_idx(u16)
                ctx.last_cmp_result_reg = 0xFF;

                // Читаем операнды
                uint8_t r_func_idx = *pc++;
                uint16_t expected_type_idx;
                memcpy(&expected_type_idx, pc, sizeof(expected_type_idx)); pc += sizeof(expected_type_idx);

                // ИСПРАВЛЕНО: Используем espb_jit_call_indirect вместо jit_call_espb_function
                // Это позволяет обрабатывать как прямые local_func_idx, так и указатели в data segment
                // (аналогично логике интерпретатора op_0x0B)

                // a0 = instance (s1/x9)
                emit_addi_phys(&ctx, 10, 9, 0);

                // a1 = func_idx_or_ptr из v_regs[r_func_idx]
                emit_lw_phys(&ctx, 11, r_func_idx * 8, 18);

                // a2 = type_idx
                if (expected_type_idx < 2048) {
                    emit_addi_phys(&ctx, 12, 0, (int16_t)expected_type_idx);
                } else {
                    uint32_t hi = ((expected_type_idx + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(expected_type_idx - hi);
                    emit_lui_phys(&ctx, 12, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 12, 12, lo);
                }

                // a3 = v_regs (s2/x18)
                emit_addi_phys(&ctx, 13, 18, 0);

                // a4 = num_virtual_regs
                if (num_virtual_regs < 2048) {
                    emit_addi_phys(&ctx, 14, 0, (int16_t)num_virtual_regs);
                } else {
                    uint32_t hi = ((num_virtual_regs + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_virtual_regs - hi);
                    emit_lui_phys(&ctx, 14, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 14, 14, lo);
                }

                // a5 = func_idx_reg
                emit_addi_phys(&ctx, 15, 0, (int16_t)r_func_idx);

                // Вызываем новый helper с поддержкой func_ptr_map lookup
                emit_call_helper(&ctx, (uintptr_t)&espb_jit_call_indirect);

                break;
            }
            
            case 0x84: { // LOAD.I32 Rd, Ra, offset
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                emit_lw_phys(&ctx, 5, ra * 8, 18);
                if (offset >= -2048 && offset < 2048) {
                    emit_lw_phys(&ctx, 5, offset, 5);
                } else {
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 6, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 6, 6, lo);
                    emit_add_phys(&ctx, 5, 5, 6);
                    emit_lw_phys(&ctx, 5, 0, 5);
                }
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }

            case 0x86: { // LOAD.F32 Rd, Ra, offset (load raw f32 bits)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);

                emit_lw_phys(&ctx, 5, ra * 8, 18);
                if (offset >= -2048 && offset < 2048) {
                    emit_lw_phys(&ctx, 5, offset, 5);
                } else {
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 6, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 6, 6, lo);
                    emit_add_phys(&ctx, 5, 5, 6);
                    emit_lw_phys(&ctx, 5, 0, 5);
                }
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            
            case 0x85: { // LOAD.I64 Rd, Ra, offset
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                emit_lw_phys(&ctx, 5, ra * 8, 18);
                if (offset >= -2048 && offset < 2048) {
                    emit_lw_phys(&ctx, 6, offset, 5);
                } else {
                    // offset doesn't fit in 12-bit immediate: materialize full 32-bit constant
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 7, 5, 7);
                    emit_lw_phys(&ctx, 6, 0, 7);
                }
                emit_sw_phys(&ctx, 6, rd * 8, 18);
                
                if (offset + 4 >= -2048 && offset + 4 < 2048) {
                    emit_lw_phys(&ctx, 6, offset + 4, 5);
                } else {
                    int32_t off32 = (int32_t)offset + 4;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 7, 5, 7);
                    emit_lw_phys(&ctx, 6, 0, 7);
                }
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }

            case 0x87: { // LOAD.F64 Rd, Ra, offset (load raw f64 bits)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);

                // Same encoding/storage as I64 load
                emit_lw_phys(&ctx, 5, ra * 8, 18);

                // low word
                if (offset >= -2048 && offset < 2048) {
                    emit_lw_phys(&ctx, 6, offset, 5);
                } else {
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 7, 5, 7);
                    emit_lw_phys(&ctx, 6, 0, 7);
                }
                emit_sw_phys(&ctx, 6, rd * 8, 18);

                // high word
                int32_t offset_hi = (int32_t)offset + 4;
                if (offset_hi >= -2048 && offset_hi < 2048) {
                    emit_lw_phys(&ctx, 6, (int16_t)offset_hi, 5);
                } else {
                    int32_t off32 = (int32_t)offset + 4;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 7, 5, 7);
                    emit_lw_phys(&ctx, 6, 0, 7);
                }
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }

            case 0x88: { // LOAD.PTR Rd, Ra, offset (load 32-bit pointer)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);

                // NO_SPILL fast-path: get address from physical register if in range
                uint8_t addr_reg = 5;  // default: use t0
                if (no_spill_fastpath && i32_only) {
                    uint8_t pa = FP_MAP_VREG(ra);
                    if (pa != 0) {
                        addr_reg = pa;
                    } else {
                        emit_lw_phys(&ctx, 5, ra * 8, 18);
                    }
                } else {
                    emit_lw_phys(&ctx, 5, ra * 8, 18);
                }

                // load pointer-sized value (RV32 => 4 bytes)
                if (offset >= -2048 && offset < 2048) {
                    emit_lw_phys(&ctx, 6, offset, addr_reg);
                } else {
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 7, addr_reg, 7);
                    emit_lw_phys(&ctx, 6, 0, 7);
                }

                // NO_SPILL fast-path: store result to physical register if in range
                if (no_spill_fastpath && i32_only) {
                    uint8_t pd = FP_MAP_VREG(rd);
                    if (pd != 0) {
                        emit_addi_phys(&ctx, pd, 6, 0);  // mv pd, t1
                        break;
                    }
                }

                emit_sw_phys(&ctx, 6, rd * 8, 18);
                // clear high word for ptr
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            
            case 0x74: { // STORE.I32 Rs, Ra, offset
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // Загружаем значение из v_regs[rs]
                emit_lw_phys(&ctx, 6, rs * 8, 18);  // t1 = v_regs[rs]
                
                // Загружаем базовый адрес из v_regs[ra]
                emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra]
                
                // Сохраняем в память
                if (offset >= -2048 && offset < 2048) {
                    emit_sw_phys(&ctx, 6, offset, 5);  // *(t0 + offset) = t1
                } else {
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 5, 5, 7);
                    emit_sw_phys(&ctx, 6, 0, 5);
                }
                break;
            }

            case 0x78: { // STORE.F32 Rs, Ra, offset (store raw f32 bits)
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);

                // f32 stored in low 32 bits of v_regs[rs]
                emit_lw_phys(&ctx, 6, rs * 8, 18);
                emit_lw_phys(&ctx, 5, ra * 8, 18);

                if (offset >= -2048 && offset < 2048) {
                    emit_sw_phys(&ctx, 6, offset, 5);
                } else {
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 5, 5, 7);
                    emit_sw_phys(&ctx, 6, 0, 5);
                }
                break;
            }

            case 0x79: { // STORE.F64 Rs, Ra, offset (store raw f64 bits)
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);

                // f64 stored as u64 across low/high 32-bit words
                emit_lw_phys(&ctx, 6, rs * 8, 18);      // t1 = lo
                emit_lw_phys(&ctx, 7, rs * 8 + 4, 18);  // t2 = hi
                emit_lw_phys(&ctx, 5, ra * 8, 18);      // t0 = base

                if (offset >= -2048 && offset < 2048) {
                    emit_sw_phys(&ctx, 6, offset, 5);
                    emit_sw_phys(&ctx, 7, offset + 4, 5);
                } else {
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 28, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 28, 28, lo);
                    emit_add_phys(&ctx, 5, 5, 28);
                    emit_sw_phys(&ctx, 6, 0, 5);
                    emit_sw_phys(&ctx, 7, 4, 5);
                }
                break;
            }
            
            case 0x76: { // STORE.I64 Rs, Ra, offset
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // Загружаем базовый адрес
                emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra]
                
                // Загружаем младшие 32 бита из v_regs[rs]
                emit_lw_phys(&ctx, 6, rs * 8, 18);
                
                // Сохраняем младшие 32 бита
                if (offset >= -2048 && offset < 2048) {
                    emit_sw_phys(&ctx, 6, offset, 5);
                } else {
                    int32_t off32 = (int32_t)offset;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 7, 5, 7);
                    emit_sw_phys(&ctx, 6, 0, 7);
                    emit_lw_phys(&ctx, 5, ra * 8, 18);  // Перезагрузить базовый адрес
                }
                
                // Загружаем старшие 32 бита из v_regs[rs] + 4
                emit_lw_phys(&ctx, 6, rs * 8 + 4, 18);
                
                // Сохраняем старшие 32 бита
                if (offset + 4 >= -2048 && offset + 4 < 2048) {
                    emit_sw_phys(&ctx, 6, offset + 4, 5);
                } else {
                    int32_t off32 = (int32_t)offset + 4;
                    uint32_t hi = (((uint32_t)off32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(off32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 7, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 7, 7, lo);
                    emit_add_phys(&ctx, 7, 5, 7);
                    emit_sw_phys(&ctx, 6, 0, 7);
                }
                break;
            }
            
            case 0x90: { // TRUNC.I64.I32 Rd, Rs (обрезка 64->32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // Просто копируем младшие 32 бита
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            
            case 0x96: { // ZEXT.I8.I16 Rd, Rs (zero-extend 8->16)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                
                // andi t0, t0, 0xFF (маска младших 8 бит)
                uint32_t andi_instr = (0xFF << 20) | (5 << 15) | (0b111 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, andi_instr);
                
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }

            case 0x97: { // ZEXT.I8.I32 Rd, Rs (zero-extend 8->32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                
                // andi t0, t0, 0xFF (маска младших 8 бит)
                uint32_t andi_instr = (0xFF << 20) | (5 << 15) | (0b111 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, andi_instr);
                
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }

            case 0x98: { // ZEXT.I8.I64 Rd, Rs (zero-extend 8->64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 5, rs * 8, 18);

                // andi t0, t0, 0xFF
                uint32_t andi_instr = (0xFF << 20) | (5 << 15) | (0b111 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, andi_instr);

                // store low32
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                // store high32 = 0
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            
            case 0x99: { // ZEXT.I16.I32 Rd, Rs (zero-extend 16->32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                
                // Маскируем младшие 16 бит: lui + and
                // lui t1, 0 + addi t1, t1, 0xFFFF не работает, используем сдвиги
                // slli t0, t0, 16
                uint32_t slli_instr = (16 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);
                
                // srli t0, t0, 16
                uint32_t srli_instr = (16 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srli_instr);
                
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }

            case 0x9C: { // SEXT.I8.I16 Rd, Rs (sign-extend 8->16)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 5, rs * 8, 18);

                // slli t0, t0, 24
                uint32_t slli_instr = (24 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);

                // srai t0, t0, 24 (sign-extend 8->32)
                uint32_t srai_instr = (0b0100000 << 25) | (24 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            
            case 0x92: { // TRUNC.I64.I8 Rd, Rs (truncate to I8)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Use low 32 bits of v_regs[rs], truncate to I8 with sign-extension back to I32
                emit_lw_phys(&ctx, 5, rs * 8, 18);

                uint32_t slli_instr = (24 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);

                uint32_t srai_instr = (0b0100000 << 25) | (24 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            case 0x95: { // TRUNC.I16.I8 Rd, Rs (truncate to I8)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 5, rs * 8, 18);

                // slli t0, t0, 24
                uint32_t slli_instr = (24 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);

                // srai t0, t0, 24
                uint32_t srai_instr = (0b0100000 << 25) | (24 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            case 0x94: { // TRUNC.I32.I8 alias
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 5, rs * 8, 18);

                uint32_t slli_instr = (24 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);

                uint32_t srai_instr = (0b0100000 << 25) | (24 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }

            case 0x9E: { // SEXT.I8.I64 Rd, Rs (sign-extend 8->64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 5, rs * 8, 18);

                // slli t0, t0, 24 (shift left to get lowest byte in highest position)
                uint32_t slli_instr = (24 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);

                // srai t0, t0, 24 (arithmetic shift right to sign-extend low 32)
                uint32_t srai_instr = (0b0100000 << 25) | (24 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);

                // store low 32 bits
                emit_sw_phys(&ctx, 5, rd * 8, 18);

                // sign-extend into high 32 bits: srai t0, t0, 31
                uint32_t srai31_instr = (0b0100000 << 25) | (31 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai31_instr);
                emit_sw_phys(&ctx, 5, rd * 8 + 4, 18);
                break;
            }
            
            case 0x93: { // TRUNC.I32.I16 Rd, Rs (truncate to I16 with sign-extension back to I32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // Truncate I32 to I16 with sign-extension back to I32
                // Strategy: shift left 16 bits, then arithmetic shift right 16 bits
                emit_lw_phys(&ctx, 5, rs * 8, 18);  // t0 = v_regs[rs]
                
                // slli t0, t0, 16 (shift left to get lowest halfword in highest position)
                uint32_t slli_instr = (16 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);
                
                // srai t0, t0, 16 (arithmetic shift right to sign-extend)
                uint32_t srai_instr = (0b0100000 << 25) | (16 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);
                
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            
            case 0x9B: { // ZEXT.I32.I64 Rd, Rs (zero-extend 32->64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // Копируем младшие 32 бита
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                
                // Обнуляем старшие 32 бита
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);  // x0 = 0
                break;
            }
            
            case 0x9D: { // SEXT.I8.I32 Rd, Rs (sign-extend 8->32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                
                // Сдвигаем влево на 24, затем вправо арифметически на 24
                // slli t0, t0, 24
                uint32_t slli_instr = (24 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);
                
                // srai t0, t0, 24 (arithmetic shift right)
                uint32_t srai_instr = (0b0100000 << 25) | (24 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);
                
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            
            case 0x9F: { // SEXT.I16.I32 Rd, Rs (sign-extend 16->32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                
                // slli t0, t0, 16
                uint32_t slli_instr = (16 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);
                
                // srai t0, t0, 16
                uint32_t srai_instr = (0b0100000 << 25) | (16 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);
                
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            
            case 0xA0: { // SEXT.I16.I64 Rd, Rs (sign-extend 16->64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 5, rs * 8, 18);

                // slli t0, t0, 16
                uint32_t slli_instr = (16 << 20) | (5 << 15) | (0b001 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, slli_instr);

                // srai t0, t0, 16 (sign-extend to 32)
                uint32_t srai_instr = (0b0100000 << 25) | (16 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);

                // store low 32 bits
                emit_sw_phys(&ctx, 5, rd * 8, 18);

                // sign-extend into high 32 bits: srai t0, t0, 31
                uint32_t srai31_instr = (0b0100000 << 25) | (31 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai31_instr);
                emit_sw_phys(&ctx, 5, rd * 8 + 4, 18);
                break;
            }
            case 0xA1: { // SEXT.I32.I64 alias
                if (no_spill_fastpath) {
                    uint8_t rd = *pc++;
                    uint8_t rs = *pc++;
                    const uint8_t src = FP_MAP_VREG(rs);
                    const uint8_t dst_lo = FP_I64_LO(rd);
                    const uint8_t dst_hi = FP_I64_HI(rd);
                    emit_addi_phys(&ctx, dst_lo, src, 0);
                    const uint32_t srai_instr =
                        (0b0100000u << 25) | (31u << 20) | ((uint32_t)src << 15) |
                        (0b101u << 12) | ((uint32_t)dst_hi << 7) | 0b0010011u;
                    emit_instr(&ctx, srai_instr);
                    break;
                }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Копируем младшие 32 бита
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                emit_sw_phys(&ctx, 5, rd * 8, 18);

                // Расширяем знак в старшие 32 бита: srai t0, t0, 31
                uint32_t srai_instr = (0b0100000 << 25) | (31 << 20) | (5 << 15) | (0b101 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, srai_instr);

                emit_sw_phys(&ctx, 5, rd * 8 + 4, 18);
                break;
            }

            // Float arithmetic F32 (0x60-0x67)
            case 0x60: { // ADD.F32
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                // load r1 -> a0
                if (vcache.kind == VC_F32 && vcache.vreg == r1) {
                    emit_addi_phys(&ctx, 10, 20, 0); // mv a0, s4
                } else {
                    emit_lw_phys(&ctx, 10, r1 * 8, 18);
                }

                // load r2 -> a1
                if (vcache.kind == VC_F32 && vcache.vreg == r2) {
                    emit_addi_phys(&ctx, 11, 20, 0); // mv a1, s4
                } else {
                    emit_lw_phys(&ctx, 11, r2 * 8, 18);
                }

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fadd_f32_bits);

                // evict old cached value if dirty
                if (vcache.kind == VC_F32 && vcache.dirty && vcache.vreg != rd) {
                    emit_sw_phys(&ctx, 20, vcache.vreg * 8, 18);
                }

                // keep result in stable cache (s4)
                emit_addi_phys(&ctx, 20, 10, 0); // mv s4, a0
                vcache.kind = VC_F32;
                vcache.dirty = true;
                vcache.vreg = rd;
                break;
            }
            case 0x61: { // SUB.F32
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                if (vcache.kind == VC_F32 && vcache.vreg == r1) emit_addi_phys(&ctx, 10, 20, 0);
                else emit_lw_phys(&ctx, 10, r1 * 8, 18);

                if (vcache.kind == VC_F32 && vcache.vreg == r2) emit_addi_phys(&ctx, 11, 20, 0);
                else emit_lw_phys(&ctx, 11, r2 * 8, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fsub_f32_bits);

                if (vcache.kind == VC_F32 && vcache.dirty && vcache.vreg != rd) {
                    emit_sw_phys(&ctx, 20, vcache.vreg * 8, 18);
                }
                emit_addi_phys(&ctx, 20, 10, 0);
                vcache.kind = VC_F32;
                vcache.dirty = true;
                vcache.vreg = rd;
                break;
            }
            case 0x62: { // MUL.F32
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                if (vcache.kind == VC_F32 && vcache.vreg == r1) emit_addi_phys(&ctx, 10, 20, 0);
                else emit_lw_phys(&ctx, 10, r1 * 8, 18);

                if (vcache.kind == VC_F32 && vcache.vreg == r2) emit_addi_phys(&ctx, 11, 20, 0);
                else emit_lw_phys(&ctx, 11, r2 * 8, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fmul_f32_bits);

                if (vcache.kind == VC_F32 && vcache.dirty && vcache.vreg != rd) {
                    emit_sw_phys(&ctx, 20, vcache.vreg * 8, 18);
                }
                emit_addi_phys(&ctx, 20, 10, 0);
                vcache.kind = VC_F32;
                vcache.dirty = true;
                vcache.vreg = rd;
                break;
            }
            case 0x63: { // DIV.F32
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                if (vcache.kind == VC_F32 && vcache.vreg == r1) emit_addi_phys(&ctx, 10, 20, 0);
                else emit_lw_phys(&ctx, 10, r1 * 8, 18);

                if (vcache.kind == VC_F32 && vcache.vreg == r2) emit_addi_phys(&ctx, 11, 20, 0);
                else emit_lw_phys(&ctx, 11, r2 * 8, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fdiv_f32_bits);

                if (vcache.kind == VC_F32 && vcache.dirty && vcache.vreg != rd) {
                    emit_sw_phys(&ctx, 20, vcache.vreg * 8, 18);
                }
                emit_addi_phys(&ctx, 20, 10, 0);
                vcache.kind = VC_F32;
                vcache.dirty = true;
                vcache.vreg = rd;
                break;
            }
            case 0x64: { // MIN.F32
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                if (vcache.kind == VC_F32 && vcache.vreg == r1) emit_addi_phys(&ctx, 10, 20, 0);
                else emit_lw_phys(&ctx, 10, r1 * 8, 18);

                if (vcache.kind == VC_F32 && vcache.vreg == r2) emit_addi_phys(&ctx, 11, 20, 0);
                else emit_lw_phys(&ctx, 11, r2 * 8, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fmin_f32_bits);

                if (vcache.kind == VC_F32 && vcache.dirty && vcache.vreg != rd) {
                    emit_sw_phys(&ctx, 20, vcache.vreg * 8, 18);
                }
                emit_addi_phys(&ctx, 20, 10, 0);
                vcache.kind = VC_F32;
                vcache.dirty = true;
                vcache.vreg = rd;
                break;
            }
            case 0x65: { // MAX.F32
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                if (vcache.kind == VC_F32 && vcache.vreg == r1) emit_addi_phys(&ctx, 10, 20, 0);
                else emit_lw_phys(&ctx, 10, r1 * 8, 18);

                if (vcache.kind == VC_F32 && vcache.vreg == r2) emit_addi_phys(&ctx, 11, 20, 0);
                else emit_lw_phys(&ctx, 11, r2 * 8, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fmax_f32_bits);

                if (vcache.kind == VC_F32 && vcache.dirty && vcache.vreg != rd) {
                    emit_sw_phys(&ctx, 20, vcache.vreg * 8, 18);
                }
                emit_addi_phys(&ctx, 20, 10, 0);
                vcache.kind = VC_F32;
                vcache.dirty = true;
                vcache.vreg = rd;
                break;
            }
            case 0x66: { // ABS.F32 (inline: clear sign bit)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // t0 = v_regs[rs]
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                // clear MSB: (t0 << 1) >> 1
                // slli t0, t0, 1
                emit_instr(&ctx, (1u << 20) | (5u << 15) | (0b001u << 12) | (5u << 7) | 0b0010011u);
                // srli t0, t0, 1
                emit_instr(&ctx, (1u << 20) | (5u << 15) | (0b101u << 12) | (5u << 7) | 0b0010011u);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                break;
            }
            case 0x67: { // SQRT.F32
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                if (vcache.kind == VC_F32 && vcache.vreg == rs) emit_addi_phys(&ctx, 10, 20, 0);
                else emit_lw_phys(&ctx, 10, rs * 8, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fsqrt_f32_bits);

                if (vcache.kind == VC_F32 && vcache.dirty && vcache.vreg != rd) {
                    emit_sw_phys(&ctx, 20, vcache.vreg * 8, 18);
                }
                emit_addi_phys(&ctx, 20, 10, 0);
                vcache.kind = VC_F32;
                vcache.dirty = true;
                vcache.vreg = rd;
                break;
            }
            
            // Float arithmetic F64 (0x68-0x6D)
            case 0x68: { // ADD.F64 (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                VCACHE_LOAD_F64(r1, 10, 11);
                VCACHE_LOAD_F64(r2, 12, 13);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_add_f64);

                VCACHE_STORE_F64_RESULT(rd);
                break;
            }
            
            case 0x69: { // SUB.F64 (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                VCACHE_LOAD_F64(r1, 10, 11);
                VCACHE_LOAD_F64(r2, 12, 13);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_sub_f64);
                VCACHE_STORE_F64_RESULT(rd);
                break;
            }
            
            case 0x6A: { // MUL.F64 (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                VCACHE_LOAD_F64(r1, 10, 11);
                VCACHE_LOAD_F64(r2, 12, 13);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_mul_f64);
                VCACHE_STORE_F64_RESULT(rd);
                break;
            }
            
            case 0x6B: { // DIV.F64 (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                VCACHE_LOAD_F64(r1, 10, 11);
                VCACHE_LOAD_F64(r2, 12, 13);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_div_f64);
                VCACHE_STORE_F64_RESULT(rd);
                break;
            }

            case 0x6C: { // MIN.F64 (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                VCACHE_LOAD_F64(r1, 10, 11);
                VCACHE_LOAD_F64(r2, 12, 13);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fmin_f64_bits);
                VCACHE_STORE_F64_RESULT(rd);
                break;
            }

            case 0x6D: { // MAX.F64 (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                VCACHE_LOAD_F64(r1, 10, 11);
                VCACHE_LOAD_F64(r2, 12, 13);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fmax_f64_bits);
                VCACHE_STORE_F64_RESULT(rd);
                break;
            }

            case 0x6E: { // ABS.F64 (inline: clear sign bit)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // lo/hi = v_regs[rs]
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                emit_lw_phys(&ctx, 6, rs * 8 + 4, 18);

                // clear MSB of high word: (hi << 1) >> 1
                emit_instr(&ctx, (1u << 20) | (6u << 15) | (0b001u << 12) | (6u << 7) | 0b0010011u); // slli x6,x6,1
                emit_instr(&ctx, (1u << 20) | (6u << 15) | (0b101u << 12) | (6u << 7) | 0b0010011u); // srli x6,x6,1

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }

            case 0x6F: { // SQRT.F64 (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                VCACHE_LOAD_F64(rs, 10, 11);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fsqrt_f64_bits);
                VCACHE_STORE_F64_RESULT(rd);
                break;
            }
            
            case 0xA5: { // FPROMOTE Rd, Rs (F32 -> F64) (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                if (stable_cache_enabled && vcache.kind == VC_F32 && vcache.vreg == rs) {
                    emit_addi_phys(&ctx, 10, VC0_LO, 0);
                } else {
                    emit_lw_phys(&ctx, 10, rs * 8, 18);
                }

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fpromote_f32_to_f64_bits);
                VCACHE_STORE_F64_RESULT(rd);
                break;
            }

            case 0xAC: { // CVT.F64.I32 Rd, Rs  (F64 -> I32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // a0/a1 = raw f64 bits
                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_f64_i32);

                // return i32 in a0
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                break;
            }

            case 0xAF: { // CVT.U32.F64 Rd, Rs - Convert U32 to F64
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // a0 = u32
                emit_lw_phys(&ctx, 10, rs * 8, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_u32_f64);

                // return double in a0/a1
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                break;
            }
            
            case 0xB1: { // CVT.U64.F64 - Convert U64 to F64
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // a0/a1 = v_regs[rs] (low/high)
                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_u64_f64);

                // return double in a0/a1
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                break;
            }

            case 0xB4: { // CVT.I64.F32 Rd, Rs (I64 -> F32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // a0/a1 = i64 bits
                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_i64_f32_bits);

                // result raw f32 bits in a0
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                break;
            }

            case 0xB5: { // CVT.I64.F64 Rd, Rs (I64 -> F64) (2-entry typed-cache)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // a0/a1 = i64 bits
                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);

                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_i64_f64_bits);
                VCACHE_STORE_F64_RESULT(rd);
                break;
            }
            
            case 0xA4: { // FPROUND (F64 -> F32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);
                
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_fpround_f64_to_f32_bits);
                
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0xA6: { // CVT.F32.U32 (F32 -> U32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_f32_u32);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);

                break;
            }

            case 0xA7: { // CVT.F32.U64 (F32 -> U64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_f32_u64);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);

                break;
            }

            case 0xA8: { // CVT.F64.U32 (F64 -> U32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_f64_u32);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);

                break;
            }

            case 0xA9: { // CVT.F64.U64 (F64 -> U64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_f64_u64);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);

                break;
            }

            case 0xAA: { // CVT.F32.I32 (F32 -> I32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_f32_i32);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_srai_phys(&ctx, 11, 10, 31);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);

                break;
            }

            case 0xAB: { // CVT.F32.I64 (F32 -> I64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_f32_i64);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);

                break;
            }

            case 0xAD: { // CVT.F64.I64 (F64 -> I64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_f64_i64);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);

                break;
            }

            case 0xAE: { // CVT.U32.F32 (U32 -> F32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_u32_f32_bits);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);

                break;
            }

            case 0xB0: { // CVT.U64.F32 (U64 -> F32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_u64_f32_bits);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);

                break;
            }

            case 0xB2: { // CVT.I32.F32 (I32 -> F32)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_i32_f32_bits);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);

                break;
            }

            case 0xB3: { // CVT.I32.F64 (I32 -> F64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                emit_lw_phys(&ctx, 10, rs * 8, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_cvt_i32_f64_bits);

                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);

                break;
            }
            
            // Other float opcodes not yet implemented - fall back to interpreter
            case 0xA2: case 0xA3: {  // (remaining unsupported conversions)

                printf("[JIT ERROR] Float/unsupported opcode 0x%02X in func_idx=%u at offset %zu\n", opcode, func_idx, bytecode_offset);
                free(block_map);
                free(exec_buffer);
                *out_code = NULL;
                *out_size = 0;
                return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
            }
            
            case 0x8F: { // ALLOCA Rd, Rs, align - HEAP-BASED через helper
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                uint8_t align_param = *pc++;
#if defined(ESPB_JIT_ALLOCA_TRACE) && ESPB_JIT_ALLOCA_TRACE
                size_t alloca_native_start = ctx.offset;
#endif

                // ALLOCA reads/writes v_regs through the C helper. Flush both
                // compiler-side caches before the call so the size operand is
                // current and the destination cannot be overwritten by a stale
                // cached value on a later instruction.
                ph_flush(&ctx, &ph);
                ph_reset(&ph);
                VCACHE_FLUSH_ALL();
                
                // ОПТИМИЗАЦИЯ #6: Убрана отладка из hot path
                // printf("[JIT-COMPILE] ALLOCA at offset %ld: rd=%u, rs=%u, align=%u\n", 
                //        (long)(pc - bytecode - 3), rd, rs, align_param);
                
                // Генерируем вызов wrapper: он возвращает v_regs в a0 для явного восстановления s2.
                // Сохраняем caller-saved t0-t6, ra и s1 в pre-allocated temp area.
                // s2 будет восстановлен из явного return value wrapper после всех restore-инструкций.
                // Используем 48-байтный temp_space в нижней части JIT-фрейма (s0 = fp = sp).
                // t0-t6 в RISC-V = x5,x6,x7,x28,x29,x30,x31 (НЕ x5..x11!).
                static const uint8_t t_regs[7] = {5, 6, 7, 28, 29, 30, 31}; // t0-t6
                for (int i = 0; i < 7; ++i) emit_sw_phys(&ctx, t_regs[i], i * 4, 8); // sw tX, i*4(s0)
                emit_sw_phys(&ctx, 1, 28, 8); // sw ra, 28(s0) — jalr в emit_call_helper затирает ra
                emit_sw_phys(&ctx, 9, 32, 8); // preserve s1 (instance)

                // a0 = instance (s1), a1 = v_regs (s2) — оба callee-saved, не трогаются хелпером
                emit_addi_phys(&ctx, 10, 9, 0);
                emit_addi_phys(&ctx, 11, 18, 0);

                // a2 = num_regs_allocated
                // ВАЖНО: нельзя использовать просто (max_reg_used+1) — bytecode может ссылаться
                // на регистры с большими индексами (например R16). Если значение слишком маленькое,
                // espb_jit_alloca_ex не найдёт слот для rd и оставит его нулевым → store по адресу 0.
                // Both execute_jit_code and jit_call_espb_function allocate at least 24
                // Value slots (reserving R16..R23 for lowering temporaries) and at least
                // max_reg_used + 1 slots (capped at 256).
                uint16_t num_regs_allocated = num_virtual_regs;
                if (num_regs_allocated == 0 || num_regs_allocated > 256) num_regs_allocated = 256;
                if ((uint16_t)max_reg_used + 1u > num_regs_allocated) {
                    num_regs_allocated = (uint16_t)max_reg_used + 1u;
                }
                if (num_regs_allocated < 24) num_regs_allocated = 24;
                if (rd >= num_regs_allocated || rs >= num_regs_allocated) {
                    printf("[JIT ERROR] ALLOCA register out of range: rd=%u rs=%u regs=%u func=%u\\n",
                           (unsigned)rd, (unsigned)rs, (unsigned)num_regs_allocated,
                           (unsigned)func_idx);
                    free(exec_buffer);
                    *out_code = NULL;
                    *out_size = 0;
                    free(block_map);
                    return ESPB_ERR_INVALID_REGISTER_INDEX;
                }
                if (num_regs_allocated < 2048) {
                    emit_addi_phys(&ctx, 12, 0, (int16_t)num_regs_allocated);
                } else {
                    uint32_t hi = ((num_regs_allocated + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_regs_allocated - hi);
                    emit_lui_phys(&ctx, 12, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 12, 12, lo);
                }

                // a3 = rd
                emit_addi_phys(&ctx, 13, 0, rd);
                // a4 = rs
                emit_addi_phys(&ctx, 14, 0, rs);
                // a5 = align
                emit_addi_phys(&ctx, 15, 0, align_param);
                
                emit_call_helper(&ctx, (uintptr_t)&espb_jit_alloca_ex_return_regs);

                // Восстанавливаем t0-t6 и ra из temp area (s0+0..s0+31)
                for (int i = 0; i < 7; ++i) emit_lw_phys(&ctx, t_regs[i], i * 4, 8); // lw tX, i*4(s0)
                emit_lw_phys(&ctx, 1, 28, 8); // lw ra, 28(s0)
                emit_lw_phys(&ctx, 9, 32, 8); // restore s1 (instance)
                // Make s2 restoration the final instruction in this helper sequence.
                // a0 is the wrapper's v_regs return value and the restore loads above do not clobber it.
                emit_addi_phys(&ctx, 18, 10, 0); // s2 = a0 (v_regs)
#if defined(ESPB_JIT_ALLOCA_TRACE) && ESPB_JIT_ALLOCA_TRACE
                if (rd == 16 && rs == 19 && trace_alloca_count < 8) {
                    size_t trace_i = trace_alloca_count++;
                    trace_alloca_native_start[trace_i] = alloca_native_start;
                    trace_alloca_native_end[trace_i] = ctx.offset;
                    trace_alloca_bc_offset[trace_i] = (size_t)(pc - bytecode) - 4;
                    trace_alloca_func[trace_i] = func_idx;
                }
#endif
                break;
            }
            
            case 0x10: { // MOV.I8 Rd, Rs (8-bit move)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // Загружаем 32-bit значение (младшие 8 бит валидны)
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                
                // Сохраняем обратно (копируем весь 32-bit word)
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                
                break;
            }
            
            case 0x11: { // MOV.I16 Rd, Rs (16-bit move)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // Загружаем 32-bit значение (младшие 16 бит валидны)
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                
                // Сохраняем обратно
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                
                break;
            }
            
            case 0xBC: { // PTRTOINT Rd(u8), Rs(u8) - Convert PTR to I32
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // PTRTOINT просто копирует 32-битное значение указателя в I32
                // Загружаем нижние 32 бита (указатель) из v_regs[rs]
                emit_lw_phys(&ctx, 5, rs * 8, 18);   // t0 = v_regs[rs] (PTR)
                emit_sw_phys(&ctx, 5, rd * 8, 18);   // v_regs[rd] = t0
                
                // Очищаем старшие 32 бита
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0xBD: { // INTTOPTR Rd(u8), Rs(u8) - Convert I32 to PTR
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // INTTOPTR просто копирует 32-битное значение из rs в rd
                // В ESPB PTR и I32 занимают одинаковое пространство (32 бита)
                emit_lw_phys(&ctx, 5, rs * 8, 18);   // Загружаем значение из v_regs[rs]
                emit_sw_phys(&ctx, 5, rd * 8, 18);   // Сохраняем в v_regs[rd]
                
                // Очищаем старшие 32 бита (для PTR всегда 0)
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0xD7: // ATOMIC.RMW.ADD.I32
            case 0xD8: // ATOMIC.RMW.SUB.I32
            case 0xD9: // ATOMIC.RMW.AND.I32
            case 0xDA: // ATOMIC.RMW.OR.I32
            case 0xDB: // ATOMIC.RMW.XOR.I32
            case 0xDC: { // ATOMIC.RMW.XCHG.I32 (Swap/Exchange)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                uint8_t rv = *pc++;
                
                // Ra содержит адрес (PTR), Rv содержит значение
                // Rd получает старое значение
                
                // ESP32-C3 (RV32IMAC) does NOT support AMO instructions!
                // Use helper functions with GCC __atomic_* built-ins instead.
                
                // Select helper function based on opcode
                uintptr_t helper = 0;
                switch (opcode) {
                    case 0xD7: helper = (uintptr_t)&jit_atomic_fetch_add_4; break;
                    case 0xD8: helper = (uintptr_t)&jit_atomic_fetch_sub_4; break;
                    case 0xD9: helper = (uintptr_t)&jit_atomic_fetch_and_4; break;
                    case 0xDA: helper = (uintptr_t)&jit_atomic_fetch_or_4; break;
                    case 0xDB: helper = (uintptr_t)&jit_atomic_fetch_xor_4; break;
                    case 0xDC: helper = (uintptr_t)&jit_atomic_exchange_4; break;
                }
                
                // Prepare arguments: a0 = address (ptr), a1 = value
                // a0 = v_regs[ra].ptr (address)
                emit_lw_phys(&ctx, 10, ra * 8, 18);  // a0 = v_regs[ra]
                // a1 = v_regs[rv].i32 (value)
                emit_lw_phys(&ctx, 11, rv * 8, 18);  // a1 = v_regs[rv]
                
                // Call helper function
                emit_call_helper(&ctx, helper);
                
                // Result is in a0, store to v_regs[rd]
                emit_sw_phys(&ctx, 10, rd * 8, 18);  // v_regs[rd].lo = a0
                
                // Zero high 32 bits
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0xDE: { // ATOMIC.LOAD.I32 Rd(u8), Ra(u8)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                
                // ESP32-C3: Use helper function instead of LR.W
                // a0 = address
                emit_lw_phys(&ctx, 10, ra * 8, 18);
                
                // Call jit_atomic_load_4
                emit_call_helper(&ctx, (uintptr_t)&jit_atomic_load_4);
                
                // Result in a0, store to v_regs[rd]
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                
                // Zero high 32 bits
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0xDF: { // ATOMIC.STORE.I32 Rs(u8), Ra(u8)
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                
                // ESP32-C3: Use helper function instead of AMOSWAP
                // a0 = address
                emit_lw_phys(&ctx, 10, ra * 8, 18);
                // a1 = value
                emit_lw_phys(&ctx, 11, rs * 8, 18);
                
                // Call jit_atomic_store_4
                emit_call_helper(&ctx, (uintptr_t)&jit_atomic_store_4);
                
                break;
            }
            
            case 0xDD: { // ATOMIC.RMW.CMPXCHG.I32 Rd(u8), Ra(u8), Rexp(u8), Rdes(u8)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                uint8_t rexp = *pc++;
                uint8_t rdes = *pc++;

                // ESP32-C3: Use helper function instead of LR/SC loop
                // jit_atomic_compare_exchange_4(ptr, &expected, desired) 
                // After the call, expected contains the actual value read
                
                // a0 = address (v_regs[ra].ptr)
                emit_lw_phys(&ctx, 10, ra * 8, 18);
                
                // a1 = &v_regs[rexp].i32 (pointer to expected value)
                // s2 (x18) contains v_regs base address
                emit_addi_phys(&ctx, 11, 18, rexp * 8);  // a1 = v_regs + rexp*8
                
                // a2 = desired (v_regs[rdes].i32)
                emit_lw_phys(&ctx, 12, rdes * 8, 18);
                
                // Call jit_atomic_compare_exchange_4
                emit_call_helper(&ctx, (uintptr_t)&jit_atomic_compare_exchange_4);
                
                // After the call, v_regs[rexp] contains the actual value that was read
                // Copy it to v_regs[rd]
                emit_lw_phys(&ctx, 5, rexp * 8, 18);  // t0 = v_regs[rexp] (actual value)
                emit_sw_phys(&ctx, 5, rd * 8, 18);   // v_regs[rd] = t0
                
                // Zero high 32 bits of the old-value result.
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                // The CMPXCHG contract returns success in Rexp; helper returns it in a0.
                emit_sw_phys(&ctx, 10, rexp * 8, 18);
                emit_sw_phys(&ctx, 0, rexp * 8 + 4, 18);
                
                break;
            }
            
            // NOTE: Old 0xDD code was here, see new implementation above
            #if 0 // OLD CODE DISABLED
                // Ra содержит адрес (PTR)
                // Rexp содержит ожидаемое значение (expected)
                // Rdes содержит желаемое значение (desired)
                // Rd получит фактическое прочитанное значение
                
                // Загружаем адрес из v_regs[ra] в t1 (x6)
                emit_lw_phys(&ctx, 6, ra * 8, 18);  // t1 = v_regs[ra] (адрес)
                
                // Загружаем expected из v_regs[rexp] в t2 (x7)
                emit_lw_phys(&ctx, 7, rexp * 8, 18);  // t2 = v_regs[rexp] (expected)
                
                // Загружаем desired из v_regs[rdes] в a3 (x13)
                emit_lw_phys(&ctx, 13, rdes * 8, 18);  // a3 = v_regs[rdes] (desired)
                
                // Реализация CAS через LR/SC loop
                // retry:
                size_t retry_label = ctx.offset;
                
                // LR.W t0, (t1) - Load Reserved
                emit_lr_w_phys(&ctx, 5, 6);  // t0 = *addr (load reserved)
                
                // Сравниваем t0 с t2 (expected)
                // BNE t0, t2, done - если не равны, выходим
                size_t done_branch = ctx.offset;
                emit_bne_phys(&ctx, 5, 7, 0);  // Временный offset, будет исправлен
                
                // SC.W a4, a3, (t1) - Store Conditional
                emit_sc_w_phys(&ctx, 14, 13, 6);  // a4 = SC result (0=success, 1=fail)
                
                // BNE a4, x0, retry - если SC не удался, повторяем
                int32_t retry_offset = (int32_t)retry_label - (int32_t)ctx.offset;
                emit_bne_phys(&ctx, 14, 0, (int16_t)retry_offset);
                
                // done: (метка для выхода из CAS)
                size_t done_label = ctx.offset;
                
                // Патчим done_branch
                int32_t done_offset = (int32_t)done_label - (int32_t)done_branch;
                uint32_t* branch_instr = (uint32_t*)(ctx.buffer + done_branch);
                *branch_instr = encode_branch_instr(0b001, 5, 7, (int16_t)done_offset);
                
                // Сохраняем прочитанное значение в v_regs[rd]
                emit_sw_phys(&ctx, 5, rd * 8, 18);  // v_regs[rd] = t0
                
                // Очищаем старшие 32 бита
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                
                break;
            }
            #endif // OLD CODE DISABLED
            
            case 0xF0: // ATOMIC.RMW.ADD.I64
            case 0xF1: // ATOMIC.RMW.SUB.I64
            case 0xF2: // ATOMIC.RMW.AND.I64
            case 0xF3: // ATOMIC.RMW.OR.I64
            case 0xF4: // ATOMIC.RMW.XOR.I64
            case 0xF5: { // ATOMIC.RMW.XCHG.I64
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                uint8_t rv = *pc++;
                
                // 64-битные атомарные операции используют __atomic_fetch_* с 64-битными значениями
                // Ra = адрес (PTR), Rv = 64-битное значение, Rd = получит старое 64-битное значение
                
                // a0 = адрес из v_regs[ra]
                emit_lw_phys(&ctx, 10, ra * 8, 18);
                
                // a1 = v_regs[rv] low, a2 = v_regs[rv] high (64-битное значение для операции)
                emit_lw_phys(&ctx, 11, rv * 8, 18);
                emit_lw_phys(&ctx, 12, rv * 8 + 4, 18);
                
                // a3 = __ATOMIC_SEQ_CST (5)
                emit_addi_phys(&ctx, 13, 0, 5);
                
                // Вызываем соответствующую wrapper функцию для атомарной операции
                // Результат возвращается в a0:a1 (64-битное значение)
                switch (opcode) {
                    case 0xF0: emit_call_helper(&ctx, (uintptr_t)&jit_atomic_fetch_add_8); break;
                    case 0xF1: emit_call_helper(&ctx, (uintptr_t)&jit_atomic_fetch_sub_8); break;
                    case 0xF2: emit_call_helper(&ctx, (uintptr_t)&jit_atomic_fetch_and_8); break;
                    case 0xF3: emit_call_helper(&ctx, (uintptr_t)&jit_atomic_fetch_or_8); break;
                    case 0xF4: emit_call_helper(&ctx, (uintptr_t)&jit_atomic_fetch_xor_8); break;
                    case 0xF5: emit_call_helper(&ctx, (uintptr_t)&jit_atomic_exchange_8); break;
                }
                
                // Сохраняем результат (a0:a1) в v_regs[rd]
                emit_sw_phys(&ctx, 10, rd * 8, 18);      // low
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);  // high
                
                break;
            }
            
            case 0xEC: { // ATOMIC.LOAD.I64 Rd(u8), Ra(u8)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                
                // Для 64-битной атомарной загрузки используем wrapper
                // a0 = адрес
                emit_lw_phys(&ctx, 10, ra * 8, 18);
                
                // Вызов __atomic_load_n для 64-бит
                emit_call_helper(&ctx, (uintptr_t)&jit_atomic_load_8);
                
                // Результат в a0:a1, сохраняем в v_regs[rd]
                emit_sw_phys(&ctx, 10, rd * 8, 18);      // low
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);  // high
                
                break;
            }
            
            case 0xED: { // ATOMIC.STORE.I64 Rs(u8), Ra(u8)
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                
                // a0 = адрес
                emit_lw_phys(&ctx, 10, ra * 8, 18);
                
                // a1 = value_low, a2 = value_high
                emit_lw_phys(&ctx, 11, rs * 8, 18);
                emit_lw_phys(&ctx, 12, rs * 8 + 4, 18);
                
                // Вызов __atomic_store_n для 64-бит
                emit_call_helper(&ctx, (uintptr_t)&jit_atomic_store_8);
                
                break;
            }
            
            case 0xEE: { // ATOMIC.FENCE
                // Генерируем FENCE инструкцию RISC-V
                // FENCE iorw, iorw (полный барьер памяти)
                // Формат: fm[31:28]=0000, pred[27:24]=1111, succ[23:20]=1111, rs1[19:15]=0, funct3[14:12]=000, rd[11:7]=0, opcode[6:0]=0001111
                emit_instr(&ctx, 0x0FF0000F);  // FENCE iorw, iorw
                
                break;
            }
            
            case 0xF6: { // ATOMIC.RMW.CMPXCHG.I64
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                uint8_t rexp = *pc++;
                uint8_t rdes = *pc++;
                
                // CAS для 64-битных значений
                // a0 = адрес
                emit_lw_phys(&ctx, 10, ra * 8, 18);
                
                // a1 = &expected (указатель на v_regs[rexp])
                emit_addi_phys(&ctx, 11, 18, rexp * 8);
                
                // a2 = desired_low, a3 = desired_high
                emit_lw_phys(&ctx, 12, rdes * 8, 18);
                emit_lw_phys(&ctx, 13, rdes * 8 + 4, 18);
                
                // a4 = success_memorder (__ATOMIC_SEQ_CST = 5)
                emit_addi_phys(&ctx, 14, 0, 5);
                
                // a5 = failure_memorder (__ATOMIC_SEQ_CST = 5)
                emit_addi_phys(&ctx, 15, 0, 5);
                
                // Вызов wrapper для atomic_compare_exchange
                emit_call_helper(&ctx, (uintptr_t)&jit_atomic_compare_exchange_8);
                
                // expected обновлён по месту в v_regs[rexp], копируем в v_regs[rd]
                emit_lw_phys(&ctx, 5, rexp * 8, 18);
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_lw_phys(&ctx, 5, rexp * 8 + 4, 18);
                emit_sw_phys(&ctx, 5, rd * 8 + 4, 18);
                // Helper return value is the cmpxchg success flag in a0.
                emit_sw_phys(&ctx, 10, rexp * 8, 18);
                emit_sw_phys(&ctx, 0, rexp * 8 + 4, 18);
                
                break;
            }
            
            case 0x50: { // ADD.I64.IMM8 Rd(u8), Rs(u8), imm8(i8)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;
                
                // 64-битное сложение с immediate
                // Загружаем значение (64-bit) из v_regs[rs]
                emit_lw_phys(&ctx, 5, rs * 8, 18);      // t0 = low (old_low)
                emit_lw_phys(&ctx, 6, rs * 8 + 4, 18);  // t1 = high
                
                // Сохраняем old_low в t3 ДО модификации
                emit_addi_phys(&ctx, 28, 5, 0);  // t3 = old_low
                
                // Добавляем imm к младшей части (imm8 всегда в диапазоне ADDI)
                emit_addi_phys(&ctx, 5, 5, imm);  // t0 = new_low = old_low + imm
                
                // Проверяем переполнение (carry) для старшей части
                if (imm >= 0) {
                    // Carry при сложении положительного: new_low < old_low (unsigned)
                    emit_sltu_phys(&ctx, 29, 5, 28);  // t4 = (new_low < old_low) ? 1 : 0
                    emit_add_phys(&ctx, 6, 6, 29);  // high += carry
                } else {
                    // Borrow при сложении отрицательного (вычитании): new_low > old_low (unsigned)
                    emit_sltu_phys(&ctx, 29, 28, 5);  // t4 = (old_low < new_low) ? 1 : 0
                    emit_sub_phys(&ctx, 6, 6, 29);  // high -= borrow
                }
                
                // Сохраняем результат
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x51: { // SUB.I64.IMM8 Rd(u8), Rs(u8), imm8(i8)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;
                
                // 64-битное вычитание с immediate: rs - imm
                // Эквивалентно rs + (-imm)
                int16_t neg_imm = (int16_t)(-imm);  // Use int16_t to handle -(-128) = 128 correctly
                
                // Загружаем значение (64-bit) из v_regs[rs]
                emit_lw_phys(&ctx, 5, rs * 8, 18);      // t0 = old_low
                emit_lw_phys(&ctx, 6, rs * 8 + 4, 18);  // t1 = high
                
                // Сохраняем old_low в t3 ДО модификации
                emit_addi_phys(&ctx, 28, 5, 0);  // t3 = old_low
                
                // Вычитаем imm из младшей части (добавляем -imm)
                emit_addi_phys(&ctx, 5, 5, neg_imm);  // t0 = new_low = old_low - imm
                
                // Проверяем заём (borrow) для старшей части
                if (imm > 0) {
                    // Вычитаем положительное: borrow если new_low > old_low (unsigned wrap)
                    emit_sltu_phys(&ctx, 29, 28, 5);  // t4 = (old_low < new_low) ? 1 : 0
                    emit_sub_phys(&ctx, 6, 6, 29);  // high -= borrow
                } else if (imm < 0) {
                    // Вычитаем отрицательное (добавляем положительное): carry если new_low < old_low
                    emit_sltu_phys(&ctx, 29, 5, 28);  // t4 = (new_low < old_low) ? 1 : 0
                    emit_add_phys(&ctx, 6, 6, 29);  // high += carry
                }
                // imm == 0: no carry/borrow
                
                // Сохраняем результат
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x52: { // MUL.I64.IMM8 Rd(u8), Rs(u8), imm8(i8)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;
                
                // 64-битное умножение на immediate
                // Вызываем helper функцию для 64-bit multiplication
                // a0:a1 = multiplicand (from v_regs[rs])
                emit_lw_phys(&ctx, 10, rs * 8, 18);      // a0 = low
                emit_lw_phys(&ctx, 11, rs * 8 + 4, 18);  // a1 = high
                
                // a2:a3 = multiplier (sign-extended imm8)
                emit_addi_phys(&ctx, 12, 0, (int16_t)imm);  // a2 = imm (sign-extended)
                emit_srai_phys(&ctx, 13, 12, 31);  // a3 = sign extension of imm
                
                // Вызываем helper для 64-bit multiplication
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_mul64);
                
                // Результат в a0:a1, сохраняем в v_regs[rd]
                emit_sw_phys(&ctx, 10, rd * 8, 18);      // low
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);  // high
                
                break;
            }
            
            case 0x53: { // DIVS.I64.IMM8 Rd(u8), R1(u8), imm8(i8)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm = (int8_t)*pc++;
                
                // 64-битное деление с immediate делителем
                // Проверяем деление на 0 и overflow во время компиляции
                if (imm == 0) {
                    printf("[JIT ERROR] DIVS.I64.IMM8: Division by zero at compile time\n");
                    *out_code = NULL;
                    *out_size = 0;
                    free(block_map);
                    return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
                }
                
                // Оптимизация: для степеней двойки используем арифметический сдвиг
                bool is_power_of_2 = (imm > 0) && ((imm & (imm - 1)) == 0);
                bool is_neg_power_of_2 = (imm < 0) && (((-imm) & ((-imm) - 1)) == 0);
                
                if (is_power_of_2) {
                    // Деление на положительную степень 2: просто арифметический сдвиг вправо
                    int shift = 0;
                    int8_t temp = imm;
                    while (temp > 1) { temp >>= 1; shift++; }
                    
                    // Загружаем значение (64-bit) из v_regs[r1]
                    emit_lw_phys(&ctx, 5, r1 * 8, 18);      // t0 = low
                    emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);  // t1 = high
                    
                    // Для signed division: if (val < 0) val += (divisor - 1)
                    // Проверяем знак (high part)
                    emit_srai_phys(&ctx, 7, 6, 31);  // t2 = sign extension (all 1s if negative)
                    
                    // bias = (1 << shift) - 1
                    int32_t bias = (1 << shift) - 1;
                    if (bias < 2048) {
                        emit_addi_phys(&ctx, 28, 0, bias);  // t3 = bias
                    } else {
                        uint32_t hi = ((bias + 0x800) & 0xFFFFF000);
                        int16_t lo = (int16_t)(bias - hi);
                        emit_lui_phys(&ctx, 28, hi);
                        if (lo != 0) emit_addi_phys(&ctx, 28, 28, lo);
                    }
                    
                    // masked_bias = t2 & t3 (bias if negative, 0 if positive)
                    emit_and_phys(&ctx, 28, 7, 28);  // t3 = masked_bias
                    
                    // Add bias to low part
                    emit_add_phys(&ctx, 5, 5, 28);  // t0 += masked_bias
                    // Carry to high part
                    emit_sltu_phys(&ctx, 29, 5, 28);  // t4 = carry
                    emit_add_phys(&ctx, 6, 6, 29);  // t1 += carry
                    
                    // Арифметический сдвиг вправо (64-bit)
                    if (shift == 0) {
                        // Divide by 1: no-op
                    } else if (shift < 32) {
                        // Сдвиг менее 32 бит
                        emit_srli_phys(&ctx, 5, 5, shift);  // low >>= shift
                        emit_slli_phys(&ctx, 29, 6, 32 - shift);  // temp = high << (32-shift)
                        emit_or_phys(&ctx, 5, 5, 29);  // low |= temp
                        emit_srai_phys(&ctx, 6, 6, shift);  // high >>= shift (arithmetic)
                    } else {
                        // Сдвиг >= 32 бит
                        emit_srai_phys(&ctx, 5, 6, shift - 32);  // low = high >> (shift-32)
                        emit_srai_phys(&ctx, 6, 6, 31);  // high = sign extension
                    }
                    
                    // Сохраняем результат
                    emit_sw_phys(&ctx, 5, rd * 8, 18);
                    emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                    
                } else if (is_neg_power_of_2) {
                    // Деление на отрицательную степень 2: сдвиг + инверсия знака
                    int shift = 0;
                    int8_t temp = -imm;
                    while (temp > 1) { temp >>= 1; shift++; }
                    
                    // Аналогично положительной степени, но с инверсией результата
                    // (реализация аналогична выше, но с NEG в конце)
                    // Для краткости используем общий путь через helper
                    goto divs_i64_general_case;
                    
                } else {
divs_i64_general_case:
                    // Общий случай: вызываем helper функцию для 64-bit division
                    // a0:a1 = dividend (from v_regs[r1])
                    emit_lw_phys(&ctx, 10, r1 * 8, 18);
                    emit_lw_phys(&ctx, 11, r1 * 8 + 4, 18);
                    
                    // a2:a3 = divisor (sign-extended imm8)
                    emit_addi_phys(&ctx, 12, 0, (int16_t)imm);
                    if (imm < 0) {
                        emit_addi_phys(&ctx, 13, 0, -1);  // 0xFFFFFFFF
                    } else {
                        emit_addi_phys(&ctx, 13, 0, 0);
                    }
                    
                    // Вызываем helper для 64-bit signed division
                    emit_call_helper(&ctx, (uintptr_t)&jit_divs_i64);
                    
                    // Результат в a0:a1
                    emit_sw_phys(&ctx, 10, rd * 8, 18);
                    emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                }
                
                break;
            }
            
            case 0x54: { // DIVU.I64.IMM8 Rd(u8), R1(u8), imm8(u8) - Unsigned division
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t imm = *pc++;
                
                // Проверка деления на 0
                if (imm == 0) {
                    printf("[JIT ERROR] DIVU.I64.IMM8: Division by zero at compile time\n");
                    *out_code = NULL;
                    *out_size = 0;
                    free(block_map);
                    return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
                }
                
                // Оптимизация: для степеней 2 используем логический сдвиг
                bool is_power_of_2 = (imm & (imm - 1)) == 0;
                
                if (is_power_of_2) {
                    // Деление на степень 2: просто логический сдвиг вправо
                    int shift = 0;
                    uint8_t temp = imm;
                    while (temp > 1) { temp >>= 1; shift++; }
                    
                    // Загружаем значение (64-bit) из v_regs[r1]
                    emit_lw_phys(&ctx, 5, r1 * 8, 18);      // t0 = low
                    emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);  // t1 = high
                    
                    // Логический сдвиг вправо (64-bit unsigned)
                    if (shift == 0) {
                        // Divide by 1: no-op
                    } else if (shift < 32) {
                        // Сдвиг менее 32 бит
                        emit_srli_phys(&ctx, 5, 5, shift);  // low >>= shift
                        emit_slli_phys(&ctx, 29, 6, 32 - shift);  // temp = high << (32-shift)
                        emit_or_phys(&ctx, 5, 5, 29);  // low |= temp
                        emit_srli_phys(&ctx, 6, 6, shift);  // high >>= shift (logical)
                    } else {
                        // Сдвиг >= 32 бит
                        emit_srli_phys(&ctx, 5, 6, shift - 32);  // low = high >> (shift-32)
                        emit_addi_phys(&ctx, 6, 0, 0);  // high = 0
                    }
                    
                    // Сохраняем результат
                    emit_sw_phys(&ctx, 5, rd * 8, 18);
                    emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                    
                } else {
                    // Общий случай: вызываем helper
                    emit_lw_phys(&ctx, 10, r1 * 8, 18);
                    emit_lw_phys(&ctx, 11, r1 * 8 + 4, 18);
                    
                    // a2:a3 = divisor (zero-extended imm8)
                    emit_addi_phys(&ctx, 12, 0, (uint8_t)imm);
                    emit_addi_phys(&ctx, 13, 0, 0);  // high = 0
                    
                    // Вызываем helper
                    emit_call_helper(&ctx, (uintptr_t)&jit_divu_i64);
                    
                    // Результат в a0:a1
                    emit_sw_phys(&ctx, 10, rd * 8, 18);
                    emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                }
                
                break;
            }
            
            case 0x56: { // REMU.I64.IMM8 Rd(u8), R1(u8), imm8(u8) - Unsigned remainder
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t imm = *pc++;
                
                // Проверка деления на 0
                if (imm == 0) {
                    printf("[JIT ERROR] REMU.I64.IMM8: Division by zero at compile time\n");
                    *out_code = NULL;
                    *out_size = 0;
                    free(block_map);
                    return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
                }
                
                // Для остатка используем helper
                // a0:a1 = dividend
                emit_lw_phys(&ctx, 10, r1 * 8, 18);
                emit_lw_phys(&ctx, 11, r1 * 8 + 4, 18);
                
                // a2:a3 = divisor (zero-extended imm8)
                emit_addi_phys(&ctx, 12, 0, (uint8_t)imm);
                emit_addi_phys(&ctx, 13, 0, 0);
                
                // Вызываем helper
                emit_call_helper(&ctx, (uintptr_t)&jit_remu_i64);
                
                // Результат в a0:a1
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                
                break;
            }
            case 0x7A: { // STORE.PTR Rs(u8), Ra(u8), offset(i16)
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // Сохраняем указатель (PTR) из v_regs[rs] в память по адресу v_regs[ra] + offset
                // Загружаем адрес из v_regs[ra]
                emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (base address)
                
                // Загружаем значение указателя из v_regs[rs]
                emit_lw_phys(&ctx, 6, rs * 8, 18);  // t1 = v_regs[rs] (pointer value)
                
                // Вычисляем эффективный адрес и сохраняем
                if (offset >= -2048 && offset < 2048) {
                    // SW t1, offset(t0)
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF);
                    uint32_t imm_11_5 = (imm_bits >> 5) << 25;
                    uint32_t imm_4_0 = (imm_bits & 0x1F) << 7;
                    emit_instr(&ctx, imm_11_5 | (6 << 20) | (5 << 15) | (0b010 << 12) | imm_4_0 | 0b0100011);
                } else {
                    // Для больших offset используем временный регистр
                    uint32_t abs_off = (offset < 0) ? -offset : offset;
                    emit_lui_phys(&ctx, 28, (abs_off + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, (int16_t)(abs_off & 0xFFF));
                    if (offset < 0) {
                        emit_sub_phys(&ctx, 28, 0, 28);  // NEG t3
                    }
                    emit_add_phys(&ctx, 28, 5, 28);  // t3 = t0 + offset
                    // SW t1, 0(t3)
                    emit_instr(&ctx, (6 << 20) | (28 << 15) | (0b010 << 12) | 0b0100011);
                }
                
                break;
            }
            
            case 0x80: { // LOAD.I8 Rd(u8), Ra(u8), offset(i16)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // NO_SPILL fast-path: get address from physical register if in range
                uint8_t addr_reg = 5;  // default: use t0
                if (no_spill_fastpath && i32_only) {
                    uint8_t pa = FP_MAP_VREG(ra);
                    if (pa != 0) {
                        addr_reg = pa;  // use physical register directly
                    } else {
                        // ra out of range, load from memory
                        emit_lw_phys(&ctx, 5, ra * 8, 18);
                    }
                } else {
                    // Standard path: load address from memory
                    emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (address)
                }
                
                // Загружаем байт со знаковым расширением: LB (Load Byte signed)
                // LB rd, offset(rs1): opcode=0000011, funct3=000
                if (offset >= -2048 && offset < 2048) {
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
                    emit_instr(&ctx, imm_bits | (addr_reg << 15) | (0b000 << 12) | (6 << 7) | 0b0000011);  // lb t1, offset(addr_reg)
                } else {
                    // Для больших offset используем временный регистр
                    uint32_t abs_off = (offset < 0) ? -offset : offset;
                    emit_lui_phys(&ctx, 28, (abs_off + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, (int16_t)(abs_off & 0xFFF));
                    if (offset < 0) {
                        // NEG t3, t3
                        emit_sub_phys(&ctx, 28, 0, 28);
                    }
                    emit_add_phys(&ctx, 28, addr_reg, 28);  // t3 = addr_reg + offset
                    // LB t1, 0(t3)
                    emit_instr(&ctx, (0 << 20) | (28 << 15) | (0b000 << 12) | (6 << 7) | 0b0000011);
                }
                
                // NO_SPILL fast-path: store result to physical register if in range
                if (no_spill_fastpath && i32_only) {
                    uint8_t pd = FP_MAP_VREG(rd);
                    if (pd != 0) {
                        emit_addi_phys(&ctx, pd, 6, 0);  // mv pd, t1
                        break;
                    }
                }
                
                // Standard path: store to memory
                emit_sw_phys(&ctx, 6, rd * 8, 18);
                
                // Sign extend to 64-bit: заполняем старшую часть в зависимости знака
                emit_srai_phys(&ctx, 7, 6, 31);  // t2 = t1 >> 31 (sign extension)
                emit_sw_phys(&ctx, 7, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x81: { // LOAD.I8U Rd(u8), Ra(u8), offset(i16) - Load unsigned byte
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // Загружаем адрес из v_regs[ra]
                emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (address)
                
                // Загружаем байт с нулевым расширением: LBU (Load Byte Unsigned)
                // LBU rd, offset(rs1): opcode=0000011, funct3=100
                if (offset >= -2048 && offset < 2048) {
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
                    emit_instr(&ctx, imm_bits | (5 << 15) | (0b100 << 12) | (6 << 7) | 0b0000011);  // lbu t1, offset(t0)
                } else {
                    // Для больших offset
                    uint32_t abs_off = (offset < 0) ? -offset : offset;
                    emit_lui_phys(&ctx, 28, (abs_off + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, (int16_t)(abs_off & 0xFFF));
                    if (offset < 0) {
                        emit_sub_phys(&ctx, 28, 0, 28);
                    }
                    emit_add_phys(&ctx, 28, 5, 28);  // t3 = t0 + offset
                    emit_instr(&ctx, (0 << 20) | (28 << 15) | (0b100 << 12) | (6 << 7) | 0b0000011);  // lbu t1, 0(t3)
                }
                
                // Сохраняем результат (zero-extended byte -> U32)
                emit_sw_phys(&ctx, 6, rd * 8, 18);
                
                // Zero extend to 64-bit: старшая часть = 0
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);  // x0 = 0
                
                break;
            }
            
            case 0x82: { // LOAD.I16S Rd(u8), Ra(u8), offset(i16) - Load signed halfword
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // NO_SPILL fast-path: get address from physical register if in range
                uint8_t addr_reg = 5;  // default: use t0
                if (no_spill_fastpath && i32_only) {
                    uint8_t pa = FP_MAP_VREG(ra);
                    if (pa != 0) {
                        addr_reg = pa;  // use physical register directly
                    } else {
                        emit_lw_phys(&ctx, 5, ra * 8, 18);
                    }
                } else {
                    emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (address)
                }
                
                // Загружаем halfword со знаковым расширением: LH (Load Halfword signed)
                // LH rd, offset(rs1): opcode=0000011, funct3=001
                if (offset >= -2048 && offset < 2048) {
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
                    emit_instr(&ctx, imm_bits | (addr_reg << 15) | (0b001 << 12) | (6 << 7) | 0b0000011);  // lh t1, offset(addr_reg)
                } else {
                    uint32_t abs_off = (offset < 0) ? -offset : offset;
                    emit_lui_phys(&ctx, 28, (abs_off + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, (int16_t)(abs_off & 0xFFF));
                    if (offset < 0) {
                        emit_sub_phys(&ctx, 28, 0, 28);
                    }
                    emit_add_phys(&ctx, 28, addr_reg, 28);  // t3 = addr_reg + offset
                    emit_instr(&ctx, (0 << 20) | (28 << 15) | (0b001 << 12) | (6 << 7) | 0b0000011);  // lh t1, 0(t3)
                }
                
                // NO_SPILL fast-path: store result to physical register if in range
                if (no_spill_fastpath && i32_only) {
                    uint8_t pd = FP_MAP_VREG(rd);
                    if (pd != 0) {
                        emit_addi_phys(&ctx, pd, 6, 0);  // mv pd, t1
                        break;
                    }
                }
                
                // Standard path: store to memory
                emit_sw_phys(&ctx, 6, rd * 8, 18);
                
                // Sign extend to 64-bit
                emit_srai_phys(&ctx, 7, 6, 31);  // t2 = t1 >> 31 (sign extension)
                emit_sw_phys(&ctx, 7, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x83: { // LOAD.U16 Rd(u8), Ra(u8), offset(i16) - Load unsigned halfword
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // Загружаем адрес из v_regs[ra]
                emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (address)
                
                // Загружаем halfword с нулевым расширением: LHU (Load Halfword Unsigned)
                // LHU rd, offset(rs1): opcode=0000011, funct3=101
                if (offset >= -2048 && offset < 2048) {
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
                    emit_instr(&ctx, imm_bits | (5 << 15) | (0b101 << 12) | (6 << 7) | 0b0000011);  // lhu t1, offset(t0)
                } else {
                    uint32_t abs_off = (offset < 0) ? -offset : offset;
                    emit_lui_phys(&ctx, 28, (abs_off + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, (int16_t)(abs_off & 0xFFF));
                    if (offset < 0) {
                        emit_sub_phys(&ctx, 28, 0, 28);
                    }
                    emit_add_phys(&ctx, 28, 5, 28);  // t3 = t0 + offset
                    emit_instr(&ctx, (0 << 20) | (28 << 15) | (0b101 << 12) | (6 << 7) | 0b0000011);  // lhu t1, 0(t3)
                }
                
                // Сохраняем результат (zero-extended halfword -> U32)
                emit_sw_phys(&ctx, 6, rd * 8, 18);
                
                // Zero extend to 64-bit
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);  // x0 = 0
                
                break;
            }
            
            case 0x89: { // LOAD.BOOL Rd(u8), Ra(u8), offset(i16) - Load boolean (byte with zero-extension)
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // Загружаем адрес из v_regs[ra]
                emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (address)
                
                // Загружаем байт с нулевым расширением: LBU
                if (offset >= -2048 && offset < 2048) {
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
                    emit_instr(&ctx, imm_bits | (5 << 15) | (0b100 << 12) | (6 << 7) | 0b0000011);  // lbu t1, offset(t0)
                } else {
                    uint32_t abs_off = (offset < 0) ? -offset : offset;
                    emit_lui_phys(&ctx, 28, (abs_off + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, (int16_t)(abs_off & 0xFFF));
                    if (offset < 0) {
                        emit_sub_phys(&ctx, 28, 0, 28);
                    }
                    emit_add_phys(&ctx, 28, 5, 28);
                    emit_instr(&ctx, (0 << 20) | (28 << 15) | (0b100 << 12) | (6 << 7) | 0b0000011);
                }
                
                // Normalize to boolean (0 or 1): SNEZ t1, t1
                emit_instr(&ctx, (0 << 25) | (6 << 20) | (0 << 15) | (0b011 << 12) | (6 << 7) | 0b0110011);
                
                // Сохраняем результат
                emit_sw_phys(&ctx, 6, rd * 8, 18);
                
                // Zero extend to 64-bit
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x70: { // STORE.I8 Rs(u8), Ra(u8), offset(i16)
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // NO_SPILL fast-path: get address and value from physical registers if in range
                uint8_t addr_reg = 5;  // default: use t0
                uint8_t val_reg = 6;   // default: use t1
                
                if (no_spill_fastpath && i32_only) {
                    uint8_t pa = FP_MAP_VREG(ra);
                    uint8_t ps = FP_MAP_VREG(rs);
                    if (pa != 0) {
                        addr_reg = pa;
                    } else {
                        emit_lw_phys(&ctx, 5, ra * 8, 18);
                    }
                    if (ps != 0) {
                        val_reg = ps;
                    } else {
                        emit_lw_phys(&ctx, 6, rs * 8, 18);
                    }
                } else {
                    emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (base address)
                    emit_lw_phys(&ctx, 6, rs * 8, 18);  // t1 = v_regs[rs] (value)
                }
                
                // Сохраняем байт (SB - Store Byte)
                if (offset >= -2048 && offset < 2048) {
                    // SB val_reg, offset(addr_reg)
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF);
                    uint32_t imm_11_5 = (imm_bits >> 5) << 25;
                    uint32_t imm_4_0 = (imm_bits & 0x1F) << 7;
                    emit_instr(&ctx, imm_11_5 | (val_reg << 20) | (addr_reg << 15) | (0b000 << 12) | imm_4_0 | 0b0100011);
                } else {
                    // Для больших offset
                    emit_lui_phys(&ctx, 28, (offset + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, offset & 0xFFF);
                    emit_add_phys(&ctx, 28, addr_reg, 28);
                    emit_instr(&ctx, (val_reg << 20) | (28 << 15) | (0b000 << 12) | 0b0100011);
                }
                
                break;
            }
            
            case 0x71: { // STORE.U8 Rs(u8), Ra(u8), offset(i16)
                // U8 and I8 are identical at the byte level - same implementation as 0x70
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (base address)
                emit_lw_phys(&ctx, 6, rs * 8, 18);  // t1 = v_regs[rs] (value)
                
                // SB - Store Byte (unsigned same as signed at byte level)
                if (offset >= -2048 && offset < 2048) {
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF);
                    uint32_t imm_11_5 = (imm_bits >> 5) << 25;
                    uint32_t imm_4_0 = (imm_bits & 0x1F) << 7;
                    emit_instr(&ctx, imm_11_5 | (6 << 20) | (5 << 15) | (0b000 << 12) | imm_4_0 | 0b0100011);
                } else {
                    emit_lui_phys(&ctx, 28, (offset + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, offset & 0xFFF);
                    emit_add_phys(&ctx, 28, 5, 28);
                    emit_instr(&ctx, (6 << 20) | (28 << 15) | (0b000 << 12) | 0b0100011);
                }
                
                break;
            }
            
            case 0x72: // STORE.I16 Rs(u8), Ra(u8), offset(i16)
            case 0x73: { // STORE.U16 Rs(u8), Ra(u8), offset(i16)
                // I16 and U16 are identical at the halfword level
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                // NO_SPILL fast-path: get address and value from physical registers if in range
                uint8_t addr_reg = 5;  // default: use t0
                uint8_t val_reg = 6;   // default: use t1
                
                if (no_spill_fastpath && i32_only) {
                    uint8_t pa = FP_MAP_VREG(ra);
                    uint8_t ps = FP_MAP_VREG(rs);
                    if (pa != 0) {
                        addr_reg = pa;
                    } else {
                        emit_lw_phys(&ctx, 5, ra * 8, 18);
                    }
                    if (ps != 0) {
                        val_reg = ps;
                    } else {
                        emit_lw_phys(&ctx, 6, rs * 8, 18);
                    }
                } else {
                    emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (base address)
                    emit_lw_phys(&ctx, 6, rs * 8, 18);  // t1 = v_regs[rs] (value)
                }
                
                // SH - Store Halfword (16-bit, funct3=0b001)
                if (offset >= -2048 && offset < 2048) {
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF);
                    uint32_t imm_11_5 = (imm_bits >> 5) << 25;
                    uint32_t imm_4_0 = (imm_bits & 0x1F) << 7;
                    emit_instr(&ctx, imm_11_5 | (val_reg << 20) | (addr_reg << 15) | (0b001 << 12) | imm_4_0 | 0b0100011);
                } else {
                    emit_lui_phys(&ctx, 28, (offset + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, offset & 0xFFF);
                    emit_add_phys(&ctx, 28, addr_reg, 28);
                    emit_instr(&ctx, (val_reg << 20) | (28 << 15) | (0b001 << 12) | 0b0100011);
                }
                
                break;
            }
            
            case 0x7B: { // STORE.BOOL Rs(u8), Ra(u8), offset(i16)
                // BOOL stored as byte (0 or 1)
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t offset;
                memcpy(&offset, pc, sizeof(offset)); pc += sizeof(offset);
                
                emit_lw_phys(&ctx, 5, ra * 8, 18);  // t0 = v_regs[ra] (base address)
                emit_lw_phys(&ctx, 6, rs * 8, 18);  // t1 = v_regs[rs] (value)
                
                // Convert to boolean: t1 = (t1 != 0) ? 1 : 0
                // SNEZ rd, rs is pseudo-instruction for SLTU rd, x0, rs
                emit_instr(&ctx, (0 << 25) | (6 << 20) | (0 << 15) | (0b011 << 12) | (6 << 7) | 0b0110011);
                
                // SB - Store Byte
                if (offset >= -2048 && offset < 2048) {
                    uint32_t imm_bits = ((uint32_t)offset & 0xFFF);
                    uint32_t imm_11_5 = (imm_bits >> 5) << 25;
                    uint32_t imm_4_0 = (imm_bits & 0x1F) << 7;
                    emit_instr(&ctx, imm_11_5 | (6 << 20) | (5 << 15) | (0b000 << 12) | imm_4_0 | 0b0100011);
                } else {
                    emit_lui_phys(&ctx, 28, (offset + 0x800) & 0xFFFFF000);
                    emit_addi_phys(&ctx, 28, 28, offset & 0xFFF);
                    emit_add_phys(&ctx, 28, 5, 28);
                    emit_instr(&ctx, (6 << 20) | (28 << 15) | (0b000 << 12) | 0b0100011);
                }
                
                break;
            }
            
            case 0x55: { // REMS.I64.IMM8 Rd(u8), R1(u8), imm8(i8) - Signed remainder
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm = (int8_t)*pc++;
                
                // Проверка деления на 0
                if (imm == 0) {
                    printf("[JIT ERROR] REMS.I64.IMM8: Division by zero at compile time\n");
                    *out_code = NULL;
                    *out_size = 0;
                    free(block_map);
                    return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
                }
                
                // Для остатка нет простых оптимизаций со сдвигами, используем helper
                // a0:a1 = dividend
                emit_lw_phys(&ctx, 10, r1 * 8, 18);
                emit_lw_phys(&ctx, 11, r1 * 8 + 4, 18);
                
                // a2:a3 = divisor (sign-extended imm8)
                emit_addi_phys(&ctx, 12, 0, (int16_t)imm);
                if (imm < 0) {
                    emit_addi_phys(&ctx, 13, 0, -1);  // 0xFFFFFFFF
                } else {
                    emit_addi_phys(&ctx, 13, 0, 0);
                }
                
                // Вызываем helper
                emit_call_helper(&ctx, (uintptr_t)&jit_rems_i64);
                
                // Результат в a0:a1
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0xFC: { // PREFIX: Extended Ops
                // Читаем второй байт - реальный опкод
                uint8_t ext_opcode = *pc++;
                
                switch (ext_opcode) {
                    case 0x00: { // MEMORY.INIT data_seg_idx(u32), Rd(u8), Rs(u8), Rn(u8)
                        uint32_t data_seg_idx;
                        memcpy(&data_seg_idx, pc, sizeof(data_seg_idx)); pc += sizeof(data_seg_idx);
                        uint8_t rd = *pc++;  // destination address
                        uint8_t rs = *pc++;  // source offset in data segment
                        uint8_t rn = *pc++;  // count bytes
                        
                        // memory.init - copy from data segment to memory
                        // a0 = instance
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = data_seg_idx
                        if (data_seg_idx < 2048) {
                            emit_addi_phys(&ctx, 11, 0, data_seg_idx);
                        } else {
                            uint32_t hi = ((data_seg_idx + 0x800) & 0xFFFFF000);
                            int16_t lo = (int16_t)(data_seg_idx - hi);
                            emit_lui_phys(&ctx, 11, hi);
                            if (lo != 0) emit_addi_phys(&ctx, 11, 11, lo);
                        }
                        
                        // a2 = dst_addr from v_regs[rd]
                        emit_lw_phys(&ctx, 12, rd * 8, 18);
                        
                        // a3 = src_offset from v_regs[rs]
                        emit_lw_phys(&ctx, 13, rs * 8, 18);
                        
                        // a4 = count from v_regs[rn]
                        emit_lw_phys(&ctx, 14, rn * 8, 18);
                        
                        // Call helper
                        emit_call_helper(&ctx, (uintptr_t)&jit_helper_memory_init);
                        
                        // Check result (a0), if non-zero = error, could handle here
                        // For now, assume success
                        
                        break;
                    }
                    
                    case 0x01: { // DATA.DROP data_seg_idx(u32)
                        uint32_t data_seg_idx;
                        memcpy(&data_seg_idx, pc, sizeof(data_seg_idx)); pc += sizeof(data_seg_idx);
                        
                        // a0 = instance
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = data_seg_idx
                        if (data_seg_idx < 2048) {
                            emit_addi_phys(&ctx, 11, 0, data_seg_idx);
                        } else {
                            uint32_t hi = ((data_seg_idx + 0x800) & 0xFFFFF000);
                            int16_t lo = (int16_t)(data_seg_idx - hi);
                            emit_lui_phys(&ctx, 11, hi);
                            if (lo != 0) emit_addi_phys(&ctx, 11, 11, lo);
                        }
                        
                        // Call helper
                        emit_call_helper(&ctx, (uintptr_t)&jit_helper_data_drop);
                        
                        break;
                    }
                    
                    case 0x05: { // ELEM.DROP elem_seg_idx(u32)
                        // В интерпретаторе это логически "удаляет" сегмент элементов.
                        // Для текущей реализации (без строгого контроля жизненного цикла сегментов)
                        // делаем no-op, но корректно считываем операнд.
                        uint32_t elem_seg_idx;
                        memcpy(&elem_seg_idx, pc, sizeof(elem_seg_idx)); pc += sizeof(elem_seg_idx);
                        (void)elem_seg_idx;
                        break;
                    }
                    
                    case 0x04: { // TABLE.INIT table_idx(u8), elem_seg_idx(u32), Rd(u8), Rs(u8), Rn(u8)
                        uint8_t table_idx = *pc++;
                        uint32_t elem_seg_idx;
                        memcpy(&elem_seg_idx, pc, sizeof(elem_seg_idx)); pc += sizeof(elem_seg_idx);
                        uint8_t rd = *pc++;  // destination index
                        uint8_t rs = *pc++;  // source offset
                        uint8_t rn = *pc++;  // count
                        
                        // table.init - копирование элементов из пассивного сегмента в таблицу
                        // a0 = instance
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = table_idx
                        emit_addi_phys(&ctx, 11, 0, table_idx);
                        
                        // a2 = elem_seg_idx
                        if (elem_seg_idx < 2048) {
                            emit_addi_phys(&ctx, 12, 0, elem_seg_idx);
                        } else {
                            uint32_t hi = ((elem_seg_idx + 0x800) & 0xFFFFF000);
                            int16_t lo = (int16_t)(elem_seg_idx - hi);
                            emit_lui_phys(&ctx, 12, hi);
                            if (lo != 0) emit_addi_phys(&ctx, 12, 12, lo);
                        }
                        
                        // a3 = dst_index из v_regs[rd]
                        emit_lw_phys(&ctx, 13, rd * 8, 18);
                        
                        // a4 = src_offset из v_regs[rs]
                        emit_lw_phys(&ctx, 14, rs * 8, 18);
                        
                        // a5 = count из v_regs[rn]
                        emit_lw_phys(&ctx, 15, rn * 8, 18);
                        
                        // Вызываем helper
                        emit_call_helper(&ctx, (uintptr_t)&jit_helper_table_init);
                        
                        break;
                    }
                    
                    case 0x03: { // MEMORY.FILL Rd(u8), Rval(u8), Rn(u8)
                        uint8_t rd = *pc++;   // destination address
                        uint8_t rval = *pc++; // fill value (byte)
                        uint8_t rn = *pc++;   // size in bytes
                        
                        // memset(dst, val, size)
                        // a0 = dst из v_regs[rd]
                        emit_lw_phys(&ctx, 10, rd * 8, 18);
                        
                        // a1 = val из v_regs[rval] (только младший байт)
                        emit_lw_phys(&ctx, 11, rval * 8, 18);
                        
                        // a2 = size из v_regs[rn]
                        emit_lw_phys(&ctx, 12, rn * 8, 18);
                        
                        // Вызываем memset
                        emit_call_helper(&ctx, (uintptr_t)&memset);
                        
                        break;
                    }
                    
                    case 0x02: { // MEMORY.COPY Rd(u8), Rs(u8), Rn(u8)
                        uint8_t rd = *pc++;  // destination address
                        uint8_t rs = *pc++;  // source address
                        uint8_t rn = *pc++;  // size in bytes
                        
                        // memcpy(dst, src, size)
                        // a0 = dst из v_regs[rd]
                        emit_lw_phys(&ctx, 10, rd * 8, 18);
                        
                        // a1 = src из v_regs[rs]
                        emit_lw_phys(&ctx, 11, rs * 8, 18);
                        
                        // a2 = size из v_regs[rn]
                        emit_lw_phys(&ctx, 12, rn * 8, 18);
                        
                        // Вызываем memcpy
                        emit_call_helper(&ctx, (uintptr_t)&memcpy);
                        
                        break;
                    }
                    
                    case 0x06: { // HEAP_REALLOC Rd(u8), Rptr(u8), Rsize(u8)
                        uint8_t rd = *pc++;
                        uint8_t rptr = *pc++;
                        uint8_t rsize = *pc++;
                        
                        // a0 = instance (s1 / x9)
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = old_ptr from v_regs[rptr]
                        emit_lw_phys(&ctx, 11, rptr * 8, 18);
                        
                        // a2 = new_size from v_regs[rsize]
                        emit_lw_phys(&ctx, 12, rsize * 8, 18);
                        
                        emit_call_helper(&ctx, (uintptr_t)&espb_heap_realloc);
                        
                        // Store result pointer
                        emit_sw_phys(&ctx, 10, rd * 8, 18);
                        emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                        
                        break;
                    }
                    
                    case 0x09: { // HEAP_CALLOC Rd(u8), Rcount(u8), Rsize(u8)
                        uint8_t rd = *pc++;
                        uint8_t rcount = *pc++;
                        uint8_t rsize = *pc++;

                        // The shared helper mirrors interpreter overflow and OOM semantics.
                        // It also avoids keeping temporary registers live across CALL.
                        emit_addi_phys(&ctx, 10, 9, 0); // a0 = instance
                        emit_lw_phys(&ctx, 11, rcount * 8, 18); // a1 = count
                        emit_lw_phys(&ctx, 12, rsize * 8, 18); // a2 = element size
                        emit_call_helper(&ctx, (uintptr_t)&espb_jit_heap_calloc);

                        emit_sw_phys(&ctx, 10, rd * 8, 18);
                        emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                        break;
                    }

                    case 0x16: { // TABLE.COPY tableD(u8), tableS(u8), Rd(u8), Rs(u8), Rn(u8)
                        uint8_t dst_table_idx = *pc++;
                        uint8_t src_table_idx = *pc++;
                        uint8_t rd = *pc++;  // destination offset reg
                        uint8_t rs = *pc++;  // source offset reg
                        uint8_t rn = *pc++;  // count reg
                        
                        // a0 = instance
                        emit_addi_phys(&ctx, 10, 9, 0);
                        // a1 = dst_table_idx
                        emit_addi_phys(&ctx, 11, 0, dst_table_idx);
                        // a2 = src_table_idx
                        emit_addi_phys(&ctx, 12, 0, src_table_idx);
                        // a3 = dst_offset
                        emit_lw_phys(&ctx, 13, rd * 8, 18);
                        // a4 = src_offset
                        emit_lw_phys(&ctx, 14, rs * 8, 18);
                        // a5 = count
                        emit_lw_phys(&ctx, 15, rn * 8, 18);
                        
                        emit_call_helper(&ctx, (uintptr_t)&jit_helper_table_copy);
                        break;
                    }
                    
                    case 0x17: { // TABLE.FILL table_idx(u8), Rd(u8), Rval(u8), Rn(u8)
                        uint8_t table_idx = *pc++;
                        uint8_t rd = *pc++;    // start index
                        uint8_t rval = *pc++;  // fill value
                        uint8_t rn = *pc++;    // count
                        
                        // table.fill - заполнить диапазон таблицы одним значением
                        // a0 = instance
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = table_idx
                        emit_addi_phys(&ctx, 11, 0, table_idx);
                        
                        // a2 = start_index из v_regs[rd]
                        emit_lw_phys(&ctx, 12, rd * 8, 18);
                        
                        // a3 = fill_value из v_regs[rval]
                        emit_lw_phys(&ctx, 13, rval * 8, 18);
                        
                        // a4 = count из v_regs[rn]
                        emit_lw_phys(&ctx, 14, rn * 8, 18);
                        
                        // Вызываем helper
                        emit_call_helper(&ctx, (uintptr_t)&jit_helper_table_fill);
                        
                        break;
                    }
                    
                    case 0x08: { // TABLE.SIZE Rd(u8), table_idx(u8)
                        uint8_t rd = *pc++;
                        uint8_t table_idx = *pc++;
                        
                        (void)table_idx; // В текущей реализации используется одна таблица
                        
                        // Rd = instance->table_size
                        // Находим offset поля table_size в EspbInstance (нужно определить через sizeof)
                        // Предположим table_size находится по offset (будет уточнено)
                        // Загружаем напрямую из instance->table_size
                        
                        // Для простоты используем helper
                        emit_addi_phys(&ctx, 10, 9, 0);  // a0 = instance
                        emit_call_helper(&ctx, (uintptr_t)&jit_helper_table_size);
                        
                        // Результат в a0
                        emit_sw_phys(&ctx, 10, rd * 8, 18);
                        emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                        
                        break;
                    }
                    
                    case 0x07: { // HEAP_FREE Rp(u8)
                        uint8_t rp = *pc++;
                        
                        // espb_heap_free(instance, ptr)
                        // a0 = instance (s1/x9)
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = ptr из v_regs[rp]
                        emit_lw_phys(&ctx, 11, rp * 8, 18);
                        
                        // Вызываем espb_heap_free(instance, ptr)
                        emit_call_helper(&ctx, (uintptr_t)&espb_heap_free);
                        
                        break;
                    }
                    
                    case 0x18: { // TABLE.GET Rd(u8), table_idx(u8), Rs(u8)
                        uint8_t rd = *pc++;
                        uint8_t table_idx = *pc++;
                        uint8_t rs = *pc++;
                        
                        // Rd = table[Rs]
                        // a0 = instance
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = table_idx
                        emit_addi_phys(&ctx, 11, 0, table_idx);
                        
                        // a2 = index из v_regs[rs]
                        emit_lw_phys(&ctx, 12, rs * 8, 18);
                        
                        // Вызываем helper
                        emit_call_helper(&ctx, (uintptr_t)&jit_helper_table_get);
                        
                        // Результат (void*) в a0, сохраняем как I32 в v_regs[rd]
                        emit_sw_phys(&ctx, 10, rd * 8, 18);
                        emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                        
                        break;
                    }
                    
                    case 0x19: { // TABLE.SET table_idx(u8), Rd(u8), Rval(u8)
                        uint8_t table_idx = *pc++;
                        uint8_t rd = *pc++;   // index в таблицу
                        uint8_t rval = *pc++; // значение для записи
                        
                        // table[Rd] = Rval
                        // a0 = instance
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = table_idx
                        emit_addi_phys(&ctx, 11, 0, table_idx);
                        
                        // a2 = index из v_regs[rd]
                        emit_lw_phys(&ctx, 12, rd * 8, 18);
                        
                        // a3 = value из v_regs[rval]
                        emit_lw_phys(&ctx, 13, rval * 8, 18);
                        
                        // Вызываем helper функцию для установки элемента в таблицу
                        // Нужна helper функция: espb_table_set(instance, table_idx, index, value)
                        emit_call_helper(&ctx, (uintptr_t)&jit_helper_table_set);
                        
                        break;
                    }
                    
                    case 0x0B: { // HEAP_MALLOC Rd(u8), Rs(u8)
                        uint8_t rd = *pc++;
                        uint8_t rs = *pc++;
                        
                        // Rd(PTR) = espb_heap_malloc(instance, Rs(I32))
                        // a0 = instance (s1/x9)
                        emit_addi_phys(&ctx, 10, 9, 0);
                        
                        // a1 = size из v_regs[rs]
                        emit_lw_phys(&ctx, 11, rs * 8, 18);
                        
                        // Вызываем espb_heap_malloc(instance, size)
                        emit_call_helper(&ctx, (uintptr_t)&espb_heap_malloc);
                        
                        // Результат (указатель) в a0, сохраняем в v_regs[rd]
                        emit_sw_phys(&ctx, 10, rd * 8, 18);
                        emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);  // high = 0
                        
                        break;
                    }
                    
                    default:
                        printf("[JIT] Extended opcode 0xFC 0x%02X not yet implemented\n", ext_opcode);
                        *out_code = NULL;
                        *out_size = 0;
                        free(block_map);
                        return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
                }
                
                break;
            }
            
            case 0x12: { // MOV.32 Rd, Rs
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // NO_SPILL fast-path: use physical register move if both in range
                if (no_spill_fastpath && i32_only) {
                    uint8_t pd = FP_MAP_VREG(rd);
                    uint8_t ps = FP_MAP_VREG(rs);
                    
                    if (pd != 0) {
                        // Destination is in physical register range
                        if (ps != 0) {
                            // Both in range - direct register-to-register move
                            emit_addi_phys(&ctx, pd, ps, 0);  // mv pd, ps
                        } else {
                            // Source out of range - load from memory to physical register
                            emit_lw_phys(&ctx, pd, rs * 8, 18);
                        }
                        break;
                    }
                    // rd out of range - fall through to memory path
                }

                // IMPORTANT: interpreter MOV copies the whole Value (8 bytes).
                // LLVM/translator may emit MOV.32 even when register holds I64/U64/F64.
                // So we copy full 8 bytes to avoid losing high word.

                emit_lw_phys(&ctx, 5, rs * 8, 18);
                emit_sw_phys(&ctx, 5, rd * 8, 18);

                emit_lw_phys(&ctx, 5, rs * 8 + 4, 18);
                emit_sw_phys(&ctx, 5, rd * 8 + 4, 18);

                break;
            }
            
            case 0x13: { // MOV.64 Rd, Rs (64-bit move для I64, U64, F64)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                if (no_spill_fastpath) {
                    emit_addi_phys(&ctx, FP_I64_LO(rd), FP_I64_LO(rs), 0);
                    emit_addi_phys(&ctx, FP_I64_HI(rd), FP_I64_HI(rs), 0);
                    break;
                }
                // Загружаем оба 32-bit слова (Value это 64-bit union)
                // lw t0, rs*8(s2)     -- младшие 32 бита
                emit_lw_phys(&ctx, 5, rs * 8, 18);
                // lw t1, rs*8+4(s2)   -- старшие 32 бита
                emit_lw_phys(&ctx, 6, rs * 8 + 4, 18);
                
                // Сохраняем в v_regs[rd]
                // sw t0, rd*8(s2)
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                // sw t1, rd*8+4(s2)
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x16: { // LDC.I16.IMM Rd, imm16
                uint8_t rd = *pc++;
                int16_t imm;
                memcpy(&imm, pc, sizeof(imm)); pc += sizeof(imm);
                
                // Загружаем константу в t0
                emit_addi_phys(&ctx, 5, 0, imm);
                
                // Сохраняем в v_regs[rd]
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                
                break;
            }
            
            case 0x18: { // LDC.I32.IMM Rd, imm32
                if (no_spill_fastpath) {
                    uint8_t rd = *pc++;
                    int32_t imm;
                    memcpy(&imm, pc, sizeof(imm)); pc += sizeof(imm);
                    
                    uint8_t phys = FP_MAP_VREG(rd);
                    if (phys != 0) {
                        // rd in NO_SPILL range - load to physical register
                        if (imm >= -2048 && imm < 2048) {
                            emit_addi_phys(&ctx, phys, 0, (int16_t)imm);
                        } else {
                            uint32_t hi = (((uint32_t)imm + 0x800) & 0xFFFFF000);
                            int16_t lo = (int16_t)(imm - (int32_t)hi);
                            emit_lui_phys(&ctx, phys, hi);
                            if (lo != 0) emit_addi_phys(&ctx, phys, phys, lo);
                        }
                        if (!i32_only && (no_spill_i32_high_clear_mask & (UINT64_C(1) << rd)))
                            emit_addi_phys(&ctx, FP_I64_HI(rd), 0, 0);
                        break;
                    }
                    // rd out of range - fall through to slow path (writes to memory)
                    pc -= 5; // rewind to re-read rd and imm
                }
                uint8_t rd = *pc++;
                int32_t imm;
                memcpy(&imm, pc, sizeof(imm)); pc += sizeof(imm);

                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, 0, 0);
                if (imm >= -2048 && imm < 2048) {
                    emit_addi_phys(&ctx, pd, 0, (int16_t)imm);
                } else {
                    uint32_t hi = (((uint32_t)imm + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(imm - (int32_t)hi);
                    emit_lui_phys(&ctx, pd, hi);
                    if (lo != 0) {
                        emit_addi_phys(&ctx, pd, pd, lo);
                    }
                }
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x19: { // LDC.I64.IMM Rd, imm64
                if (no_spill_fastpath) {
                    uint8_t rd = *pc++;
                    int64_t imm;
                    memcpy(&imm, pc, sizeof(imm));
                    pc += sizeof(imm);

                    const uint64_t bits = (uint64_t)imm;
                    const int32_t words[2] = {
                        (int32_t)(uint32_t)bits,
                        (int32_t)(uint32_t)(bits >> 32)
                    };
                    const uint8_t dests[2] = {
                        FP_I64_LO(rd), FP_I64_HI(rd)
                    };

                    for (uint8_t part = 0; part < 2; ++part) {
                        const int32_t value = words[part];
                        const uint8_t dst = dests[part];
                        if (value >= -2048 && value < 2048) {
                            emit_addi_phys(&ctx, dst, 0, (int16_t)value);
                        } else {
                            const uint32_t hi = (((uint32_t)value + 0x800u) & 0xFFFFF000u);
                            const int16_t lo = (int16_t)((int64_t)value - (int64_t)(int32_t)hi);
                            emit_lui_phys(&ctx, dst, hi);
                            if (lo != 0) emit_addi_phys(&ctx, dst, dst, lo);
                        }
                    }
                    break;
                }
                uint8_t rd = *pc++;
                int64_t imm;
                memcpy(&imm, pc, sizeof(imm)); pc += sizeof(imm);
                
                // Загружаем младшие 32 бита
                int32_t lo32 = (int32_t)(imm & 0xFFFFFFFF);
                if (lo32 >= -2048 && lo32 < 2048) {
                    emit_addi_phys(&ctx, 5, 0, (int16_t)lo32);
                } else {
                    uint32_t hi = (((uint32_t)lo32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(lo32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 5, hi);
                    if (lo != 0) {
                        emit_addi_phys(&ctx, 5, 5, lo);
                    }
                }
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                
                // Загружаем старшие 32 бита
                int32_t hi32 = (int32_t)(imm >> 32);
                if (hi32 >= -2048 && hi32 < 2048) {
                    emit_addi_phys(&ctx, 5, 0, (int16_t)hi32);
                } else {
                    uint32_t hi = (((uint32_t)hi32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(hi32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 5, hi);
                    if (lo != 0) {
                        emit_addi_phys(&ctx, 5, 5, lo);
                    }
                }
                emit_sw_phys(&ctx, 5, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x1A: { // LDC.F32.IMM Rd, imm32 (float)
                uint8_t rd = *pc++;
                float fimm;
                memcpy(&fimm, pc, sizeof(fimm)); pc += sizeof(fimm);
                
                // Интерпретируем float как int32 для загрузки
                int32_t imm;
                memcpy(&imm, &fimm, sizeof(imm));
                
                if (imm >= -2048 && imm < 2048) {
                    emit_addi_phys(&ctx, 5, 0, (int16_t)imm);
                } else {
                    uint32_t hi = (((uint32_t)imm + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(imm - (int32_t)hi);
                    emit_lui_phys(&ctx, 5, hi);
                    if (lo != 0) {
                        emit_addi_phys(&ctx, 5, 5, lo);
                    }
                }
                
                // Сохраняем в v_regs[rd]
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                
                break;
            }
            
            case 0x1B: { // LDC.F64.IMM Rd, imm64 (double)
                uint8_t rd = *pc++;
                double fimm64;
                memcpy(&fimm64, pc, sizeof(fimm64)); pc += sizeof(fimm64);
                
                // Интерпретируем double как int64 для загрузки
                int64_t imm64;
                memcpy(&imm64, &fimm64, sizeof(imm64));
                
                // Загружаем младшие 32 бита
                int32_t lo32 = (int32_t)(imm64 & 0xFFFFFFFF);
                if (lo32 >= -2048 && lo32 < 2048) {
                    emit_addi_phys(&ctx, 5, 0, (int16_t)lo32);
                } else {
                    uint32_t hi = (((uint32_t)lo32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(lo32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 5, hi);
                    if (lo != 0) {
                        emit_addi_phys(&ctx, 5, 5, lo);
                    }
                }
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                
                // Загружаем старшие 32 бита
                int32_t hi32 = (int32_t)(imm64 >> 32);
                if (hi32 >= -2048 && hi32 < 2048) {
                    emit_addi_phys(&ctx, 5, 0, (int16_t)hi32);
                } else {
                    uint32_t hi = (((uint32_t)hi32 + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(hi32 - (int32_t)hi);
                    emit_lui_phys(&ctx, 5, hi);
                    if (lo != 0) {
                        emit_addi_phys(&ctx, 5, 5, lo);
                    }
                }
                emit_sw_phys(&ctx, 5, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x1C: { // LDC.PTR.IMM Rd, ptr32
                uint8_t rd = *pc++;
                uint32_t ptr;
                memcpy(&ptr, pc, sizeof(ptr)); pc += sizeof(ptr);
                
                // Загружаем указатель как 32-bit значение
                uint32_t hi = ((ptr + 0x800) & 0xFFFFF000);
                int16_t lo = (int16_t)(ptr - hi);
                emit_lui_phys(&ctx, 5, hi);
                if (lo != 0) {
                    emit_addi_phys(&ctx, 5, 5, lo);
                }
                
                // Сохраняем в v_regs[rd]
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                
                break;
            }
            
            case 0x1D: { // LD_GLOBAL_ADDR Rd(u8), symbol_idx(u16)
                uint8_t rd = *pc++;
                uint16_t symbol_idx;
                memcpy(&symbol_idx, pc, sizeof(symbol_idx)); pc += sizeof(symbol_idx);

                // a0 = instance
                emit_addi_phys(&ctx, 10, 9, 0);
                // a1 = symbol_idx
                if (symbol_idx < 2048) {
                    emit_addi_phys(&ctx, 11, 0, (int16_t)symbol_idx);
                } else {
                    uint32_t hi = ((symbol_idx + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(symbol_idx - hi);
                    emit_lui_phys(&ctx, 11, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 11, 11, lo);
                }
                // a2 = v_regs
                emit_addi_phys(&ctx, 12, 18, 0);
                // a3 = num_virtual_regs
                if (num_virtual_regs < 2048) {
                    emit_addi_phys(&ctx, 13, 0, (int16_t)num_virtual_regs);
                } else {
                    uint32_t hi = ((num_virtual_regs + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_virtual_regs - hi);
                    emit_lui_phys(&ctx, 13, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 13, 13, lo);
                }
                // a4 = rd
                emit_addi_phys(&ctx, 14, 0, (int16_t)rd);

                emit_call_helper(&ctx, (uintptr_t)&espb_jit_ld_global_addr);
                break;
            }

            case 0x1E: { // LD_GLOBAL Rd(u8), global_idx(u16)
                uint8_t rd = *pc++;
                uint16_t global_idx;
                memcpy(&global_idx, pc, sizeof(global_idx)); pc += sizeof(global_idx);

                // a0 = instance
                emit_addi_phys(&ctx, 10, 9, 0);
                // a1 = global_idx
                if (global_idx < 2048) {
                    emit_addi_phys(&ctx, 11, 0, (int16_t)global_idx);
                } else {
                    uint32_t hi = ((global_idx + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(global_idx - hi);
                    emit_lui_phys(&ctx, 11, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 11, 11, lo);
                }
                // a2 = v_regs
                emit_addi_phys(&ctx, 12, 18, 0);
                // a3 = num_virtual_regs
                if (num_virtual_regs < 2048) {
                    emit_addi_phys(&ctx, 13, 0, (int16_t)num_virtual_regs);
                } else {
                    uint32_t hi = ((num_virtual_regs + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_virtual_regs - hi);
                    emit_lui_phys(&ctx, 13, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 13, 13, lo);
                }
                // a4 = rd
                emit_addi_phys(&ctx, 14, 0, (int16_t)rd);

                emit_call_helper(&ctx, (uintptr_t)&espb_jit_ld_global);
                break;
            }

            case 0x1F: { // ST_GLOBAL global_idx(u16), Rs(u8)
                uint16_t global_idx;
                memcpy(&global_idx, pc, sizeof(global_idx)); pc += sizeof(global_idx);
                uint8_t rs = *pc++;

                // a0 = instance
                emit_addi_phys(&ctx, 10, 9, 0);
                // a1 = global_idx
                if (global_idx < 2048) {
                    emit_addi_phys(&ctx, 11, 0, (int16_t)global_idx);
                } else {
                    uint32_t hi = ((global_idx + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(global_idx - hi);
                    emit_lui_phys(&ctx, 11, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 11, 11, lo);
                }
                // a2 = v_regs (const)
                emit_addi_phys(&ctx, 12, 18, 0);
                // a3 = num_virtual_regs
                if (num_virtual_regs < 2048) {
                    emit_addi_phys(&ctx, 13, 0, (int16_t)num_virtual_regs);
                } else {
                    uint32_t hi = ((num_virtual_regs + 0x800) & 0xFFFFF000);
                    int16_t lo = (int16_t)(num_virtual_regs - hi);
                    emit_lui_phys(&ctx, 13, hi);
                    if (lo != 0) emit_addi_phys(&ctx, 13, 13, lo);
                }
                // a4 = rs
                emit_addi_phys(&ctx, 14, 0, (int16_t)rs);

                emit_call_helper(&ctx, (uintptr_t)&espb_jit_st_global);
                break;
            }
            
            case 0x20: { // ADD.I32 Rd, Rs1, Rs2
                if (no_spill_fastpath) {
                    uint8_t rd = *pc++;
                    uint8_t rs1 = *pc++;
                    uint8_t rs2 = *pc++;
                    uint8_t pd = FP_MAP_VREG(rd);
                    uint8_t p1 = FP_MAP_VREG(rs1);
                    uint8_t p2 = FP_MAP_VREG(rs2);
                    
                    // All in range - pure register operation
                    if (pd != 0 && p1 != 0 && p2 != 0) {
                        emit_add_phys(&ctx, pd, p1, p2);
                        break;
                    }
                    
                    // Handle mixed cases: some in physical regs, some in memory
                    if (pd != 0) {
                        // Result goes to physical register
                        uint8_t src1_reg = p1;
                        uint8_t src2_reg = p2;
                        
                        // Load operands that are out of range from memory
                        if (p1 == 0) {
                            emit_lw_phys(&ctx, 5, rs1 * 8, 18);  // t0 = v_regs[rs1]
                            src1_reg = 5;
                        }
                        if (p2 == 0) {
                            emit_lw_phys(&ctx, 6, rs2 * 8, 18);  // t1 = v_regs[rs2]
                            src2_reg = 6;
                        }
                        
                        emit_add_phys(&ctx, pd, src1_reg, src2_reg);
                        break;
                    }
                    // rd out of range - fall through to slow path
                    pc -= 3; // Rewind pc to re-read operands
                }
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                // Сброс CMP трекера (любая не-CMP инструкция)
                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                emit_add_phys(&ctx, pd, p1, p2);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);

                break;
            }
            
            case 0x21: { // SUB.I32 Rd, Rs1, Rs2
                if (no_spill_fastpath) {
                    uint8_t rd = *pc++;
                    uint8_t rs1 = *pc++;
                    uint8_t rs2 = *pc++;
                    uint8_t pd = FP_MAP_VREG(rd);
                    uint8_t p1 = FP_MAP_VREG(rs1);
                    uint8_t p2 = FP_MAP_VREG(rs2);
                    // If any register is out of range (returns 0), fall back to slow path
                    if (pd != 0 && p1 != 0 && p2 != 0) {
                        emit_sub_phys(&ctx, pd, p1, p2);
                        if (no_spill_i32_high_clear_mask & (UINT64_C(1) << rd))
                            emit_addi_phys(&ctx, FP_I64_HI(rd), 0, 0); // clear paired high word when live
                        break;
                    }
                    // Fall through to slow path if registers out of range
                    pc -= 3; // Rewind pc to re-read operands
                }
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                emit_sub_phys(&ctx, pd, p1, p2);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);

                break;
            }
            
            case 0x22: { // MUL.I32 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t mul_instr = (0b0000001 << 25) | (p2 << 20) | (p1 << 15) | (0b000 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, mul_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x23: { // DIVS.I32 Rd, Rs1, Rs2 (signed division)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t div_instr = (0b0000001 << 25) | (p2 << 20) | (p1 << 15) | (0b100 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, div_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x24: { // REMS.I32 Rd, Rs1, Rs2 (signed remainder)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t rem_instr = (0b0000001 << 25) | (p2 << 20) | (p1 << 15) | (0b110 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, rem_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x26: { // DIVU.I32 Rd, Rs1, Rs2 (unsigned division)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t divu_instr = (0b0000001 << 25) | (p2 << 20) | (p1 << 15) | (0b101 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, divu_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x27: { // REMU.I32 Rd, Rs1, Rs2 (unsigned remainder)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t remu_instr = (0b0000001 << 25) | (p2 << 20) | (p1 << 15) | (0b111 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, remu_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            // I64 bitwise ops (v1.7 opcodes 0x38..0x3A) — inline, no helper
            case 0x38: { // AND.I64 Rd, R1, R2
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                ctx.last_cmp_result_reg = 0xFF;
                ph_flush(&ctx, &ph);

                // t0/t1 = r1(lo/hi), t2/t3 = r2(lo/hi)
                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 7, r2 * 8, 18);
                emit_lw_phys(&ctx, 28, r2 * 8 + 4, 18);

                // and
                emit_instr(&ctx, (0b0000000 << 25) | (7u << 20) | (5u << 15) | (0b111u << 12) | (5u << 7) | 0b0110011u);   // and x5,x5,x7
                emit_instr(&ctx, (0b0000000 << 25) | (28u << 20) | (6u << 15) | (0b111u << 12) | (6u << 7) | 0b0110011u); // and x6,x6,x28

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }
            case 0x39: { // OR.I64
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                ctx.last_cmp_result_reg = 0xFF;
                ph_flush(&ctx, &ph);

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 7, r2 * 8, 18);
                emit_lw_phys(&ctx, 28, r2 * 8 + 4, 18);

                emit_instr(&ctx, (0b0000000 << 25) | (7u << 20) | (5u << 15) | (0b110u << 12) | (5u << 7) | 0b0110011u);   // or x5,x5,x7
                emit_instr(&ctx, (0b0000000 << 25) | (28u << 20) | (6u << 15) | (0b110u << 12) | (6u << 7) | 0b0110011u); // or x6,x6,x28

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }
            case 0x3A: { // XOR.I64
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                ctx.last_cmp_result_reg = 0xFF;
                ph_flush(&ctx, &ph);

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 7, r2 * 8, 18);
                emit_lw_phys(&ctx, 28, r2 * 8 + 4, 18);

                emit_instr(&ctx, (0b0000000 << 25) | (7u << 20) | (5u << 15) | (0b100u << 12) | (5u << 7) | 0b0110011u);   // xor x5,x5,x7
                emit_instr(&ctx, (0b0000000 << 25) | (28u << 20) | (6u << 15) | (0b100u << 12) | (6u << 7) | 0b0110011u); // xor x6,x6,x28

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }
            case 0x3B: { // SHL.I64 Rd, R1, R2 (shamt = low32(R2)) — inline
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                ctx.last_cmp_result_reg = 0xFF;
                ph_flush(&ctx, &ph);

                // lo=x5 hi=x6 sh=x7
                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 7, r2 * 8, 18);
                // sh &= 63
                emit_instr(&ctx, (63u << 20) | (7u << 15) | (0b111u << 12) | (7u << 7) | 0b0010011u); // andi x7,x7,63

                // if sh == 0 -> end, if sh < 32 -> lt32, if sh==32 -> eq32, else gt32
                size_t br_zero = ctx.offset; emit_beq_phys(&ctx, 7, 0, 0);
                emit_addi_phys(&ctx, 28, 0, 32);
                size_t br_lt = ctx.offset; emit_bltu_phys(&ctx, 7, 28, 0);
                size_t br_eq = ctx.offset; emit_beq_phys(&ctx, 7, 28, 0);

                // gt32: s=sh-32; new_hi = lo << s; new_lo = 0
                emit_addi_phys(&ctx, 28, 7, -32);
                // sll hi, lo, s
                emit_instr(&ctx, (0b0000000u << 25) | (28u << 20) | (5u << 15) | (0b001u << 12) | (6u << 7) | 0b0110011u);
                emit_addi_phys(&ctx, 5, 0, 0);
                size_t jal_end0 = ctx.offset; emit_jal_phys(&ctx, 0, 0);

                // lt32:
                size_t off_lt = ctx.offset;
                {
                    // new_hi = (hi<<sh) | (lo>>(32-sh))
                    // new_lo = lo<<sh
                    // tmp = lo>>(32-sh)
                    emit_addi_phys(&ctx, 28, 0, 32);
                    emit_sub_phys(&ctx, 28, 28, 7); // x28 = 32 - sh
                    // tmp (x31) = lo >> x28
                    emit_instr(&ctx, (0b0000000u << 25) | (28u << 20) | (5u << 15) | (0b101u << 12) | (31u << 7) | 0b0110011u);
                    // hi = hi << sh
                    emit_instr(&ctx, (0b0000000u << 25) | (7u << 20) | (6u << 15) | (0b001u << 12) | (6u << 7) | 0b0110011u);
                    // hi |= tmp
                    emit_instr(&ctx, (0b0000000u << 25) | (31u << 20) | (6u << 15) | (0b110u << 12) | (6u << 7) | 0b0110011u);
                    // lo = lo << sh
                    emit_instr(&ctx, (0b0000000u << 25) | (7u << 20) | (5u << 15) | (0b001u << 12) | (5u << 7) | 0b0110011u);
                }
                size_t jal_end1 = ctx.offset; emit_jal_phys(&ctx, 0, 0);

                // eq32:
                size_t off_eq = ctx.offset;
                emit_addi_phys(&ctx, 6, 5, 0); // hi=lo
                emit_addi_phys(&ctx, 5, 0, 0); // lo=0

                size_t off_end = ctx.offset;

                // Patch local branches/jals
                {
                    int32_t d_zero = (int32_t)(off_end - br_zero);
                    uint32_t ins = encode_branch_instr(0b000, 7, 0, (int16_t)d_zero);
                    memcpy(ctx.buffer + br_zero, &ins, 4);

                    int32_t d_lt = (int32_t)(off_lt - br_lt);
                    ins = encode_branch_instr(0b110, 7, 28, (int16_t)d_lt);
                    memcpy(ctx.buffer + br_lt, &ins, 4);

                    int32_t d_eq = (int32_t)(off_eq - br_eq);
                    ins = encode_branch_instr(0b000, 7, 28, (int16_t)d_eq);
                    memcpy(ctx.buffer + br_eq, &ins, 4);

                    int32_t d_end0 = (int32_t)(off_end - jal_end0);
                    ins = encode_jal_instr(0, d_end0);
                    memcpy(ctx.buffer + jal_end0, &ins, 4);

                    int32_t d_end1 = (int32_t)(off_end - jal_end1);
                    ins = encode_jal_instr(0, d_end1);
                    memcpy(ctx.buffer + jal_end1, &ins, 4);
                }

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }

            case 0x3C: { // SHR.I64 arithmetic — inline
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                ctx.last_cmp_result_reg = 0xFF;
                ph_flush(&ctx, &ph);

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 7, r2 * 8, 18);
                emit_instr(&ctx, (63u << 20) | (7u << 15) | (0b111u << 12) | (7u << 7) | 0b0010011u); // andi sh

                size_t br_zero = ctx.offset; emit_beq_phys(&ctx, 7, 0, 0);
                emit_addi_phys(&ctx, 28, 0, 32);
                size_t br_lt = ctx.offset; emit_bltu_phys(&ctx, 7, 28, 0);
                size_t br_eq = ctx.offset; emit_beq_phys(&ctx, 7, 28, 0);

                // gt32: s=sh-32; lo = (int32)hi >> s; hi = sign(hi)
                emit_addi_phys(&ctx, 28, 7, -32);
                // lo = sra hi, s
                emit_instr(&ctx, (0b0100000u << 25) | (28u << 20) | (6u << 15) | (0b101u << 12) | (5u << 7) | 0b0110011u);
                // hi = srai hi,31
                emit_instr(&ctx, (0b0100000u << 25) | (31u << 20) | (6u << 15) | (0b101u << 12) | (6u << 7) | 0b0010011u);
                size_t jal_end0 = ctx.offset; emit_jal_phys(&ctx, 0, 0);

                // lt32:
                size_t off_lt = ctx.offset;
                {
                    // new_lo = (lo>>sh) | (hi<<(32-sh)); new_hi = (int32)hi >> sh
                    emit_addi_phys(&ctx, 28, 0, 32);
                    emit_sub_phys(&ctx, 28, 28, 7); // 32-sh
                    // tmp = hi << (32-sh) in x31
                    emit_instr(&ctx, (0b0000000u << 25) | (28u << 20) | (6u << 15) | (0b001u << 12) | (31u << 7) | 0b0110011u);
                    // lo = lo >> sh (logical)
                    emit_instr(&ctx, (0b0000000u << 25) | (7u << 20) | (5u << 15) | (0b101u << 12) | (5u << 7) | 0b0110011u);
                    // lo |= tmp
                    emit_instr(&ctx, (0b0000000u << 25) | (31u << 20) | (5u << 15) | (0b110u << 12) | (5u << 7) | 0b0110011u);
                    // hi = sra hi, sh
                    emit_instr(&ctx, (0b0100000u << 25) | (7u << 20) | (6u << 15) | (0b101u << 12) | (6u << 7) | 0b0110011u);
                }
                size_t jal_end1 = ctx.offset; emit_jal_phys(&ctx, 0, 0);

                // eq32:
                size_t off_eq = ctx.offset;
                // lo = hi
                emit_addi_phys(&ctx, 5, 6, 0);
                // hi = sign(hi)
                emit_instr(&ctx, (0b0100000u << 25) | (31u << 20) | (6u << 15) | (0b101u << 12) | (6u << 7) | 0b0010011u);

                size_t off_end = ctx.offset;

                // Patch branches/jals
                {
                    uint32_t ins;
                    int32_t d_zero = (int32_t)(off_end - br_zero);
                    ins = encode_branch_instr(0b000, 7, 0, (int16_t)d_zero);
                    memcpy(ctx.buffer + br_zero, &ins, 4);
                    int32_t d_lt = (int32_t)(off_lt - br_lt);
                    ins = encode_branch_instr(0b110, 7, 28, (int16_t)d_lt);
                    memcpy(ctx.buffer + br_lt, &ins, 4);
                    int32_t d_eq = (int32_t)(off_eq - br_eq);
                    ins = encode_branch_instr(0b000, 7, 28, (int16_t)d_eq);
                    memcpy(ctx.buffer + br_eq, &ins, 4);
                    int32_t d_end0 = (int32_t)(off_end - jal_end0);
                    ins = encode_jal_instr(0, d_end0);
                    memcpy(ctx.buffer + jal_end0, &ins, 4);
                    int32_t d_end1 = (int32_t)(off_end - jal_end1);
                    ins = encode_jal_instr(0, d_end1);
                    memcpy(ctx.buffer + jal_end1, &ins, 4);
                }

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }

            case 0x3D: { // USHR.I64 logical — inline
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                ctx.last_cmp_result_reg = 0xFF;
                ph_flush(&ctx, &ph);

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 7, r2 * 8, 18);
                emit_instr(&ctx, (63u << 20) | (7u << 15) | (0b111u << 12) | (7u << 7) | 0b0010011u);

                size_t br_zero = ctx.offset; emit_beq_phys(&ctx, 7, 0, 0);
                emit_addi_phys(&ctx, 28, 0, 32);
                size_t br_lt = ctx.offset; emit_bltu_phys(&ctx, 7, 28, 0);
                size_t br_eq = ctx.offset; emit_beq_phys(&ctx, 7, 28, 0);

                // gt32: s=sh-32; lo = hi >> s (logical); hi=0
                emit_addi_phys(&ctx, 28, 7, -32);
                emit_instr(&ctx, (0b0000000u << 25) | (28u << 20) | (6u << 15) | (0b101u << 12) | (5u << 7) | 0b0110011u); // srl lo,hi,s
                emit_addi_phys(&ctx, 6, 0, 0);
                size_t jal_end0 = ctx.offset; emit_jal_phys(&ctx, 0, 0);

                // lt32:
                size_t off_lt = ctx.offset;
                {
                    // new_lo = (lo>>sh) | (hi<<(32-sh)); new_hi = hi >> sh
                    emit_addi_phys(&ctx, 28, 0, 32);
                    emit_sub_phys(&ctx, 28, 28, 7);
                    // tmp = hi << (32-sh) in x31
                    emit_instr(&ctx, (0b0000000u << 25) | (28u << 20) | (6u << 15) | (0b001u << 12) | (31u << 7) | 0b0110011u);
                    // lo = lo >> sh
                    emit_instr(&ctx, (0b0000000u << 25) | (7u << 20) | (5u << 15) | (0b101u << 12) | (5u << 7) | 0b0110011u);
                    // lo |= tmp
                    emit_instr(&ctx, (0b0000000u << 25) | (31u << 20) | (5u << 15) | (0b110u << 12) | (5u << 7) | 0b0110011u);
                    // hi = hi >> sh
                    emit_instr(&ctx, (0b0000000u << 25) | (7u << 20) | (6u << 15) | (0b101u << 12) | (6u << 7) | 0b0110011u);
                }
                size_t jal_end1 = ctx.offset; emit_jal_phys(&ctx, 0, 0);

                // eq32:
                size_t off_eq = ctx.offset;
                emit_addi_phys(&ctx, 5, 6, 0);
                emit_addi_phys(&ctx, 6, 0, 0);

                size_t off_end = ctx.offset;

                // Patch
                {
                    uint32_t ins;
                    int32_t d_zero = (int32_t)(off_end - br_zero);
                    ins = encode_branch_instr(0b000, 7, 0, (int16_t)d_zero);
                    memcpy(ctx.buffer + br_zero, &ins, 4);
                    int32_t d_lt = (int32_t)(off_lt - br_lt);
                    ins = encode_branch_instr(0b110, 7, 28, (int16_t)d_lt);
                    memcpy(ctx.buffer + br_lt, &ins, 4);
                    int32_t d_eq = (int32_t)(off_eq - br_eq);
                    ins = encode_branch_instr(0b000, 7, 28, (int16_t)d_eq);
                    memcpy(ctx.buffer + br_eq, &ins, 4);
                    int32_t d_end0 = (int32_t)(off_end - jal_end0);
                    ins = encode_jal_instr(0, d_end0);
                    memcpy(ctx.buffer + jal_end0, &ins, 4);
                    int32_t d_end1 = (int32_t)(off_end - jal_end1);
                    ins = encode_jal_instr(0, d_end1);
                    memcpy(ctx.buffer + jal_end1, &ins, 4);
                }

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }
            case 0x3E: { // NOT.I64 Rd, R1 (inline)
                uint8_t rd = *pc++; uint8_t r1 = *pc++;
                ctx.last_cmp_result_reg = 0xFF;
                ph_flush(&ctx, &ph);

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);

                // xori lo, lo, -1 ; xori hi, hi, -1
                emit_instr(&ctx, ((uint32_t)0xFFFu << 20) | (5u << 15) | (0b100u << 12) | (5u << 7) | 0b0010011u);
                emit_instr(&ctx, ((uint32_t)0xFFFu << 20) | (6u << 15) | (0b100u << 12) | (6u << 7) | 0b0010011u);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }

            case 0x58: { // SHRU.I64.IMM8 Rd, R1, imm8 (Logical Shift Right) — inline
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t imm = *pc++;
                ctx.last_cmp_result_reg = 0xFF;
                ph_flush(&ctx, &ph);

                uint8_t sh = (uint8_t)(imm & 63u);

                // Load source (lo/hi)
                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r1 * 8 + 4, 18);

                if (sh == 0) {
                    // no-op
                } else if (sh < 32) {
                    // new_lo = (lo >> sh) | (hi << (32-sh)); new_hi = hi >> sh
                    uint8_t left = (uint8_t)(32u - sh);

                    // srli lo, lo, sh
                    emit_instr(&ctx, ((uint32_t)(sh & 0x1F) << 20) | (5u << 15) | (0b101u << 12) | (5u << 7) | 0b0010011u);
                    // slli t2, hi, left
                    emit_instr(&ctx, ((uint32_t)(left & 0x1F) << 20) | (6u << 15) | (0b001u << 12) | (7u << 7) | 0b0010011u);
                    // or lo, lo, t2
                    emit_instr(&ctx, (0b0000000u << 25) | (7u << 20) | (5u << 15) | (0b110u << 12) | (5u << 7) | 0b0110011u);
                    // srli hi, hi, sh
                    emit_instr(&ctx, ((uint32_t)(sh & 0x1F) << 20) | (6u << 15) | (0b101u << 12) | (6u << 7) | 0b0010011u);
                } else if (sh == 32) {
                    // new_lo = hi; new_hi = 0
                    emit_addi_phys(&ctx, 5, 6, 0);
                    emit_addi_phys(&ctx, 6, 0, 0);
                } else {
                    // sh in 33..63: new_lo = hi >> (sh-32); new_hi = 0
                    uint8_t s = (uint8_t)(sh - 32u);
                    // srli lo, hi, s
                    emit_instr(&ctx, ((uint32_t)(s & 0x1F) << 20) | (6u << 15) | (0b101u << 12) | (5u << 7) | 0b0010011u);
                    emit_addi_phys(&ctx, 6, 0, 0);
                }

                // Store result
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 6, rd * 8 + 4, 18);
                break;
            }
            
            case 0x30: { // ADD.I64 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;
                
                // Fast Path для I64: работаем с парами регистров, используем FP_I64_LO/HI макросы
                if (no_spill_fastpath && rd <= 7 && rs1 <= 7 && rs2 <= 7) {
                    uint8_t pd_lo = FP_I64_LO(rd);
                    uint8_t pd_hi = FP_I64_HI(rd);
                    uint8_t p1_lo = FP_I64_LO(rs1);
                    uint8_t p1_hi = FP_I64_HI(rs1);
                    uint8_t p2_lo = FP_I64_LO(rs2);
                    uint8_t p2_hi = FP_I64_HI(rs2);
                    
                    // Используем x29 как временный для carry
                    uint8_t tmp_carry = 29;
                    
                    // ADD.I64 с переносом
                    uint8_t carry_ref = p1_lo;
                    bool carry_precomputed = false;
                    if (rd == rs1 && rd == rs2) {
                        const uint32_t srli = (31u << 20) | ((uint32_t)p1_lo << 15) |
                                              (0b101u << 12) | ((uint32_t)tmp_carry << 7) | 0b0010011u;
                        emit_instr(&ctx, srli);
                        carry_precomputed = true;
                    } else if (rd == rs1) {
                        carry_ref = p2_lo;
                    } else if (rd == rs2) {
                        carry_ref = p1_lo;
                    }
                    emit_add_phys(&ctx, pd_lo, p1_lo, p2_lo);
                    if (!carry_precomputed) emit_sltu_phys(&ctx, tmp_carry, pd_lo, carry_ref);
                    emit_add_phys(&ctx, pd_hi, p1_hi, p2_hi);           // hi = p1_hi + p2_hi
                    emit_add_phys(&ctx, pd_hi, pd_hi, tmp_carry);       // hi = hi + carry
                    
                    break;
                }
                
                // Стандартный путь (fallback)

                ctx.last_cmp_result_reg = 0xFF;

                // i64 peephole: кэшируем rs1 в x5(lo)/x6(hi)
                if (!ph_has_i64(&ph, rs1)) {
                    ph_flush(&ctx, &ph);
                    emit_lw_phys(&ctx, 5, (int16_t)(rs1 * 8), 18);
                    emit_lw_phys(&ctx, 6, (int16_t)(rs1 * 8 + 4), 18);
                    ph_set_i64(&ph, rs1, false);
                } else if (ph.i64_dirty && rd != rs1) {
                    // Overwriting x5/x6 with rd != rs1: materialize dirty rs1 first.
                    ph_flush(&ctx, &ph);
                }

                // rs2 -> x7(lo)/x28(hi)
                if (rs2 == rs1) {
                    emit_addi_phys(&ctx, 7, 5, 0);
                    emit_addi_phys(&ctx, 28, 6, 0);
                } else {
                    emit_lw_phys(&ctx, 7, (int16_t)(rs2 * 8), 18);
                    emit_lw_phys(&ctx, 28, (int16_t)(rs2 * 8 + 4), 18);
                }

                // low: x5 = x5 + x7
                emit_add_phys(&ctx, 5, 5, 7);
                // carry: x29 = (x5 < x7)
                emit_instr(&ctx, (0b0000000 << 25) | (7 << 20) | (5 << 15) | (0b011 << 12) | (29 << 7) | 0b0110011);

                // high: x6 = x6 + x28 + carry
                emit_add_phys(&ctx, 6, 6, 28);
                emit_add_phys(&ctx, 6, 6, 29);

                // результат теперь в x5/x6 и кэшируется как rd
                ph_set_i64(&ph, rd, true);
                break;
            }

            case 0x31: { // SUB.I64 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                // i64 peephole: кэшируем rs1 в x5(lo)/x6(hi)
                if (!ph_has_i64(&ph, rs1)) {
                    ph_flush(&ctx, &ph);
                    emit_lw_phys(&ctx, 5, (int16_t)(rs1 * 8), 18);
                    emit_lw_phys(&ctx, 6, (int16_t)(rs1 * 8 + 4), 18);
                    ph_set_i64(&ph, rs1, false);
                } else if (ph.i64_dirty && rd != rs1) {
                    ph_flush(&ctx, &ph);
                }

                // rs2 -> x7(lo)/x28(hi)
                if (rs2 == rs1) {
                    emit_addi_phys(&ctx, 7, 5, 0);
                    emit_addi_phys(&ctx, 28, 6, 0);
                } else {
                    emit_lw_phys(&ctx, 7, (int16_t)(rs2 * 8), 18);
                    emit_lw_phys(&ctx, 28, (int16_t)(rs2 * 8 + 4), 18);
                }

                // low: x5 = x5 - x7
                // borrow: x29 = (x5 < x7) computed BEFORE sub? we can compute borrow from original low.
                // Use SLTU x29, x5, x7 before sub.
                emit_instr(&ctx, (0b0000000 << 25) | (7 << 20) | (5 << 15) | (0b011 << 12) | (29 << 7) | 0b0110011);
                emit_sub_phys(&ctx, 5, 5, 7);

                // high: x6 = x6 - x28 - borrow
                emit_sub_phys(&ctx, 6, 6, 28);
                emit_sub_phys(&ctx, 6, 6, 29);

                ph_set_i64(&ph, rd, true);
                break;
            }

            case 0x32: { // MUL.I64 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;
                emit_lw_phys(&ctx, 10, rs1 * 8, 18);
                emit_lw_phys(&ctx, 11, rs1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 12, rs2 * 8, 18);
                emit_lw_phys(&ctx, 13, rs2 * 8 + 4, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_mul64);
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                break;
            }

            case 0x33: { // DIVS.I64 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;
                emit_lw_phys(&ctx, 10, rs1 * 8, 18);
                emit_lw_phys(&ctx, 11, rs1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 12, rs2 * 8, 18);
                emit_lw_phys(&ctx, 13, rs2 * 8 + 4, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_divs64);
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                break;
            }

            case 0x34: { // REMS.I64 Rd, Rs1, Rs2 (signed remainder)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;
                emit_lw_phys(&ctx, 10, rs1 * 8, 18);
                emit_lw_phys(&ctx, 11, rs1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 12, rs2 * 8, 18);
                emit_lw_phys(&ctx, 13, rs2 * 8 + 4, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_rems64);
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                break;
            }

            case 0x36: { // DIVU.I64 Rd, Rs1, Rs2 (unsigned 64-bit division)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;
                
                // Load dividend (64-bit) into a0/a1
                emit_lw_phys(&ctx, 10, rs1 * 8, 18);     // a0 = low word
                emit_lw_phys(&ctx, 11, rs1 * 8 + 4, 18); // a1 = high word
                
                // Load divisor (64-bit) into a2/a3
                emit_lw_phys(&ctx, 12, rs2 * 8, 18);     // a2 = low word
                emit_lw_phys(&ctx, 13, rs2 * 8 + 4, 18); // a3 = high word
                
                // Call jit_helper_divu64 wrapper
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_divu64);
                
                // Result in a0/a1 -> store to v_regs[rd]
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                break;
            }
            
            case 0x37: { // REMU.I64 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;
                emit_lw_phys(&ctx, 10, rs1 * 8, 18);
                emit_lw_phys(&ctx, 11, rs1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 12, rs2 * 8, 18);
                emit_lw_phys(&ctx, 13, rs2 * 8 + 4, 18);
                emit_call_helper(&ctx, (uintptr_t)&jit_helper_remu64);
                emit_sw_phys(&ctx, 10, rd * 8, 18);
                emit_sw_phys(&ctx, 11, rd * 8 + 4, 18);
                break;
            }
            
            case 0x28: { // AND.I32 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t and_instr = (0b0000000 << 25) | (p2 << 20) | (p1 << 15) | (0b111 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, and_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x29: { // OR.I32 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t or_instr = (0b0000000 << 25) | (p2 << 20) | (p1 << 15) | (0b110 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, or_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x2A: { // XOR.I32 Rd, Rs1, Rs2
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t xor_instr = (0b0000000 << 25) | (p2 << 20) | (p1 << 15) | (0b100 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, xor_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x2B: { // SHL.I32 Rd, Rs1, Rs2 (shift left)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t sll_instr = (0b0000000 << 25) | (p2 << 20) | (p1 << 15) | (0b001 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, sll_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x2C: { // SHRS.I32 Rd, Rs1, Rs2 (shift right arithmetic)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t sra_instr = (0b0100000 << 25) | (p2 << 20) | (p1 << 15) | (0b101 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, sra_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x2D: { // SHRU.I32 Rd, Rs1, Rs2 (shift right logical)
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                uint8_t p1, p2;
                ph_load_binary_operands(&ctx, &ph, rs1, rs2, &p1, &p2);
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p1, p2);
                uint32_t srl_instr = (0b0000000 << 25) | (p2 << 20) | (p1 << 15) | (0b101 << 12) | (pd << 7) | 0b0110011;
                emit_instr(&ctx, srl_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }
            
            case 0x2E: { // NOT.I32 Rd, Rs (bitwise NOT)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t ps = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, ps, 0);

                uint32_t imm = 0xFFF; // -1 in 12-bit immediate
                emit_instr(&ctx, (imm << 20) | (ps << 15) | (0b100 << 12) | (pd << 7) | 0b0010011);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x40: { // ADD.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;
                if (no_spill_fastpath) {
                    const uint8_t src = FP_MAP_VREG(rs);
                    const uint8_t dst = FP_MAP_VREG(rd);
                    emit_addi_phys(&ctx, dst, src, imm);
                    if (no_spill_i32_high_clear_mask & (UINT64_C(1) << rd))
                        emit_addi_phys(&ctx, FP_I64_HI(rd), 0, 0);
                    ctx.last_cmp_result_reg = 0xFF;
                    ctx.last_cmp_in_t0 = false;
                    break;
                }
                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                emit_addi_phys(&ctx, pd, p, imm);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x41: { // SUB.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;

                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                emit_addi_phys(&ctx, pd, p, -imm);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x42: { // MUL.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;

                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                // Use x7 (t2), which is never in PeepholeRegCache.
                const uint8_t tmp = 7;
                emit_addi_phys(&ctx, tmp, 0, imm);
                emit_instr(&ctx, (0x01 << 25) | (tmp << 20) | (p << 15) | (0x0 << 12) | (pd << 7) | 0b0110011);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x43: { // DIVS.I32.IMM8 Rd, Rs, imm8 - Signed division
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;

                ctx.last_cmp_result_reg = 0xFF;

                if (imm == 0) {
                    uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, 0, 0);
                    emit_addi_phys(&ctx, pd, 0, 0);
                    ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                    break;
                }

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                const uint8_t tmp = 7;
                emit_addi_phys(&ctx, tmp, 0, imm);
                emit_instr(&ctx, (0x01 << 25) | (tmp << 20) | (p << 15) | (0x4 << 12) | (pd << 7) | 0b0110011);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x49: { // AND.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;

                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                uint32_t andi_instr = ((uint32_t)(imm & 0xFFF) << 20) | (p << 15) | (0b111 << 12) | (pd << 7) | 0b0010011;
                emit_instr(&ctx, andi_instr);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x4A: { // OR.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;

                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                // ori pd, p, imm (sign-extended imm12)
                uint32_t ori_instr = ((uint32_t)(imm & 0xFFF) << 20) | (p << 15) | (0b110 << 12) | (pd << 7) | 0b0010011;
                emit_instr(&ctx, ori_instr);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x4B: { // XOR.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;

                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                uint32_t xori_instr = ((uint32_t)(imm & 0xFFF) << 20) | (p << 15) | (0b100 << 12) | (pd << 7) | 0b0010011;
                emit_instr(&ctx, xori_instr);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x44: { // DIVU.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                uint8_t imm_u = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                if (imm_u == 0) {
                    uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, 0, 0);
                    emit_addi_phys(&ctx, pd, 0, 0);
                    ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                    break;
                }

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                const uint8_t tmp = 7;
                emit_addi_phys(&ctx, tmp, 0, (int16_t)imm_u);
                emit_instr(&ctx, (0x01 << 25) | (tmp << 20) | (p << 15) | (0x5 << 12) | (pd << 7) | 0b0110011);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x45: { // REMS.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                int8_t imm = (int8_t)*pc++;

                ctx.last_cmp_result_reg = 0xFF;

                if (imm == 0) {
                    uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, 0, 0);
                    emit_addi_phys(&ctx, pd, 0, 0);
                    ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                    break;
                }

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                const uint8_t tmp = 7;
                emit_addi_phys(&ctx, tmp, 0, imm);
                emit_instr(&ctx, (0x01 << 25) | (tmp << 20) | (p << 15) | (0x6 << 12) | (pd << 7) | 0b0110011);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x46: { // REMU.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                uint8_t imm_u = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                if (imm_u == 0) {
                    uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, 0, 0);
                    emit_addi_phys(&ctx, pd, 0, 0);
                    ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                    break;
                }

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                const uint8_t tmp = 7;
                emit_addi_phys(&ctx, tmp, 0, (int16_t)imm_u);
                emit_instr(&ctx, (0x01 << 25) | (tmp << 20) | (p << 15) | (0x7 << 12) | (pd << 7) | 0b0110011);

                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x47: { // SHRS.I32.IMM8 Rd, Rs, imm8
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                uint8_t imm = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                uint32_t srai_instr = ((0b0100000 << 25) | ((imm & 0x1F) << 20) | (p << 15) | (0b101 << 12) | (pd << 7) | 0b0010011);
                emit_instr(&ctx, srai_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            case 0x48: { // SHRU.I32.IMM8 Rd, Rs, imm8 (logical shift right)
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                uint8_t imm = *pc++;

                ctx.last_cmp_result_reg = 0xFF;

                int fr = ph_find(&ph, rs);
                uint8_t p = (fr != -1) ? (uint8_t)fr : ph_ensure_loaded(&ctx, &ph, rs, ph_pick_victim(&ph));
                uint8_t pd = ph_prepare_dest(&ctx, &ph, rd, p, 0);

                uint32_t srli_instr = ((imm & 0x1F) << 20) | (p << 15) | (0b101 << 12) | (pd << 7) | 0b0010011;
                emit_instr(&ctx, srli_instr);
                ph_finish_i32(&ctx, &ph, pd, rd, peephole_alu);
                break;
            }

            // 0x4A/0x4B now handled as I32 IMM8 (OR/XOR) earlier in this switch.
            
            case 0xC0: { // CMP.EQ.I32 Rd, R1, R2 (R1 == R2)
                if (no_spill_fastpath) {
                    uint8_t rd = *pc++;
                    uint8_t r1 = *pc++;
                    uint8_t r2 = *pc++;
                    const uint8_t pd = FP_MAP_VREG(rd);
                    const uint8_t p1 = FP_MAP_VREG(r1);
                    const uint8_t p2 = FP_MAP_VREG(r2);

                    const uint16_t cmp_offset = (uint16_t)((pc - bytecode_start) - 4);
                    bool fuse_cmp_branch = false;
                    for (uint16_t fi = 0; fi < no_spill_cmp_fuse_count; fi++) {
                        if (no_spill_cmp_fuse_offsets[fi] == cmp_offset) { fuse_cmp_branch = true; break; }
                    }
                    if (fuse_cmp_branch) {
                        ctx.last_cmp_result_reg = rd;
                        ctx.last_cmp_lhs_phys = p1;
                        ctx.last_cmp_rhs_phys = p2;
                        ctx.last_cmp_fused = true;
                    } else {
                        // Materialize EQ without a dedicated scratch register.
                        emit_sub_phys(&ctx, pd, p1, p2);
                        const uint32_t sltiu_instr =
                            (1u << 20) | ((uint32_t)pd << 15) | (0b011u << 12) |
                            ((uint32_t)pd << 7) | 0b0010011u;
                        emit_instr(&ctx, sltiu_instr);
                        if (no_spill_i32_high_clear_mask & (UINT64_C(1) << rd))
                            emit_addi_phys(&ctx, FP_I64_HI(rd), 0, 0);
                        ctx.last_cmp_result_reg = 0xFF;
                        ctx.last_cmp_in_t0 = false;
                        ctx.last_cmp_fused = false;
                    }
                    break;
                }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;
                
                // Загружаем операнды
                emit_lw_phys(&ctx, 5, r1 * 8, 18);  // t0 = v_regs[r1]
                emit_lw_phys(&ctx, 6, r2 * 8, 18);  // t1 = v_regs[r2]
                
                // sub t2, t0, t1
                emit_sub_phys(&ctx, 7, 5, 6);
                
                // sltiu t0, t2, 1  (t0 = (t2 == 0) ? 1 : 0)
                // Используем sltiu (set less than immediate unsigned)
                uint32_t instr = (1 << 20) | (7 << 15) | (0b011 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, instr);
                
                // Сохраняем результат
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18); // BOOL: clear high
                
                break;
            }
            
            case 0xC1: { // CMP.NE.I32 Rd, R1, R2 (R1 != R2)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;
                
                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r2 * 8, 18);
                
                // sub t2, t0, t1
                emit_sub_phys(&ctx, 7, 5, 6);
                
                // sltu t0, x0, t2  (t0 = (t2 != 0) ? 1 : 0)
                uint32_t instr = (7 << 20) | (0 << 15) | (0b011 << 12) | (5 << 7) | 0b0110011;
                emit_instr(&ctx, instr);
                
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18); // BOOL: clear high
                
                // CMP+BR_IF оптимизация
                ctx.last_cmp_result_reg = rd;
                ctx.last_cmp_in_t0 = true;
                
                break;
            }
            
            case 0xC2: { // CMP.LTS.I32 Rd, R1, R2 (signed R1 < R2)
                if (no_spill_fastpath) {
                    uint8_t rd = *pc++;
                    uint8_t r1 = *pc++;
                    uint8_t r2 = *pc++;
                    uint8_t pd = FP_MAP_VREG(rd);
                    uint8_t p1 = FP_MAP_VREG(r1);
                    uint8_t p2 = FP_MAP_VREG(r2);
                    // slt pd, p1, p2
                    uint32_t instr = (0b0000000 << 25) | (p2 << 20) | (p1 << 15) | (0b010 << 12) | (pd << 7) | 0b0110011;
                    emit_instr(&ctx, instr);
                    // BOOL: clear high word in memory (v_regs[rd]+4)
                    if (no_spill_i32_high_clear_mask & (UINT64_C(1) << rd))
                        emit_addi_phys(&ctx, FP_I64_HI(rd), 0, 0);
                    // CMP+BR_IF tracking: result in pd, not t0; clear only when live
                    ctx.last_cmp_result_reg = 0xFF;
                    ctx.last_cmp_in_t0 = false;
                    break;
                }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;
                
                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r2 * 8, 18);
                
                // slt t0, t0, t1  (signed less than)
                uint32_t instr = (0b0000000 << 25) | (6 << 20) | (5 << 15) | (0b010 << 12) | (5 << 7) | 0b0110011;
                emit_instr(&ctx, instr);
                
                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18); // BOOL: clear high
                
                // CMP+BR_IF оптимизация
                ctx.last_cmp_result_reg = rd;
                ctx.last_cmp_in_t0 = true;
                
                break;
            }
            
            case 0xC3: { // CMP.GT.I32S Rd, R1, R2  (i32 R1 > i32 R2)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                // R1 > R2  <==>  R2 < R1
                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r2 * 8, 18);

                // slt t0, t1, t0  (R2 < R1)
                uint32_t instr = (0b0000000u << 25) | (5u << 20) | (6u << 15) | (0b010u << 12) | (5u << 7) | 0b0110011u;
                emit_instr(&ctx, instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }

            case 0xC4: { // CMP.LE.I32S Rd, R1, R2  (i32 R1 <= i32 R2)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r2 * 8, 18);

                // R1 <= R2  <==>  !(R2 < R1)
                // slt t0, t1, t0 (R2 < R1)
                uint32_t slt_instr = (0b0000000u << 25) | (5u << 20) | (6u << 15) | (0b010u << 12) | (5u << 7) | 0b0110011u;
                emit_instr(&ctx, slt_instr);
                // xori t0, t0, 1
                uint32_t xori_instr = (1u << 20) | (5u << 15) | (0b100u << 12) | (5u << 7) | 0b0010011u;
                emit_instr(&ctx, xori_instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }

            case 0xC5: { // CMP.GE.I32S Rd, R1, R2  (i32 R1 >= i32 R2)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r2 * 8, 18);

                // R1 >= R2  <==>  !(R1 < R2)
                // slt t0, t0, t1 (R1 < R2)
                uint32_t slt_instr = (0b0000000u << 25) | (6u << 20) | (5u << 15) | (0b010u << 12) | (5u << 7) | 0b0110011u;
                emit_instr(&ctx, slt_instr);
                // xori t0, t0, 1
                uint32_t xori_instr = (1u << 20) | (5u << 15) | (0b100u << 12) | (5u << 7) | 0b0010011u;
                emit_instr(&ctx, xori_instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }

            case 0xC6: { // CMP.LT.I32U Rd, R1, R2  (u32 R1 < u32 R2)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r2 * 8, 18);

                // sltu t0, t0, t1
                uint32_t instr = (0b0000000u << 25) | (6u << 20) | (5u << 15) | (0b011u << 12) | (5u << 7) | 0b0110011u;
                emit_instr(&ctx, instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }

            case 0xC7: { // CMP.GT.I32U Rd, R1, R2  (u32 R1 > u32 R2)
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r2 * 8, 18);

                // R1 > R2  <==>  R2 < R1 (unsigned)
                // sltu t0, t1, t0
                uint32_t instr = (0b0000000u << 25) | (5u << 20) | (6u << 15) | (0b011u << 12) | (5u << 7) | 0b0110011u;
                emit_instr(&ctx, instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }

           case 0xC8: { // CMP.LE.I32U Rd, R1, R2  (u32 R1 <= u32 R2)
               uint8_t rd = *pc++;
               uint8_t r1 = *pc++;
               uint8_t r2 = *pc++;

               emit_lw_phys(&ctx, 5, r1 * 8, 18);
               emit_lw_phys(&ctx, 6, r2 * 8, 18);

               // R1 <= R2  <==>  !(R2 < R1)
               // sltu t0, t1, t0  (R2 < R1)
               uint32_t sltu_instr = (0b0000000u << 25) | (5u << 20) | (6u << 15) | (0b011u << 12) | (5u << 7) | 0b0110011u;
               emit_instr(&ctx, sltu_instr);
               // xori t0, t0, 1
               uint32_t xori_instr = (1u << 20) | (5u << 15) | (0b100u << 12) | (5u << 7) | 0b0010011u;
               emit_instr(&ctx, xori_instr);

               emit_sw_phys(&ctx, 5, rd * 8, 18);
               emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
               break;
           }

           case 0xC9: { // CMP.GE.I32U Rd, R1, R2  (u32 R1 >= u32 R2)
               uint8_t rd = *pc++;
               uint8_t r1 = *pc++;
               uint8_t r2 = *pc++;

               emit_lw_phys(&ctx, 5, r1 * 8, 18);
               emit_lw_phys(&ctx, 6, r2 * 8, 18);

               // R1 >= R2  <==>  !(R1 < R2)
               // sltu t0, t0, t1  (R1 < R2)
               uint32_t sltu_instr = (0b0000000u << 25) | (6u << 20) | (5u << 15) | (0b011u << 12) | (5u << 7) | 0b0110011u;
               emit_instr(&ctx, sltu_instr);
               // xori t0, t0, 1
               uint32_t xori_instr = (1u << 20) | (5u << 15) | (0b100u << 12) | (5u << 7) | 0b0010011u;
               emit_instr(&ctx, xori_instr);

               emit_sw_phys(&ctx, 5, rd * 8, 18);
               emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
               break;
           }
            
            case 0xCA: { // CMP.EQ.I64 Rd, R1, R2 (R1 == R2) для 64-bit
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                // IMPORTANT: don't clobber s0 (x8). Use temporaries only.

                // lo diff -> t2
                emit_lw_phys(&ctx, 5, r1 * 8, 18);      // t0 = R1_lo
                emit_lw_phys(&ctx, 6, r2 * 8, 18);      // t1 = R2_lo
                emit_sub_phys(&ctx, 7, 5, 6);           // t2 = lo_diff

                // hi diff -> t3 (x28)
                emit_lw_phys(&ctx, 5, r1 * 8 + 4, 18);  // t0 = R1_hi
                emit_lw_phys(&ctx, 6, r2 * 8 + 4, 18);  // t1 = R2_hi
                emit_sub_phys(&ctx, 28, 5, 6);          // t3 = hi_diff

                // or t2, t2, t3
                uint32_t or_instr = (0b0000000 << 25) | (28 << 20) | (7 << 15) | (0b110 << 12) | (7 << 7) | 0b0110011;
                emit_instr(&ctx, or_instr);

                // sltiu t0, t2, 1  (t0 = (t2 == 0) ? 1 : 0)
                uint32_t sltiu_instr = (1 << 20) | (7 << 15) | (0b011 << 12) | (5 << 7) | 0b0010011;
                emit_instr(&ctx, sltiu_instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            
            case 0xCB: { // CMP.NE.I64 Rd, R1, R2 (R1 != R2) для 64-bit
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                // IMPORTANT: don't clobber s0 (x8). Use temporaries only.

                // lo diff -> t2
                emit_lw_phys(&ctx, 5, r1 * 8, 18);
                emit_lw_phys(&ctx, 6, r2 * 8, 18);
                emit_sub_phys(&ctx, 7, 5, 6);

                // hi diff -> t3 (x28)
                emit_lw_phys(&ctx, 5, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 6, r2 * 8 + 4, 18);
                emit_sub_phys(&ctx, 28, 5, 6);

                // or t2, t2, t3
                uint32_t or_instr = (0b0000000 << 25) | (28 << 20) | (7 << 15) | (0b110 << 12) | (7 << 7) | 0b0110011;
                emit_instr(&ctx, or_instr);

                // sltu t0, x0, t2  (t0 = (t2 != 0) ? 1 : 0)
                uint32_t sltu_instr = (7 << 20) | (0 << 15) | (0b011 << 12) | (5 << 7) | 0b0110011;
                emit_instr(&ctx, sltu_instr);

                emit_sw_phys(&ctx, 5, rd * 8, 18);
                emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            
            case 0xD4: // SELECT.F32 - fallthrough
            case 0xD5: // SELECT.F64 - fallthrough  
            case 0xD6: { // SELECT.PTR/I32/I64 Rd, Rcond, Rtrue, Rfalse
                uint8_t rd = *pc++;
                uint8_t rcond = *pc++;
                uint8_t rtrue = *pc++;
                uint8_t rfalse = *pc++;
                
                // Загружаем условие
                emit_lw_phys(&ctx, 5, rcond * 8, 18);  // t0 = condition
                
                // Копируем полный 64-битный слот Value (корректно и для F64/I64, и для F32/PTR)
                emit_lw_phys(&ctx, 6, rtrue * 8, 18);      // t1 = true_lo
                emit_lw_phys(&ctx, 28, rtrue * 8 + 4, 18); // t3 = true_hi
                emit_lw_phys(&ctx, 7, rfalse * 8, 18);     // t2 = false_lo
                emit_lw_phys(&ctx, 29, rfalse * 8 + 4, 18);// t4 = false_hi
                
                // Если condition == 0, пропускаем выбор true
                size_t br_skip = ctx.offset;
                emit_beq_phys(&ctx, 5, 0, 0);
                emit_addi_phys(&ctx, 7, 6, 0);
                emit_addi_phys(&ctx, 29, 28, 0);
                uint32_t br_ins = encode_branch_instr(0b000, 5, 0, (int16_t)(ctx.offset - br_skip));
                memcpy(ctx.buffer + br_skip, &br_ins, 4);
                
                emit_sw_phys(&ctx, 7, rd * 8, 18);
                emit_sw_phys(&ctx, 29, rd * 8 + 4, 18);
                
                break;
            }
            
            case 0x0F: { // END - генерируем эпилог и возврат
                // peephole: убедимся что dirty значения записаны в v_regs
                ph_flush(&ctx, &ph);
                // Flush both stable vcache slots
                VCACHE_FLUSH_ALL();
                // --- EPILOGUE ---
                
                // КРИТИЧНО: Копируем возвращаемое значение из v_regs[0] в a0/a1
                
                // v_regs находится в s2 (x18), результат должен быть в a0 (x10), a1 (x11)
                // Байткод уже записал результат в v_regs[0], теперь копируем в ABI регистры
                
                // Only v0 is externally observable. It is already in a0/a1;
                // persist its pair for interpreter/runtime callers without reloading it.
                if (no_spill_fastpath) {
                    if (no_spill_internal_abi) emit_beq_phys(&ctx, 31, 0, 12); // internal entry skips Value[] writeback
                    emit_sw_phys(&ctx, 10, 0, no_spill_vregs_base_reg);
                    emit_sw_phys(&ctx, i32_only ? 0 : 11, 4, no_spill_vregs_base_reg);
                } else {
                    emit_lw_phys(&ctx, 10, 0, 18);
                    emit_lw_phys(&ctx, 11, 4, 18);
                }

                
                // Restore saved regs using the SAME layout/order as prologue (offset walks down)
                int restore_offset = total_frame_size;

                // NO_SPILL fast-path: restore s3..s10 (callee-saved)
                if (no_spill_fastpath) {
                    for (uint8_t i = 0; i < no_spill_saved_reg_count; i++) {
                        restore_offset -= 4;
                        emit_lw_phys(&ctx, (uint8_t)(19 + i), restore_offset, 2);
                    }
                }

                if (!no_spill_fastpath) {
                    restore_offset -= 4;
                    emit_lw_phys(&ctx, 1, restore_offset, 2);
                }

                if (!no_spill_fastpath) {
                    restore_offset -= 4;
                    emit_lw_phys(&ctx, 8, restore_offset, 2);
                    restore_offset -= 4;
                    emit_lw_phys(&ctx, 9, restore_offset, 2);
                }
                if (!no_spill_stackless) {
                    restore_offset -= 4;
                    emit_lw_phys(&ctx, 18, restore_offset, 2);
                }

                if (stable_cache_enabled) {
                    // s4/s5 (stable cache regs)
                    restore_offset -= 4;
                    emit_lw_phys(&ctx, 20, restore_offset, 2);
                    restore_offset -= 4;
                    emit_lw_phys(&ctx, 21, restore_offset, 2);
                    restore_offset -= 4;
                    emit_lw_phys(&ctx, 22, restore_offset, 2);
                    restore_offset -= 4;
                    emit_lw_phys(&ctx, 23, restore_offset, 2);
                }
                
                // Освобождаем стек фрейм
                if (total_frame_size != 0) emit_addi_phys(&ctx, 2, 2, (int16_t)total_frame_size);
                
                // Возврат
                emit_jalr_phys(&ctx, 0, 1, 0); // ret (jalr x0, ra, 0)
                
                // Фиксируем все переходы перед выходом - MOVED TO END
                // jit_context_patch_branches(&ctx, bytecode, body->code_size);
                
                // END: stop parsing bytecode for this function
                // do not terminate scanning: other blocks may follow
                encountered_end = true;
                break;
            }
            
            // ===== I64 Signed/Unsigned Comparisons & FP Comparisons & SELECT =====
            case 0xCC: case 0xCD: case 0xCE: case 0xCF: { // CMP.I64 signed
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                emit_lw_phys(&ctx, 10, r1 * 8, 18); emit_lw_phys(&ctx, 11, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 12, r2 * 8, 18); emit_lw_phys(&ctx, 13, r2 * 8 + 4, 18);
                uintptr_t helper = (opcode == 0xCC) ? (uintptr_t)&jit_helper_cmp_lts_i64 :
                                   (opcode == 0xCD) ? (uintptr_t)&jit_helper_cmp_gt_i64 :
                                   (opcode == 0xCE) ? (uintptr_t)&jit_helper_cmp_le_i64 :
                                                      (uintptr_t)&jit_helper_cmp_ge_i64;
                emit_call_helper(&ctx, helper);
                emit_sw_phys(&ctx, 10, rd * 8, 18); emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            case 0xD0: case 0xD1: case 0xD2: case 0xD3: { // CMP.I64 unsigned
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                emit_lw_phys(&ctx, 10, r1 * 8, 18); emit_lw_phys(&ctx, 11, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 12, r2 * 8, 18); emit_lw_phys(&ctx, 13, r2 * 8 + 4, 18);
                uintptr_t helper = (opcode == 0xD0) ? (uintptr_t)&jit_helper_cmp_ltu_i64 :
                                   (opcode == 0xD1) ? (uintptr_t)&jit_helper_cmp_gtu_i64 :
                                   (opcode == 0xD2) ? (uintptr_t)&jit_helper_cmp_leu_i64 :
                                                      (uintptr_t)&jit_helper_cmp_geu_i64;
                emit_call_helper(&ctx, helper);
                emit_sw_phys(&ctx, 10, rd * 8, 18); emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: { // CMP.F32
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                emit_lw_phys(&ctx, 10, r1 * 8, 18); emit_lw_phys(&ctx, 11, r2 * 8, 18);
                uintptr_t helper = (opcode == 0xE0) ? (uintptr_t)&jit_helper_cmp_eq_f32 :
                                   (opcode == 0xE1) ? (uintptr_t)&jit_helper_cmp_ne_f32 :
                                   (opcode == 0xE2) ? (uintptr_t)&jit_helper_cmp_lt_f32 :
                                   (opcode == 0xE3) ? (uintptr_t)&jit_helper_cmp_gt_f32 :
                                   (opcode == 0xE4) ? (uintptr_t)&jit_helper_cmp_le_f32 :
                                                      (uintptr_t)&jit_helper_cmp_ge_f32;
                emit_call_helper(&ctx, helper);
                emit_sw_phys(&ctx, 10, rd * 8, 18); emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            case 0xE6: case 0xE7: case 0xE8: case 0xE9: case 0xEA: case 0xEB: { // CMP.F64
                uint8_t rd = *pc++; uint8_t r1 = *pc++; uint8_t r2 = *pc++;
                emit_lw_phys(&ctx, 10, r1 * 8, 18); emit_lw_phys(&ctx, 11, r1 * 8 + 4, 18);
                emit_lw_phys(&ctx, 12, r2 * 8, 18); emit_lw_phys(&ctx, 13, r2 * 8 + 4, 18);
                uintptr_t helper = (opcode == 0xE6) ? (uintptr_t)&jit_helper_cmp_eq_f64 :
                                   (opcode == 0xE7) ? (uintptr_t)&jit_helper_cmp_ne_f64 :
                                   (opcode == 0xE8) ? (uintptr_t)&jit_helper_cmp_lt_f64 :
                                   (opcode == 0xE9) ? (uintptr_t)&jit_helper_cmp_gt_f64 :
                                   (opcode == 0xEA) ? (uintptr_t)&jit_helper_cmp_le_f64 :
                                                      (uintptr_t)&jit_helper_cmp_ge_f64;
                emit_call_helper(&ctx, helper);
                emit_sw_phys(&ctx, 10, rd * 8, 18); emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            case 0xBE: { // SELECT.I32
                uint8_t rd = *pc++; uint8_t rcond = *pc++; uint8_t rtrue = *pc++; uint8_t rfalse = *pc++;
                emit_lw_phys(&ctx, 5, rcond * 8, 18); emit_lw_phys(&ctx, 6, rtrue * 8, 18); emit_lw_phys(&ctx, 7, rfalse * 8, 18);
                size_t br_skip = ctx.offset;
                emit_beq_phys(&ctx, 5, 0, 0);
                emit_addi_phys(&ctx, 7, 6, 0);
                uint32_t br_ins = encode_branch_instr(0b000, 5, 0, (int16_t)(ctx.offset - br_skip));
                memcpy(ctx.buffer + br_skip, &br_ins, 4);
                emit_sw_phys(&ctx, 7, rd * 8, 18); emit_sw_phys(&ctx, 0, rd * 8 + 4, 18);
                break;
            }
            case 0xBF: { // SELECT.I64
                uint8_t rd = *pc++; uint8_t rcond = *pc++; uint8_t rtrue = *pc++; uint8_t rfalse = *pc++;
                emit_lw_phys(&ctx, 5, rcond * 8, 18);
                emit_lw_phys(&ctx, 6, rtrue * 8, 18); emit_lw_phys(&ctx, 28, rtrue * 8 + 4, 18);
                emit_lw_phys(&ctx, 7, rfalse * 8, 18); emit_lw_phys(&ctx, 29, rfalse * 8 + 4, 18);
                size_t br_skip = ctx.offset;
                emit_beq_phys(&ctx, 5, 0, 0);
                emit_addi_phys(&ctx, 7, 6, 0); emit_addi_phys(&ctx, 29, 28, 0);
                uint32_t br_ins = encode_branch_instr(0b000, 5, 0, (int16_t)(ctx.offset - br_skip));
                memcpy(ctx.buffer + br_skip, &br_ins, 4);
                emit_sw_phys(&ctx, 7, rd * 8, 18); emit_sw_phys(&ctx, 29, rd * 8 + 4, 18);
                break;
            }
            
            // ... (другие case, которые мы уже реализовали) ...

            default:
                printf("[JIT ERROR] Unsupported opcode 0x%02X at bytecode offset %zu in func_idx=%u\n", opcode, bytecode_offset, func_idx);
                free(block_map);
                free(exec_buffer);
                *out_code = NULL;
                *out_size = 0;
                return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
        }
    }
    
    free(block_map);
    block_map = NULL;

    // Если мы дошли до конца без явного END, добавим эпилог автоматически
    // peephole: на всякий случай сбросить dirty значения
    ph_flush(&ctx, &ph);
    if (!encountered_end) {
        
        // --- EPILOGUE (fallback) ---
        int restore_offset = total_frame_size;

        // NO_SPILL fast-path: restore s3..s10 (callee-saved)
        if (no_spill_fastpath) {
            for (uint8_t i = 0; i < no_spill_saved_reg_count; i++) {
                restore_offset -= 4;
                emit_lw_phys(&ctx, (uint8_t)(19 + i), restore_offset, 2);
            }
        }

        if (!no_spill_fastpath) {
            restore_offset -= 4;
            emit_lw_phys(&ctx, 1, restore_offset, 2);
        }

        if (!no_spill_fastpath) {
            restore_offset -= 4;
            emit_lw_phys(&ctx, 8, restore_offset, 2);
            restore_offset -= 4;
            emit_lw_phys(&ctx, 9, restore_offset, 2);
        }
        if (!no_spill_stackless) {
            restore_offset -= 4;
            emit_lw_phys(&ctx, 18, restore_offset, 2);
        }

        if (stable_cache_enabled) {
            restore_offset -= 4;
            emit_lw_phys(&ctx, 20, restore_offset, 2);
            restore_offset -= 4;
            emit_lw_phys(&ctx, 21, restore_offset, 2);
            restore_offset -= 4;
            emit_lw_phys(&ctx, 22, restore_offset, 2);
            restore_offset -= 4;
            emit_lw_phys(&ctx, 23, restore_offset, 2);
        }
        
        if (total_frame_size != 0) emit_addi_phys(&ctx, 2, 2, (int16_t)total_frame_size);
        emit_jalr_phys(&ctx, 0, 1, 0);
    } 
    
    // Фиксируем все переходы (теперь вызывается всегда в конце)
    jit_context_patch_branches(&ctx, bytecode, body->code_size);
#if defined(ESPB_JIT_ALLOCA_TRACE) && ESPB_JIT_ALLOCA_TRACE
    for (size_t trace_i = 0; trace_i < trace_alloca_count; ++trace_i) {
        size_t dump_start = trace_alloca_native_start[trace_i] > 16 ? trace_alloca_native_start[trace_i] - 16 : 0;
        size_t dump_end = trace_alloca_native_end[trace_i] + 128;
        if (dump_end > ctx.offset) dump_end = ctx.offset;
        printf("[JIT_ALLOCA_CODE] func=%u bc=%zu base=%p code_size=%zu start=%zu end=%zu window=%zu..%zu\\n",
               (unsigned)trace_alloca_func[trace_i], trace_alloca_bc_offset[trace_i],
               (void *)exec_buffer, ctx.offset,
               trace_alloca_native_start[trace_i], trace_alloca_native_end[trace_i],
               dump_start, dump_end);
        for (size_t off = dump_start; off < dump_end; off += 16) {
            printf("[JIT_ALLOCA_BYTES] func=%u off=%04zx",
                   (unsigned)trace_alloca_func[trace_i], off);
            for (size_t k = off; k < dump_end && k < off + 16; ++k) {
                printf(" %02x", exec_buffer[k]);
            }
            printf("\\n");
        }
    }
    fflush(stdout);
#endif
    
    // Освобождаем ресурсы
    jit_context_free(&ctx);
    
    // Финальная валидация сгенерированного кода (debug output disabled)
    
    // // Детальный hex dump для отладки
    // // Для больших функций выводим: первые 1024 + последние 256
    // size_t dump_size = ctx.offset < 1024 ? ctx.offset : 1024;
    //     for (size_t i = 0; i < dump_size; i += 16) {
    //     printf("  %04zx: ", i);
    //     for (size_t j = 0; j < 16 && (i + j) < dump_size; j++) {
    //     }
    //     printf("\\n");
    // }
    // 
    // // Если код больше 1024 байт, показываем последние 256 байт
    // if (ctx.offset > 1024) {
    //             printf("JIT: Last 256 bytes:\\n");
    //     size_t start = ctx.offset > 256 ? ctx.offset - 256 : 0;
    //     for (size_t i = start; i < ctx.offset; i += 16) {
    //         printf("  %04zx: ", i);
    //         for (size_t j = 0; j < 16 && (i + j) < ctx.offset; j++) {
    //         }
    //         printf("\\n");
    //     }
    // }
    // 
    // // Проверяем пролог функции
    //     if (ctx.offset >= 16) {
    //     uint32_t instr[4];
    //     memcpy(instr, exec_buffer, 16);
    //     printf("JIT: First 4 instructions: 0x%08x 0x%08x 0x%08x 0x%08x\\n", 
    //            instr[0], instr[1], instr[2], instr[3]);
    // }
    
    // Проверяем что код не начинается с нулей или 0xFF
    if (ctx.offset >= 4) {
        uint32_t first_instr;
        memcpy(&first_instr, exec_buffer, 4);
        if (first_instr == 0 || first_instr == 0xFFFFFFFF) {
            printf("JIT ERROR: Invalid first instruction 0x%08x!\n", first_instr);
            free(exec_buffer);
            *out_code = NULL;
            *out_size = 0;
            return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
        }
    }
    
    // ОПТИМИЗАЦИЯ #3: Выполняем fence.i ОДИН РАЗ после компиляции
    // Это синхронизирует instruction cache с data cache
    // Теперь НЕ нужно делать fence.i при каждом вызове функции!
    #ifdef ESP_PLATFORM
#if !defined(HOST_JIT_DEBUG)
    __asm__ volatile("fence.i" ::: "memory");
#endif
    #endif
    
#ifndef JIT_TRIM_EXEC_BUFFER
#define JIT_TRIM_EXEC_BUFFER 0
#endif

#if JIT_TRIM_EXEC_BUFFER
    // Trim unused executable heap.
    // WARNING: With PC-relative helper calls (auipc+jalr), moving the code buffer breaks call targets.
    // Therefore, trimming is disabled by default.
    uint8_t* trimmed = (uint8_t*)espb_exec_realloc(exec_buffer, ctx.offset);
    if (trimmed) {
        exec_buffer = trimmed;
        jit_icache_sync(exec_buffer, ctx.offset);
    }
#endif

    if (no_spill_fastpath) {
        printf("[JIT_MACHINE_CODE] func=%u bytes=%u stackless=%u i64_mask=0x%02x saved=%u frame=%u internal=%u args=%u returns=%u internal_off=%u\n",
               (unsigned)func_idx, (unsigned)ctx.offset, (unsigned)no_spill_stackless,
               (unsigned)no_spill_i64_mask, (unsigned)no_spill_saved_reg_count, (unsigned)total_frame_size,
               (unsigned)no_spill_internal_abi, (unsigned)no_spill_num_args,
               (unsigned)no_spill_num_returns, (unsigned)internal_entry_offset);
    }
    jit_body->jit_code_internal = (no_spill_internal_abi && internal_entry_offset != SIZE_MAX) ?
        (void*)(exec_buffer + internal_entry_offset) : NULL;
    *out_code = exec_buffer;
    *out_size = ctx.offset;
    ((EspbFunctionBody*)body)->jit_compact_call_frame = no_spill_fastpath;
    ((EspbFunctionBody*)body)->jit_call_zero_mask = no_spill_fastpath ? no_spill_zero_mask : 0xFF;
    ((EspbFunctionBody*)body)->jit_i32_high_clear_mask = no_spill_fastpath ? no_spill_i32_high_clear_mask : 0xFF;
    
    // JIT compilation successful (silent mode)

#ifdef JIT_STATS
    printf("[JIT_STATS] func=%u helper_calls=%u abs_fallback=%u\n",
           (unsigned)func_idx,
           (unsigned)ctx.helper_call_count,
           (unsigned)ctx.helper_call_fallback_abs_count);
#endif

    return ESPB_OK;
}
