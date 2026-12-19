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
// SSA physical-register backend; extracted from the legacy inline JIT).

#include "jit_xtensa_helpers.h"
#include "espb_jit.h"
#include "espb_jit_dispatcher.h"
#include "espb_jit_import_call.h"
#include "espb_jit_globals.h"
#include "espb_jit_helpers.h"
#include "espb_runtime_alloca.h"
#include "espb_heap_manager.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "espb_exec_memory.h"
#include <string.h>
#include <stdio.h>
#include <math.h>

static const char* TAG = "espb_jit_xtensa_helpers";


// TEMP diagnostic: report taken backward branches from generated Xtensa code.
// Disabled after isolating the control-flow issue.
#ifndef ESPB_JIT_TRACE_BACKEDGES
#define ESPB_JIT_TRACE_BACKEDGES 0
#endif
#if ESPB_JIT_TRACE_BACKEDGES
static volatile uint32_t s_jit_backedge_count;
void jit_xtensa_trace_backedge(uint32_t source_bc, uint32_t target_bc, uint32_t opcode)
{
    uint32_t n = ++s_jit_backedge_count;
    if (n == 1 || (n & 31u) == 0) {
        ESP_LOGI(TAG, "[JIT_BACKEDGE] n=%u op=0x%02x src=%u target=%u",
                 (unsigned)n, (unsigned)opcode, (unsigned)source_bc, (unsigned)target_bc);
    }
}
#endif

// ===== Debug helpers (called from JIT code) =====
// ===== C helpers for complex ops (called from JIT code) =====
// Keep these helpers in C to avoid relying on uncalibrated Xtensa encodings for address arithmetic
// and unaligned 64-bit stores.
__attribute__((noinline))
void espb_jit_xtensa_store_i64(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x76 (STORE.I64):
    //   *( (uint8_t*)V_PTR(v_regs[ra]) + offset ) = V_I64(v_regs[rs])
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    int64_t v = V_I64(v_regs[rs]);
    memcpy((uint8_t*)base + (intptr_t)offset, &v, sizeof(v));
}

__attribute__((noinline))
void espb_jit_xtensa_store_i32(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x74 (STORE.I32):
    //   *( (uint8_t*)V_PTR(v_regs[ra]) + offset ) = V_I32(v_regs[rs])
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    int32_t v = V_I32(v_regs[rs]);
    memcpy((uint8_t*)base + (intptr_t)offset, &v, sizeof(v));
}

__attribute__((noinline))
void espb_jit_xtensa_store_i16(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x72/0x73 (STORE.I16/U16):
    //   *( (uint8_t*)V_PTR(v_regs[ra]) + offset ) = (uint16_t)V_I32(v_regs[rs])
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    uint16_t v = (uint16_t)V_I32(v_regs[rs]);
    memcpy((uint8_t*)base + (intptr_t)offset, &v, sizeof(v));
}

__attribute__((noinline))
void espb_jit_xtensa_store_i8(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x70/0x71 (STORE.I8/U8):
    //   *( (uint8_t*)V_PTR(v_regs[ra]) + offset ) = (uint8_t)V_I32(v_regs[rs])
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    uint8_t v = (uint8_t)V_I32(v_regs[rs]);
    memcpy((uint8_t*)base + (intptr_t)offset, &v, sizeof(v));
}

__attribute__((noinline))
void espb_jit_xtensa_store_bool(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x7B (STORE.BOOL):
    //   *( (uint8_t*)V_PTR(v_regs[ra]) + offset ) = (V_I32(v_regs[rs]) != 0)
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    uint8_t v = (V_I32(v_regs[rs]) != 0) ? 1u : 0u;
    memcpy((uint8_t*)base + (intptr_t)offset, &v, sizeof(v));
}

__attribute__((noinline))
void espb_jit_xtensa_load_i32(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x84 (LOAD.I32):
    //   v_regs[rd] = *(int32_t*)(V_PTR(v_regs[ra]) + offset)
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    int32_t v;
    memcpy(&v, (uint8_t*)base + (intptr_t)offset, sizeof(v));
    SET_TYPE(v_regs[rd], ESPB_TYPE_I32);
    V_I32(v_regs[rd]) = v;
}

__attribute__((noinline))
void espb_jit_xtensa_load_i64(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x85 (LOAD.I64):
    //   v_regs[rd] = *(int64_t*)(V_PTR(v_regs[ra]) + offset)
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    int64_t v;
    memcpy(&v, (uint8_t*)base + (intptr_t)offset, sizeof(v));
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = v;
}

// Helper: free pointer directly (ptr passed from JIT)
// Wrapper needed to add NULL checks before calling espb_heap_free
__attribute__((noinline))
void jit_helper_heap_free(EspbInstance* instance, void* ptr) {
    if (!instance || !ptr) return;
    espb_heap_free(instance, ptr);
}

void espb_jit_xtensa_load_i8_s(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x80 (LOAD.I8S)
    // v_regs[ra] contains a POINTER (not offset), so we use it directly
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address (RAM/ROM range)
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) {
        // Invalid pointer - possibly data value used as pointer, skip load
        return;
    }
    int8_t v;
    memcpy(&v, (uint8_t*)base + (intptr_t)offset, sizeof(v));
    SET_TYPE(v_regs[rd], ESPB_TYPE_I32);
    V_I32(v_regs[rd]) = (int32_t)v;
}

__attribute__((noinline))
void espb_jit_xtensa_load_i8_u(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x81 (LOAD.I8U)
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    uint8_t v;
    memcpy(&v, (uint8_t*)base + (intptr_t)offset, sizeof(v));
    SET_TYPE(v_regs[rd], ESPB_TYPE_I32);
    V_I32(v_regs[rd]) = (uint32_t)v;
}

__attribute__((noinline))
void espb_jit_xtensa_load_i16_s(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x82 (LOAD.I16S)
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address (RAM/ROM range)
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) {
        return;
    }
    int16_t v;
    memcpy(&v, (uint8_t*)base + (intptr_t)offset, sizeof(v));
    SET_TYPE(v_regs[rd], ESPB_TYPE_I32);
    V_I32(v_regs[rd]) = (int32_t)v;
}

__attribute__((noinline))
void espb_jit_xtensa_load_i16_u(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x83 (LOAD.I16U)
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    uint16_t v;
    memcpy(&v, (uint8_t*)base + (intptr_t)offset, sizeof(v));
    SET_TYPE(v_regs[rd], ESPB_TYPE_I32);
    V_I32(v_regs[rd]) = (uint32_t)v;
}

__attribute__((noinline))
void espb_jit_xtensa_load_bool(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
    // Semantics match interpreter op_0x89 (LOAD.BOOL)
    // Loads a byte and normalizes to 0 or 1
    if (!v_regs) return;
    void* base = V_PTR(v_regs[ra]);
    if (!base) return;
    // Safety check: validate pointer looks like a valid ESP32 address
    if ((uintptr_t)base < 0x3F000000 || (uintptr_t)base > 0x60100000) return;
    uint8_t raw_val;
    memcpy(&raw_val, (uint8_t*)base + (intptr_t)offset, sizeof(raw_val));
    // Normalize: any non-zero value becomes 1
    int32_t bool_val = (raw_val != 0) ? 1 : 0;
    SET_TYPE(v_regs[rd], ESPB_TYPE_BOOL);
    V_I32(v_regs[rd]) = bool_val;
}

__attribute__((noinline))
void espb_jit_xtensa_sext_i8_i32(Value* v_regs, uint8_t rd, uint8_t rs) {
    if (!v_regs) return;
    SET_TYPE(v_regs[rd], ESPB_TYPE_I32);
    V_I32(v_regs[rd]) = (int8_t)V_I32(v_regs[rs]);
}

// ===== Atomic operation helpers for Xtensa JIT =====
// Use wrapper functions to ensure correct ABI for JIT calls

// I32 Atomics - thin wrappers for correct ABI
__attribute__((noinline))
uint32_t jit_xtensa_atomic_fetch_add_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_add((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint32_t jit_xtensa_atomic_fetch_sub_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_sub((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint32_t jit_xtensa_atomic_fetch_and_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_and((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint32_t jit_xtensa_atomic_fetch_or_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_or((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint32_t jit_xtensa_atomic_fetch_xor_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_xor((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint32_t jit_xtensa_atomic_exchange_4(volatile void* ptr, uint32_t val) {
    return __atomic_exchange_n((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
bool jit_xtensa_atomic_compare_exchange_4(volatile void* ptr, uint32_t* expected, uint32_t desired) {
    return __atomic_compare_exchange_n((volatile uint32_t*)ptr, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint32_t jit_xtensa_atomic_load_4(volatile void* ptr) {
    return __atomic_load_n((volatile uint32_t*)ptr, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
void jit_xtensa_atomic_store_4(volatile void* ptr, uint32_t val) {
    __atomic_store_n((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

// I64 Atomics - use wrappers to ensure correct ABI
__attribute__((noinline))
uint64_t jit_xtensa_atomic_fetch_add_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_add((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint64_t jit_xtensa_atomic_fetch_sub_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_sub((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint64_t jit_xtensa_atomic_fetch_and_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_and((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint64_t jit_xtensa_atomic_fetch_or_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_or((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint64_t jit_xtensa_atomic_fetch_xor_8(volatile void* ptr, uint64_t val) {
    return __atomic_fetch_xor((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint64_t jit_xtensa_atomic_exchange_8(volatile void* ptr, uint64_t val) {
    return __atomic_exchange_n((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
bool jit_xtensa_atomic_compare_exchange_8(volatile void* ptr, uint64_t* expected, uint64_t desired) {
    return __atomic_compare_exchange_n((volatile uint64_t*)ptr, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
uint64_t jit_xtensa_atomic_load_8(volatile void* ptr) {
    return __atomic_load_n((volatile uint64_t*)ptr, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
void jit_xtensa_atomic_store_8(volatile void* ptr, uint64_t val) {
    __atomic_store_n((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

// Value-ABI compare-exchange wrappers: expected/desired passed by value,
// the old value is returned (a2/a3 under the windowed ABI); the success
// flag is computed in generated code as (old == expected).
__attribute__((noinline))
uint32_t jit_xtensa_atomic_cmpxchg_4_val(volatile void* ptr, uint32_t expected, uint32_t desired) {
    uint32_t old = expected;
    __atomic_compare_exchange_n((volatile uint32_t*)ptr, &old, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}

__attribute__((noinline))
uint64_t jit_xtensa_atomic_cmpxchg_8_val(volatile void* ptr, uint32_t e_lo, uint32_t e_hi,
                                         uint32_t d_lo, uint32_t d_hi) {
    uint64_t expected = (uint64_t)e_lo | ((uint64_t)e_hi << 32);
    uint64_t desired = (uint64_t)d_lo | ((uint64_t)d_hi << 32);
    __atomic_compare_exchange_n((volatile uint64_t*)ptr, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

// Atomic fence
__attribute__((noinline))
void jit_helper_atomic_fence(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

// CALL_IMPORT wrapper with a 6-argument windowed-ABI surface: the variadic
// flag is packed into bit 7 of the argument count and the 0xAA type blob is
// read from a caller-provided pointer (frame scratch written by generated code).
void espb_jit_call_import_xt(EspbInstance *instance, uint16_t import_idx,
                             Value *v_regs, uint16_t num_virtual_regs,
                             uint8_t args_and_var_flag, const uint8_t *arg_types) {
    espb_jit_call_import(instance, import_idx, v_regs, num_virtual_regs,
                         (uint8_t)(args_and_var_flag >> 7),
                         (uint8_t)(args_and_var_flag & 0x7Fu), arg_types);
}

// ===== Extended opcode helpers (shared with RISC-V semantics) =====
__attribute__((noinline))
EspbResult jit_helper_memory_init(EspbInstance *instance, uint32_t data_seg_idx,
                                         uint32_t dest_addr, uint32_t src_offset, uint32_t size) {
    if (!instance || !instance->module) return ESPB_ERR_INVALID_STATE;

    const EspbModule *module = instance->module;
    if (data_seg_idx >= module->num_data_segments) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    const EspbDataSegment *segment = &module->data_segments[data_seg_idx];

    if ((uint64_t)dest_addr + size > instance->memory_size_bytes ||
        (uint64_t)src_offset + size > segment->data_size) {
        return ESPB_ERR_MEMORY_ACCESS_OUT_OF_BOUNDS;
    }

    memcpy(instance->memory_data + dest_addr, segment->data + src_offset, size);
    return ESPB_OK;
}

__attribute__((noinline))
EspbResult jit_helper_data_drop(EspbInstance *instance, uint32_t data_seg_idx) {
    if (!instance || !instance->module) return ESPB_ERR_INVALID_STATE;

    const EspbModule *module = instance->module;
    if (data_seg_idx >= module->num_data_segments) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    EspbDataSegment *segment = (EspbDataSegment*)&module->data_segments[data_seg_idx];
    segment->data_size = 0;
    return ESPB_OK;
}

__attribute__((noinline))
uint32_t jit_helper_table_size(EspbInstance* instance) {
    if (!instance) return 0;
    return instance->table_size;
}

__attribute__((noinline))
uint32_t jit_helper_table_get(EspbInstance* instance, uint32_t table_idx, uint32_t index) {
    (void)table_idx;
    if (!instance || !instance->table_data || index >= instance->table_size) return 0;
    return (uint32_t)(uintptr_t)instance->table_data[index];
}

__attribute__((noinline))
void jit_helper_table_init(EspbInstance* instance, uint32_t table_idx, uint32_t elem_seg_idx,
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

__attribute__((noinline))
void jit_helper_table_copy(EspbInstance* instance, uint32_t dst_table_idx, uint32_t src_table_idx,
                                  uint32_t dst_offset, uint32_t src_offset, uint32_t count) {
    (void)dst_table_idx;
    (void)src_table_idx;

    if (!instance || !instance->table_data || count == 0) return;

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

    if (dst_offset <= src_offset) {
        for (uint32_t i = 0; i < count; i++) {
            if (src_offset + i < instance->table_size && dst_offset + i < instance->table_size) {
                instance->table_data[dst_offset + i] = instance->table_data[src_offset + i];
            }
        }
    } else {
        for (uint32_t i = count; i > 0; i--) {
            if (src_offset + i - 1 < instance->table_size && dst_offset + i - 1 < instance->table_size) {
                instance->table_data[dst_offset + i - 1] = instance->table_data[src_offset + i - 1];
            }
        }
    }
}

__attribute__((noinline))
void jit_helper_table_fill(EspbInstance* instance, uint32_t table_idx, uint32_t start_index,
                                  uint32_t fill_value, uint32_t count) {
    (void)table_idx;
    if (!instance || !instance->table_data) return;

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

    void* value = (void*)(uintptr_t)fill_value;
    for (uint32_t i = 0; i < count; i++) {
        if (start_index + i < instance->table_size) {
            instance->table_data[start_index + i] = value;
        }
    }
}

__attribute__((noinline))
void jit_helper_table_set(EspbInstance* instance, uint32_t table_idx, uint32_t index, uint32_t value) {
    (void)table_idx;

    if (!instance || !instance->table_data) return;
    if (index >= instance->table_size) {
        uint32_t required_size = index + 1;
        if (required_size > instance->table_max_size) return;
        void** new_table = (void**)realloc(instance->table_data, required_size * sizeof(void*));
        if (!new_table) return;
        for (uint32_t i = instance->table_size; i < required_size; i++) {
            new_table[i] = NULL;
        }
        instance->table_data = new_table;
        instance->table_size = required_size;
    }
    instance->table_data[index] = (void*)(uintptr_t)value;
}

// Helper for I32 comparisons (0xC1-0xC9, 0xC0 is inlined)
__attribute__((noinline))
void espb_jit_xtensa_cmp_i32(Value* v_regs, uint8_t opcode, uint8_t rd, uint8_t r1, uint8_t r2) {
    if (!v_regs) return;
    int32_t val1 = V_I32(v_regs[r1]);
    int32_t val2 = V_I32(v_regs[r2]);
    bool cmp_res = false;
    switch(opcode) {
        case 0xC0: cmp_res = (val1 == val2); break;
        case 0xC1: cmp_res = (val1 != val2); break;
        case 0xC2: cmp_res = (val1 < val2); break;   // LT signed
        case 0xC3: cmp_res = (val1 > val2); break;   // GT signed
        case 0xC4: cmp_res = (val1 <= val2); break;  // LE signed
        case 0xC5: cmp_res = (val1 >= val2); break;  // GE signed
        case 0xC6: cmp_res = ((uint32_t)val1 < (uint32_t)val2); break;   // LT unsigned
        case 0xC7: cmp_res = ((uint32_t)val1 > (uint32_t)val2); break;   // GT unsigned
        case 0xC8: cmp_res = ((uint32_t)val1 <= (uint32_t)val2); break;  // LE unsigned
        case 0xC9: cmp_res = ((uint32_t)val1 >= (uint32_t)val2); break;  // GE unsigned
    }
    SET_TYPE(v_regs[rd], ESPB_TYPE_BOOL);
    V_I32(v_regs[rd]) = cmp_res ? 1 : 0;
}

// Helper for I64 comparisons (0xCA-0xD3)
__attribute__((noinline))
void espb_jit_xtensa_cmp_i64(Value* v_regs, uint8_t opcode, uint8_t rd, uint8_t r1, uint8_t r2) {
    if (!v_regs) return;
    int64_t val1 = V_I64(v_regs[r1]);
    int64_t val2 = V_I64(v_regs[r2]);
    bool cmp_res = false;
    switch(opcode) {
        case 0xCA: cmp_res = (val1 == val2); break;
        case 0xCB: cmp_res = (val1 != val2); break;
        case 0xCC: cmp_res = (val1 < val2); break;
        case 0xCD: cmp_res = (val1 > val2); break;
        case 0xCE: cmp_res = (val1 <= val2); break;
        case 0xCF: cmp_res = (val1 >= val2); break;
        case 0xD0: cmp_res = ((uint64_t)val1 < (uint64_t)val2); break;
        case 0xD1: cmp_res = ((uint64_t)val1 > (uint64_t)val2); break;
        case 0xD2: cmp_res = ((uint64_t)val1 <= (uint64_t)val2); break;
        case 0xD3: cmp_res = ((uint64_t)val1 >= (uint64_t)val2); break;
    }
    SET_TYPE(v_regs[rd], ESPB_TYPE_BOOL);
    V_I32(v_regs[rd]) = cmp_res ? 1 : 0;
}

// ===== F32/F64 comparison helpers (operate on raw bits) =====
__attribute__((noinline))
uint32_t jit_helper_cmp_eq_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a == b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_ne_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a != b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_lt_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a < b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_gt_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a > b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_le_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a <= b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_ge_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a >= b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_eq_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a == b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_ne_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a != b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_lt_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a < b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_gt_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a > b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_le_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a <= b) ? 1u : 0u;
}

__attribute__((noinline))
uint32_t jit_helper_cmp_ge_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a >= b) ? 1u : 0u;
}

// Helper for SELECT operations (0xBE, 0xBF, 0xD4, 0xD5, 0xD6)
// Rd = Rcond ? Rtrue : Rfalse
__attribute__((noinline))
void espb_jit_xtensa_select(Value* v_regs, uint8_t rd, uint8_t r_cond, uint8_t r_true, uint8_t r_false) {
    if (!v_regs) return;
    bool condition = (V_I32(v_regs[r_cond]) != 0);
    v_regs[rd] = condition ? v_regs[r_true] : v_regs[r_false];
}

// Helper for SUB.I64.IMM8 (0x51)
// Using helper avoids subtle Xtensa windowed-ABI issues with 64-bit args/returns.
__attribute__((noinline))
void espb_jit_xtensa_sub_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8) {
    if (!v_regs) return;
    int64_t val = V_I64(v_regs[r1]);
    int64_t subtrahend = (int64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = val - subtrahend;
}

// Helper for MUL.I64.IMM8 (0x52)
// Using helper avoids subtle Xtensa windowed-ABI issues with 64-bit args/returns.
__attribute__((noinline))
void espb_jit_xtensa_mul_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8) {
    if (!v_regs) return;
    int64_t val = V_I64(v_regs[r1]);
    int64_t multiplier = (int64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = val * multiplier;
}

// Helpers for I64 IMM8 div/rem ops (0x53-0x56)
// Using helpers avoids subtle Xtensa windowed-ABI issues with 64-bit args/returns.
__attribute__((noinline))
void espb_jit_xtensa_divs_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8) {
    if (!v_regs) return;
    int64_t dividend = V_I64(v_regs[r1]);
    int64_t divisor = (int64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = (divisor == 0) ? 0 : (dividend / divisor);
}

__attribute__((noinline))
void espb_jit_xtensa_divu_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, uint8_t imm8) {
    if (!v_regs) return;
    uint64_t dividend = (uint64_t)V_I64(v_regs[r1]);
    uint64_t divisor = (uint64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_U64);
    V_I64(v_regs[rd]) = (divisor == 0) ? 0 : (int64_t)(dividend / divisor);
}

__attribute__((noinline))
void espb_jit_xtensa_rems_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8) {
    if (!v_regs) return;
    int64_t dividend = V_I64(v_regs[r1]);
    int64_t divisor = (int64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = (divisor == 0) ? 0 : (dividend % divisor);
}

__attribute__((noinline))
void espb_jit_xtensa_remu_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, uint8_t imm8) {
    if (!v_regs) return;
    uint64_t dividend = (uint64_t)V_I64(v_regs[r1]);
    uint64_t divisor = (uint64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_U64);
    V_I64(v_regs[rd]) = (divisor == 0) ? 0 : (int64_t)(dividend % divisor);
}

// Helper for SHRU.I64.IMM8 (0x58)
__attribute__((noinline))
void espb_jit_xtensa_shru_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, uint8_t imm8) {
    if (!v_regs) return;
    uint64_t val = (uint64_t)V_I64(v_regs[r1]);
    SET_TYPE(v_regs[rd], ESPB_TYPE_U64);
    V_I64(v_regs[rd]) = (int64_t)(val >> (imm8 & 63));
}

// Forward declaration for ExecutionContext functions
extern ExecutionContext* init_execution_context(void);
extern EspbResult espb_execute_function_jit_only(EspbInstance *instance, ExecutionContext *exec_ctx, uint32_t func_idx, const Value *args, Value *results);
extern EspbResult espb_execute_function(EspbInstance *instance, ExecutionContext *exec_ctx, uint32_t func_idx, const Value *args, Value *results);

// Helper for CALL opcode (0x0A) - call local function
#define ESPB_JIT_CALL_TRACE 1
// Signature: void jit_call_espb_function_xtensa(EspbInstance* instance, uint32_t local_func_idx, Value* v_regs)
void jit_call_espb_function_xtensa(EspbInstance* instance, uint32_t local_func_idx, Value* v_regs) {
    if (!instance || !v_regs) {
        return;
    }
    
    // The compiled-JIT fast path does not need an ExecutionContext.
    // Allocate the thread-local context only for interpreter/dispatcher fallback.
    static __thread ExecutionContext* temp_exec_ctx = NULL;
    
    const EspbModule* module = instance->module;
    if (local_func_idx >= module->num_functions) return;
    
    uint32_t num_imported_funcs = module->num_imported_funcs;
    uint32_t global_func_idx = num_imported_funcs + local_func_idx;
    
    uint32_t sig_idx = module->function_signature_indices[local_func_idx];
    EspbFunctionBody* callee_body = &module->function_bodies[local_func_idx];
    const EspbFuncSignature* sig = &module->signatures[sig_idx];
    uint8_t num_args = sig->num_params;
    
    // FAST PATH: if HOT function is JIT-compiled, call directly
    if (callee_body->is_jit_compiled && callee_body->jit_code != NULL) {
        // ESP_LOGI(TAG, "[CALL] FAST PATH: func_idx=%u is JIT-compiled", (unsigned)local_func_idx);
        typedef void (*JitFunc)(EspbInstance*, Value*);
        JitFunc jit_func = (JitFunc)callee_body->jit_code;
        
        const uint16_t declared_regs = callee_body->header.num_virtual_regs;
        const uint16_t max_used = (uint16_t)callee_body->header.max_reg_used + 1u;
        uint16_t needed_regs = declared_regs;
        if (needed_regs == 0 || needed_regs > 256) needed_regs = 256;
        if (max_used > needed_regs) needed_regs = max_used;

        // Size the callee frame from declared and actually referenced virtual registers.
        // max_reg_used covers translator temporaries even when num_virtual_regs is smaller.

        Value *callee_regs = (Value*)alloca((size_t)needed_regs * sizeof(Value));
        if (!callee_regs) goto slow_path;

        uint16_t zero_regs = needed_regs;
        if (zero_regs < num_args) zero_regs = num_args;
        if (zero_regs == 0) zero_regs = 1;

        // Argument registers are overwritten by the copy below; clear only the unused tail.
        if (zero_regs > num_args) {
            memset(callee_regs + num_args, 0,
                   (size_t)(zero_regs - num_args) * sizeof(Value));
        }

        // Copy arguments from caller's v_regs to callee_regs
        for (uint8_t i = 0; i < num_args; i++) {
            callee_regs[i] = v_regs[i];
        }

#if defined(ESPB_JIT_CALL_TRACE) && ESPB_JIT_CALL_TRACE
        static uint32_t debug_call_logs = 0;
        const bool trace_call = (instance != NULL && instance->module != NULL &&
                                 debug_call_logs < 100u);
        if (trace_call) {
            debug_call_logs++;
            ESP_LOGI(TAG, "[jit-call-debug] enter local=%u args=%u vregs=%p cregs=%p s0=0x%08x%08x s1=0x%08x%08x s2=0x%08x%08x s3=0x%08x%08x",
                     (unsigned)local_func_idx, (unsigned)num_args,
                     (const void *)v_regs, (const void *)callee_regs,
                     (unsigned)V_U32(v_regs[0]), (unsigned)(V_U64(v_regs[0]) >> 32),
                     (unsigned)V_U32(v_regs[1]), (unsigned)(V_U64(v_regs[1]) >> 32),
                     (unsigned)V_U32(v_regs[2]), (unsigned)(V_U64(v_regs[2]) >> 32),
                     (unsigned)V_U32(v_regs[3]), (unsigned)(V_U64(v_regs[3]) >> 32));
        }
#endif

        {
            extern uint32_t g_xt_i64_trace[136];
            memset(g_xt_i64_trace, 0, sizeof(g_xt_i64_trace));
        }
        jit_func(instance, callee_regs);
#if defined(ESPB_JIT_CALL_TRACE) && ESPB_JIT_CALL_TRACE
        if (trace_call && (local_func_idx == 4u || local_func_idx == 5u)) {
            extern uint32_t g_xt_i64_trace[136];
            for (uint32_t row = 0; row < 136u; row += 8u) {
                ESP_LOGI(TAG, "[XT-TRACE] f5 %02u: %08x %08x %08x %08x %08x %08x %08x %08x",
                         (unsigned)row,
                         (unsigned)g_xt_i64_trace[row], (unsigned)g_xt_i64_trace[row+1u],
                         (unsigned)g_xt_i64_trace[row+2u], (unsigned)g_xt_i64_trace[row+3u],
                         (unsigned)g_xt_i64_trace[row+4u], (unsigned)g_xt_i64_trace[row+5u],
                         (unsigned)g_xt_i64_trace[row+6u], (unsigned)g_xt_i64_trace[row+7u]);
            }
        }
#endif

#if defined(ESPB_JIT_CALL_TRACE) && ESPB_JIT_CALL_TRACE
        if (trace_call) {
            ESP_LOGI(TAG, "[jit-call-debug] return local=%u result0=0x%016llx",
                     (unsigned)local_func_idx,
                     sig->num_returns ? (unsigned long long)V_I64(callee_regs[0]) : 0ull);
        }
#endif

        // Copy return value back
        if (sig->num_returns > 0) {
            // ESP_LOGI(TAG, "[CALL] FAST callee_regs[0].i64=%lld -> v_regs[0]", (long long)V_I64(callee_regs[0]));
            v_regs[0] = callee_regs[0];
        }
        return;
    }
    
slow_path:
    // SLOW PATH: function not JIT-compiled, use dispatcher (respects HOT flag)
    ;
    if (!temp_exec_ctx) {
        temp_exec_ctx = init_execution_context();
        if (!temp_exec_ctx) {
            ESP_LOGE(TAG, "Failed to create ExecutionContext for CALL");
            return;
        }
    }
    Value args[8];
    for (uint8_t i = 0; i < num_args && i < 8; i++) {
        args[i] = v_regs[i];
    }
    
    Value result;
    // Use espb_execute_function which respects HOT flag - non-HOT functions 
    // will be executed via interpreter, HOT functions will be JIT-compiled
    EspbResult call_res = espb_execute_function(instance, temp_exec_ctx, global_func_idx, args, &result);
    if (call_res != ESPB_OK) {
        memset(&result, 0, sizeof(result));
    }
    
    if (sig->num_returns > 0) {
        v_regs[0] = result;
    }
}

// ===== I64 arithmetic helpers (called from JIT code) =====
__attribute__((noinline))
uint64_t jit_helper_divu64(uint64_t a, uint64_t b) {
    if (b == 0) return 0;  // Division by zero returns 0
    return a / b;
}

__attribute__((noinline))
int64_t jit_helper_divs64(int64_t a, int64_t b) {
    if (b == 0) return 0;  // Division by zero returns 0
    if (a == INT64_MIN && b == -1) return INT64_MIN;  // Overflow case
    return a / b;
}

__attribute__((noinline))
uint64_t jit_helper_remu64(uint64_t a, uint64_t b) {
    if (b == 0) return 0;  // Modulo by zero returns 0
    return a % b;
}

__attribute__((noinline))
int64_t jit_helper_rems64(int64_t a, int64_t b) {
    if (b == 0) return 0;  // Modulo by zero returns 0
    if (a == INT64_MIN && b == -1) return 0;  // Overflow case
    return a % b;
}

__attribute__((noinline))
uint64_t jit_helper_mulu64(uint64_t a, uint64_t b) {
    return a * b;
}

__attribute__((noinline))
uint64_t jit_helper_addu64(uint64_t a, uint64_t b) {
    return a + b;
}

// NOTE: SUB.I64 (0x31) is now generated inline in the Xtensa JIT fast-path.
// Keep this helper for reference/fallback during bring-up, but it is not used by default.
__attribute__((noinline, unused))
uint64_t jit_helper_subu64(uint64_t a, uint64_t b) {
    return a - b;
}

// ===== I32 division and remainder helpers (called from JIT code) =====
__attribute__((noinline))
uint32_t jit_helper_divs32(uint32_t a, uint32_t b) {
    // Signed division
    if (b == 0) return 0;  // Match interpreter behavior on div-by-zero
    return (uint32_t)((int32_t)a / (int32_t)b);
}

__attribute__((noinline))
uint32_t jit_helper_divu32(uint32_t a, uint32_t b) {
    // Unsigned division
    if (b == 0) return 0;  // Match interpreter behavior on div-by-zero
    return a / b;
}

__attribute__((noinline))
uint32_t jit_helper_rems32(uint32_t a, uint32_t b) {
    // Signed remainder
    if (b == 0) return 0;  // Match interpreter behavior on div-by-zero
    return (uint32_t)((int32_t)a % (int32_t)b);
}

__attribute__((noinline))
uint32_t jit_helper_remu32(uint32_t a, uint32_t b) {
    // Unsigned remainder
    if (b == 0) return 0;  // Match interpreter behavior on div-by-zero
    return a % b;
}

// ===== I64 shift helpers (called from JIT code) =====
// NOTE: Second argument is uint64_t to match the ABI of other i64 helpers,
// but only the low 6 bits are used for the shift amount.
__attribute__((noinline))
int64_t jit_helper_shr64(int64_t a, uint64_t shift) {
    // Arithmetic shift right (sign-extending)
    return a >> (shift & 63);
}

__attribute__((noinline))
uint64_t jit_helper_ushr64(uint64_t a, uint64_t shift) {
    // Logical shift right (zero-extending)
    return a >> (shift & 63);
}

__attribute__((noinline))
int64_t jit_helper_shl64(int64_t a, uint64_t shift) {
    // Shift left. Do it via uint64_t to avoid UB on signed left shift.
    uint64_t u = (uint64_t)a;
    u <<= (shift & 63);
    return (int64_t)u;
}

// ===== F32<->F64 helpers (bits-preserving ABI) =====
__attribute__((noinline))
uint64_t jit_helper_fpromote_f32_to_f64_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    double d = (double)f;
    uint64_t out;
    memcpy(&out, &d, sizeof(out));
    return out;
}

__attribute__((noinline))
uint32_t jit_helper_fpround_f64_to_f32_bits(uint64_t f64_bits) {
    double d;
    memcpy(&d, &f64_bits, sizeof(d));
    float f = (float)d;
    uint32_t out;
    memcpy(&out, &f, sizeof(out));
    return out;
}

// ===== F32 arithmetic helpers (operate on raw IEEE754 bits) =====
__attribute__((noinline))
uint32_t jit_helper_fadd_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    printf("[F32H] jit_helper_fadd_f32_bits: a_bits=%08x b_bits=%08x\n", a_bits, b_bits);
    r = a + b;
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
uint32_t jit_helper_fsub_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    printf("[F32H] jit_helper_fsub_f32_bits: a_bits=%08x b_bits=%08x\n", a_bits, b_bits);
    r = a - b;
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
uint32_t jit_helper_fmul_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    printf("[F32H] jit_helper_fmul_f32_bits: a_bits=%08x b_bits=%08x\n", a_bits, b_bits);
    r = a * b;
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
uint32_t jit_helper_fdiv_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    printf("[F32H] jit_helper_fdiv_f32_bits: a_bits=%08x b_bits=%08x\n", a_bits, b_bits);
    r = a / b;
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
uint32_t jit_helper_fmin_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    r = fminf(a, b);
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
uint32_t jit_helper_fmax_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    r = fmaxf(a, b);
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
uint32_t jit_helper_fabs_f32_bits(uint32_t a_bits) {
    float a, r;
    memcpy(&a, &a_bits, sizeof(a));
    r = fabsf(a);
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
uint32_t jit_helper_fsqrt_f32_bits(uint32_t a_bits) {
    float a, r;
    memcpy(&a, &a_bits, sizeof(a));
    r = sqrtf(a);
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

// ===== CVT helpers (conversion between int and float types) =====
__attribute__((noinline))
uint64_t jit_helper_cvt_u32_f64_bits(uint32_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

__attribute__((noinline))
uint64_t jit_helper_cvt_u64_f64_bits(uint64_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

__attribute__((noinline))
uint64_t jit_helper_cvt_i64_f64_bits(uint64_t val) {
    double d = (double)(int64_t)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

__attribute__((noinline))
uint64_t jit_helper_cvt_i32_f64_bits(int32_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

__attribute__((noinline))
uint64_t jit_helper_cvt_f64_u64(uint64_t f64_bits) {
    double d;
    memcpy(&d, &f64_bits, sizeof(d));
    if (d < 0.0 || d != d) return 0;  // Negative or NaN
    if (d >= (double)UINT64_MAX) return UINT64_MAX;
    return (uint64_t)d;
}

__attribute__((noinline))
uint32_t jit_helper_cvt_f64_u32(uint64_t f64_bits) {
    double d;
    memcpy(&d, &f64_bits, sizeof(d));
    if (d < 0.0 || d != d) return 0u;
    if (d >= (double)UINT32_MAX) return UINT32_MAX;
    return (uint32_t)d;
}

__attribute__((noinline))
int64_t jit_helper_cvt_f64_i64(uint64_t f64_bits) {
    double d;
    memcpy(&d, &f64_bits, sizeof(d));
    if (d != d) return 0;  // NaN
    if (d >= (double)INT64_MAX) return INT64_MAX;
    if (d <= (double)INT64_MIN) return INT64_MIN;
    return (int64_t)d;
}

// U32 -> F32: returns float bits as uint32_t
__attribute__((noinline))
uint32_t jit_helper_cvt_u32_f32_bits(uint32_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// I32 -> F32: returns float bits as uint32_t
__attribute__((noinline))
uint32_t jit_helper_cvt_i32_f32_bits(int32_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// I64 -> F32: returns float bits as uint32_t
__attribute__((noinline))
uint32_t jit_helper_cvt_i64_f32_bits(int64_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// U64 -> F32: returns float bits as uint32_t
__attribute__((noinline))
uint32_t jit_helper_cvt_u64_f32_bits(uint64_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// F32 (raw bits) -> U32
__attribute__((noinline))
uint32_t jit_helper_cvt_f32_u32_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    if (f < 0.0f || f != f) return 0u;
    if (f >= (float)UINT32_MAX) return UINT32_MAX;
    return (uint32_t)f;
}

// F32 (raw bits) -> U64
__attribute__((noinline))
uint64_t jit_helper_cvt_f32_u64_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    if (f < 0.0f || f != f) return 0u;
    if (f >= (float)UINT64_MAX) return UINT64_MAX;
    return (uint64_t)f;
}

// F32 (raw bits) -> I32
__attribute__((noinline))
int32_t jit_helper_cvt_f32_i32_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    if (f != f) return 0;
    if (f >= (float)INT32_MAX) return INT32_MAX;
    if (f <= (float)INT32_MIN) return INT32_MIN;
    return (int32_t)f;
}

// F32 (raw bits) -> I64
__attribute__((noinline))
int64_t jit_helper_cvt_f32_i64_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    if (f != f) return 0;
    if (f >= (float)INT64_MAX) return INT64_MAX;
    if (f <= (float)INT64_MIN) return INT64_MIN;
    return (int64_t)f;
}

// ===== F64 arithmetic helpers (operate on raw IEEE-754 bits) =====
// We pass/return u64 in integer registers to avoid hard-float ABI issues on Xtensa.
__attribute__((noinline))
uint64_t jit_helper_fadd_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = a + b;
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
uint64_t jit_helper_fsub_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = a - b;
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
uint64_t jit_helper_fmul_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = a * b;
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
uint64_t jit_helper_fdiv_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = a / b;
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
uint64_t jit_helper_fabs_f64_bits(uint64_t a_bits) {
    // Use fabs() to force proper ABI handling like fsqrt
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    double r = fabs(a);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r_bits));
    return r_bits;
}

// Helper that does fabs AND stores result directly to v_regs
__attribute__((noinline))
void jit_helper_fabs_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs) {
    uint64_t a_bits = v_regs[rs];
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    double r = fabs(a);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r_bits));
#if ESPB_JIT_DEBUG_OPTOCODES
    ESP_LOGI(TAG, "[ABS.F64] v_regs=%p rd=%d rs=%d in=%.6f out=%.6f", v_regs, rd, rs, a, r);
#endif
    v_regs[rd] = r_bits;
#if ESPB_JIT_DEBUG_OPTOCODES
    ESP_LOGI(TAG, "[ABS.F64] v_regs[%d]=0x%08X%08X (%.6f)", rd, (unsigned)(v_regs[rd]>>32), (unsigned)v_regs[rd], r);
#endif
}

// Debug helper to check v_regs[rd] value - called from JIT after restore
__attribute__((noinline))
void jit_debug_check_vreg(uint64_t* v_regs, uint8_t rd) {
    uint64_t val = v_regs[rd];
    double d;
    memcpy(&d, &val, sizeof(d));
#if ESPB_JIT_DEBUG_OPTOCODES
    ESP_LOGI(TAG, "[DEBUG] AFTER_RESTORE v_regs=%p v_regs[%d]=0x%08X%08X (%.6f)", 
             v_regs, rd, (unsigned)(val>>32), (unsigned)val, d);
#else
    (void)v_regs;
    (void)rd;
    (void)val;
    (void)d;
#endif
}

// Helper that does fmin AND stores result directly to v_regs
__attribute__((noinline))
void jit_helper_fmin_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    uint64_t a_bits = v_regs[rs1];
    uint64_t b_bits = v_regs[rs2];
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = fmin(a, b);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r_bits));
#if ESPB_JIT_DEBUG_OPTOCODES
    ESP_LOGI(TAG, "[MIN.F64] v_regs=%p rd=%d rs1=%d rs2=%d in1=%.6f in2=%.6f out=%.6f", v_regs, rd, rs1, rs2, a, b, r);
#endif
    v_regs[rd] = r_bits;
}

// Helper that does fmax AND stores result directly to v_regs
__attribute__((noinline))
void jit_helper_fmax_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs1, uint8_t rs2) {
    uint64_t a_bits = v_regs[rs1];
    uint64_t b_bits = v_regs[rs2];
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = fmax(a, b);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r_bits));
#if ESPB_JIT_DEBUG_OPTOCODES
    ESP_LOGI(TAG, "[MAX.F64] v_regs=%p rd=%d rs1=%d rs2=%d in1=%.6f in2=%.6f out=%.6f", v_regs, rd, rs1, rs2, a, b, r);
#endif
    v_regs[rd] = r_bits;
}

__attribute__((noinline))
uint64_t jit_helper_fsqrt_f64_bits(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    double r = sqrt(a);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r_bits));
    return r_bits;
}

__attribute__((noinline))
uint64_t jit_helper_fmin_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    // Use fmin() for proper ABI handling
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = fmin(a, b);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r_bits));
    return r_bits;
}

__attribute__((noinline))
uint64_t jit_helper_fmax_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    // Use fmax() for proper ABI handling
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = fmax(a, b);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r_bits));
    return r_bits;
}

__attribute__((noinline))
int32_t jit_helper_cvt_f64_i32_bits(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int32_t)a;
}

// ===== Xtensa Register Allocation =====
// s1 (a9): instance pointer
// s2 (a10): v_regs base pointer  
// Callee-saved: a12-a15 (if needed)
// Caller-saved: a2-a7 (arguments), a8 (scratch), a11 (scratch)

/* 64x64 -> 64 multiply for the SSA backend (args in a10/a11, a12/a13;
   result in a10/a11). */
__attribute__((noinline))
uint64_t jit_helper_mul64(uint64_t a, uint64_t b) {
    return a * b;
}

/* 64-bit ordered comparison for the SSA backend (args in a10-a13, pred in
   a14; result in a10). pred: 0=lts 1=gts 2=les 3=ges 4=ltu 5=gtu 6=leu 7=geu. */
__attribute__((noinline))
uint32_t jit_xtensa_cmp_i64_ordered(uint32_t a_lo, uint32_t a_hi,
                                    uint32_t b_lo, uint32_t b_hi,
                                    uint32_t pred) {
    const int64_t sa = (int64_t)(((uint64_t)a_hi << 32) | a_lo);
    const int64_t sb = (int64_t)(((uint64_t)b_hi << 32) | b_lo);
    const uint64_t ua = ((uint64_t)a_hi << 32) | a_lo;
    const uint64_t ub = ((uint64_t)b_hi << 32) | b_lo;
    switch (pred) {
        case 0u: return (uint32_t)(sa < sb);
        case 1u: return (uint32_t)(sa > sb);
        case 2u: return (uint32_t)(sa <= sb);
        case 3u: return (uint32_t)(sa >= sb);
        case 4u: return (uint32_t)(ua < ub);
        case 5u: return (uint32_t)(ua > ub);
        case 6u: return (uint32_t)(ua <= ub);
        default: return (uint32_t)(ua >= ub);
    }
}
