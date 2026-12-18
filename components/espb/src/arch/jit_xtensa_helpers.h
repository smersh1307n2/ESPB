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
// Xtensa JIT runtime helpers called from generated code (shared by the
// SSA physical-register backend).

#ifndef ESPB_JIT_XTENSA_HELPERS_H
#define ESPB_JIT_XTENSA_HELPERS_H

#include "espb_interpreter_common_types.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void jit_xtensa_trace_backedge(uint32_t source_bc, uint32_t target_bc, uint32_t opcode);
void espb_jit_xtensa_store_i64(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset);
void espb_jit_xtensa_store_i32(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset);
void espb_jit_xtensa_store_i16(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset);
void espb_jit_xtensa_store_i8(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset);
void espb_jit_xtensa_store_bool(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset);
void espb_jit_xtensa_load_i32(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset);
void espb_jit_xtensa_load_i64(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset);
void jit_helper_heap_free(EspbInstance* instance, void* ptr);
void espb_jit_xtensa_load_i8_s(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset);
void espb_jit_xtensa_load_i8_u(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset);
void espb_jit_xtensa_load_i16_s(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset);
void espb_jit_xtensa_load_i16_u(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset);
void espb_jit_xtensa_load_bool(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset);
void espb_jit_xtensa_sext_i8_i32(Value* v_regs, uint8_t rd, uint8_t rs);
uint32_t jit_xtensa_atomic_fetch_add_4(volatile void* ptr, uint32_t val);
uint32_t jit_xtensa_atomic_fetch_sub_4(volatile void* ptr, uint32_t val);
uint32_t jit_xtensa_atomic_fetch_and_4(volatile void* ptr, uint32_t val);
uint32_t jit_xtensa_atomic_fetch_or_4(volatile void* ptr, uint32_t val);
uint32_t jit_xtensa_atomic_fetch_xor_4(volatile void* ptr, uint32_t val);
uint32_t jit_xtensa_atomic_exchange_4(volatile void* ptr, uint32_t val);
bool jit_xtensa_atomic_compare_exchange_4(volatile void* ptr, uint32_t* expected, uint32_t desired);
uint32_t jit_xtensa_atomic_load_4(volatile void* ptr);
void jit_xtensa_atomic_store_4(volatile void* ptr, uint32_t val);
uint64_t jit_xtensa_atomic_fetch_add_8(volatile void* ptr, uint64_t val);
uint64_t jit_xtensa_atomic_fetch_sub_8(volatile void* ptr, uint64_t val);
uint64_t jit_xtensa_atomic_fetch_and_8(volatile void* ptr, uint64_t val);
uint64_t jit_xtensa_atomic_fetch_or_8(volatile void* ptr, uint64_t val);
uint64_t jit_xtensa_atomic_fetch_xor_8(volatile void* ptr, uint64_t val);
uint64_t jit_xtensa_atomic_exchange_8(volatile void* ptr, uint64_t val);
bool jit_xtensa_atomic_compare_exchange_8(volatile void* ptr, uint64_t* expected, uint64_t desired);
uint64_t jit_xtensa_atomic_load_8(volatile void* ptr);
void jit_xtensa_atomic_store_8(volatile void* ptr, uint64_t val);
uint32_t jit_xtensa_atomic_cmpxchg_4_val(volatile void* ptr, uint32_t expected, uint32_t desired);
uint64_t jit_xtensa_atomic_cmpxchg_8_val(volatile void* ptr, uint32_t e_lo, uint32_t e_hi,
                                         uint32_t d_lo, uint32_t d_hi);
void jit_helper_atomic_fence(void);
void espb_jit_call_import_xt(EspbInstance *instance, uint16_t import_idx,
                             Value *v_regs, uint16_t num_virtual_regs,
                             uint8_t args_and_var_flag, const uint8_t *arg_types);
EspbResult jit_helper_memory_init(EspbInstance *instance, uint32_t data_seg_idx, uint32_t dest_addr, uint32_t src_offset, uint32_t size);
EspbResult jit_helper_data_drop(EspbInstance *instance, uint32_t data_seg_idx);
uint32_t jit_helper_table_size(EspbInstance* instance);
uint32_t jit_helper_table_get(EspbInstance* instance, uint32_t table_idx, uint32_t index);
void jit_helper_table_init(EspbInstance* instance, uint32_t table_idx, uint32_t elem_seg_idx, uint32_t dst_index, uint32_t src_offset, uint32_t count);
void jit_helper_table_copy(EspbInstance* instance, uint32_t dst_table_idx, uint32_t src_table_idx, uint32_t dst_offset, uint32_t src_offset, uint32_t count);
void jit_helper_table_fill(EspbInstance* instance, uint32_t table_idx, uint32_t start_index, uint32_t fill_value, uint32_t count);
void jit_helper_table_set(EspbInstance* instance, uint32_t table_idx, uint32_t index, uint32_t value);
void espb_jit_xtensa_cmp_i32(Value* v_regs, uint8_t opcode, uint8_t rd, uint8_t r1, uint8_t r2);
void espb_jit_xtensa_cmp_i64(Value* v_regs, uint8_t opcode, uint8_t rd, uint8_t r1, uint8_t r2);
uint32_t jit_helper_cmp_eq_f32(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_cmp_ne_f32(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_cmp_lt_f32(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_cmp_gt_f32(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_cmp_le_f32(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_cmp_ge_f32(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_cmp_eq_f64(uint64_t a_bits, uint64_t b_bits);
uint32_t jit_helper_cmp_ne_f64(uint64_t a_bits, uint64_t b_bits);
uint32_t jit_helper_cmp_lt_f64(uint64_t a_bits, uint64_t b_bits);
uint32_t jit_helper_cmp_gt_f64(uint64_t a_bits, uint64_t b_bits);
uint32_t jit_helper_cmp_le_f64(uint64_t a_bits, uint64_t b_bits);
uint32_t jit_helper_cmp_ge_f64(uint64_t a_bits, uint64_t b_bits);
void espb_jit_xtensa_select(Value* v_regs, uint8_t rd, uint8_t r_cond, uint8_t r_true, uint8_t r_false);
void espb_jit_xtensa_sub_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8);
void espb_jit_xtensa_mul_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8);
void espb_jit_xtensa_divs_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8);
void espb_jit_xtensa_divu_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, uint8_t imm8);
void espb_jit_xtensa_rems_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8);
void espb_jit_xtensa_remu_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, uint8_t imm8);
void espb_jit_xtensa_shru_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, uint8_t imm8);
void jit_call_espb_function_xtensa(EspbInstance* instance, uint32_t local_func_idx, Value* v_regs);
uint64_t jit_helper_divu64(uint64_t a, uint64_t b);
int64_t jit_helper_divs64(int64_t a, int64_t b);
uint64_t jit_helper_remu64(uint64_t a, uint64_t b);
int64_t jit_helper_rems64(int64_t a, int64_t b);
uint64_t jit_helper_mulu64(uint64_t a, uint64_t b);
uint64_t jit_helper_addu64(uint64_t a, uint64_t b);
uint64_t jit_helper_subu64(uint64_t a, uint64_t b);
uint32_t jit_helper_divs32(uint32_t a, uint32_t b);
uint32_t jit_helper_divu32(uint32_t a, uint32_t b);
uint32_t jit_helper_rems32(uint32_t a, uint32_t b);
uint32_t jit_helper_remu32(uint32_t a, uint32_t b);
int64_t jit_helper_shr64(int64_t a, uint64_t shift);
uint64_t jit_helper_ushr64(uint64_t a, uint64_t shift);
int64_t jit_helper_shl64(int64_t a, uint64_t shift);
uint64_t jit_helper_mul64(uint64_t a, uint64_t b);
uint32_t jit_xtensa_cmp_i64_ordered(uint32_t a_lo, uint32_t a_hi, uint32_t b_lo, uint32_t b_hi, uint32_t pred);
uint64_t jit_helper_fpromote_f32_to_f64_bits(uint32_t f32_bits);
uint32_t jit_helper_fpround_f64_to_f32_bits(uint64_t f64_bits);
uint32_t jit_helper_fadd_f32_bits(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_fsub_f32_bits(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_fmul_f32_bits(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_fdiv_f32_bits(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_fmin_f32_bits(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_fmax_f32_bits(uint32_t a_bits, uint32_t b_bits);
uint32_t jit_helper_fabs_f32_bits(uint32_t a_bits);
uint32_t jit_helper_fsqrt_f32_bits(uint32_t a_bits);
uint64_t jit_helper_cvt_u32_f64_bits(uint32_t val);
uint64_t jit_helper_cvt_u64_f64_bits(uint64_t val);
uint64_t jit_helper_cvt_i64_f64_bits(uint64_t val);
uint64_t jit_helper_cvt_i32_f64_bits(int32_t val);
uint64_t jit_helper_cvt_f64_u64(uint64_t f64_bits);
uint32_t jit_helper_cvt_f64_u32(uint64_t f64_bits);
int64_t jit_helper_cvt_f64_i64(uint64_t f64_bits);
uint32_t jit_helper_cvt_u32_f32_bits(uint32_t val);
uint32_t jit_helper_cvt_i32_f32_bits(int32_t val);
uint32_t jit_helper_cvt_i64_f32_bits(int64_t val);
uint32_t jit_helper_cvt_u64_f32_bits(uint64_t val);
uint32_t jit_helper_cvt_f32_u32_bits(uint32_t f32_bits);
uint64_t jit_helper_cvt_f32_u64_bits(uint32_t f32_bits);
int32_t jit_helper_cvt_f32_i32_bits(uint32_t f32_bits);
int64_t jit_helper_cvt_f32_i64_bits(uint32_t f32_bits);
uint64_t jit_helper_fadd_f64_bits(uint64_t a_bits, uint64_t b_bits);
uint64_t jit_helper_fsub_f64_bits(uint64_t a_bits, uint64_t b_bits);
uint64_t jit_helper_fmul_f64_bits(uint64_t a_bits, uint64_t b_bits);
uint64_t jit_helper_fdiv_f64_bits(uint64_t a_bits, uint64_t b_bits);
uint64_t jit_helper_fabs_f64_bits(uint64_t a_bits);
void jit_helper_fabs_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs);
void jit_debug_check_vreg(uint64_t* v_regs, uint8_t rd);
void jit_helper_fmin_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs1, uint8_t rs2);
void jit_helper_fmax_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs1, uint8_t rs2);
uint64_t jit_helper_fsqrt_f64_bits(uint64_t a_bits);
uint64_t jit_helper_fmin_f64_bits(uint64_t a_bits, uint64_t b_bits);
uint64_t jit_helper_fmax_f64_bits(uint64_t a_bits, uint64_t b_bits);
int32_t jit_helper_cvt_f64_i32_bits(uint64_t a_bits);

#ifdef __cplusplus
}
#endif

#endif /* ESPB_JIT_XTENSA_HELPERS_H */
