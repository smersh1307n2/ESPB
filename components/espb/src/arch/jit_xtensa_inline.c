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
// Xtensa JIT with inline code generation (no ops-trampoline)

// Verbose per-opcode diagnostics for Xtensa inline JIT.
// Must be disabled by default because it pollutes application output/tests.
#ifndef ESPB_JIT_DEBUG_OPTOCODES
#define ESPB_JIT_DEBUG_OPTOCODES 0
#endif

// General Xtensa JIT debug logging (for verbose build-time logs).
#ifndef ESPB_JIT_DEBUG
#define ESPB_JIT_DEBUG 0
#endif

/* Temporary QEMU-only CALL boundary trace; disabled in normal builds. */
#ifndef ESPB_JIT_CALL_TRACE
#define ESPB_JIT_CALL_TRACE 1
#endif

#if ESPB_JIT_DEBUG
#define JIT_LOGI ESP_LOGI
#define JIT_LOGW ESP_LOGW
#define JIT_LOGD ESP_LOGD
#else
#define JIT_LOGI(tag, fmt, ...) ((void)0)
#define JIT_LOGW(tag, fmt, ...) ((void)0)
#define JIT_LOGD(tag, fmt, ...) ((void)0)
#endif

// Print which ESPB opcodes are used by the function ("[opc-prof]" histogram).
// Toggle locally while implementing missing opcodes.
#ifndef ESPB_JIT_DUMP_USED_OPCODES
#define ESPB_JIT_DUMP_USED_OPCODES 0
#endif

// Based on RISC-V JIT architecture

#include "espb_jit.h"
#include "espb_jit_analysis.h"
#include "espb_jit_opcode_info.h"
#include "espb_jit_ir.h"
#include "jit_xtensa_ssa_alloc.h"
#include "espb_interpreter_common_types.h"
#include "espb_jit_dispatcher.h"
#include "espb_jit_import_call.h"
#include "espb_jit_globals.h"
#include "espb_jit_helpers.h"
#include "espb_jit_indirect_ptr.h"
#include "espb_runtime_alloca.h"
#include "espb_heap_manager.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "esp_log.h"
#include "espb_exec_memory.h"
#include "esp_rom_sys.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <math.h>

static const char* TAG = "espb_jit_xtensa_inline";

/* Execution-boundary context used only to recover a damaged legacy CALL ABI arg. */
extern EspbInstance *espb_jit_get_active_instance(void);
extern Value *espb_jit_get_active_vregs(void);
extern Value *espb_jit_set_active_vregs(Value *v_regs);

// TEMP diagnostic: report taken backward branches from generated Xtensa code.
// Disabled after isolating the control-flow issue.
#ifndef ESPB_JIT_TRACE_BACKEDGES
#define ESPB_JIT_TRACE_BACKEDGES 0
#endif
#if ESPB_JIT_TRACE_BACKEDGES
static volatile uint32_t s_jit_backedge_count;
static void jit_xtensa_trace_backedge(uint32_t source_bc, uint32_t target_bc, uint32_t opcode)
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
static void espb_jit_xtensa_store_i64(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_store_i32(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_store_i16(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_store_i8(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_store_bool(Value* v_regs, uint8_t rs, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_load_i32(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_load_i64(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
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
static void jit_helper_heap_free(EspbInstance* instance, void* ptr) {
    if (!instance || !ptr) return;
    espb_heap_free(instance, ptr);
}

static void espb_jit_xtensa_load_i8_s(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_load_i8_u(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_load_i16_s(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_load_i16_u(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_load_bool(Value* v_regs, uint8_t rd, uint8_t ra, int32_t offset) {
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
static void espb_jit_xtensa_sext_i8_i32(Value* v_regs, uint8_t rd, uint8_t rs) {
    if (!v_regs) return;
    SET_TYPE(v_regs[rd], ESPB_TYPE_I32);
    V_I32(v_regs[rd]) = (int8_t)V_I32(v_regs[rs]);
}

// ===== Atomic operation helpers for Xtensa JIT =====
// Use wrapper functions to ensure correct ABI for JIT calls

// I32 Atomics - thin wrappers for correct ABI
__attribute__((noinline))
static uint32_t jit_xtensa_atomic_fetch_add_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_add((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static uint32_t jit_xtensa_atomic_fetch_sub_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_sub((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static uint32_t jit_xtensa_atomic_fetch_and_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_and((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static uint32_t jit_xtensa_atomic_fetch_or_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_or((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static uint32_t jit_xtensa_atomic_fetch_xor_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_xor((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static uint32_t jit_xtensa_atomic_exchange_4(volatile void* ptr, uint32_t val) {
    return __atomic_exchange_n((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static bool jit_xtensa_atomic_compare_exchange_4(volatile void* ptr, uint32_t* expected, uint32_t desired) {
    return __atomic_compare_exchange_n((volatile uint32_t*)ptr, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static uint32_t jit_xtensa_atomic_load_4(volatile void* ptr) {
    return __atomic_load_n((volatile uint32_t*)ptr, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static void jit_xtensa_atomic_store_4(volatile void* ptr, uint32_t val) {
    __atomic_store_n((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}

// I64 atomic helpers publish their old value through Value[] memory.
// Avoid relying on the target toolchain's 64-bit C return-register convention
// across CALL8: the generated caller passes the destination explicitly.
__attribute__((noinline))
static void jit_xtensa_atomic_fetch_add_8_out(volatile void* ptr, uint64_t val,
                                               uint64_t* out) {
    const uint64_t old_value = __atomic_fetch_add(
        (volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
    ESP_LOGI(TAG, "[JIT-ATOMIC64-ADD] ptr=%p add=0x%016llx old=0x%016llx new=0x%016llx out=%p",
             (void*)ptr, (unsigned long long)val,
             (unsigned long long)old_value,
             (unsigned long long)(old_value + val), (void*)out);
    *out = old_value;
}

__attribute__((noinline))
static void jit_xtensa_atomic_fetch_sub_8_out(volatile void* ptr, uint64_t val,
                                               uint64_t* out) {
    const uint64_t old_value = __atomic_fetch_sub(
        (volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
    ESP_LOGI(TAG, "[JIT-ATOMIC64-SUB] ptr=%p sub=0x%016llx old=0x%016llx new=0x%016llx out=%p",
             (void*)ptr, (unsigned long long)val,
             (unsigned long long)old_value,
             (unsigned long long)(old_value - val), (void*)out);
    *out = old_value;
}

__attribute__((noinline))
static void jit_xtensa_atomic_fetch_and_8_out(volatile void* ptr, uint64_t val,
                                               uint64_t* out) {
    *out = __atomic_fetch_and((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static void jit_xtensa_atomic_fetch_or_8_out(volatile void* ptr, uint64_t val,
                                              uint64_t* out) {
    *out = __atomic_fetch_or((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static void jit_xtensa_atomic_fetch_xor_8_out(volatile void* ptr, uint64_t val,
                                               uint64_t* out) {
    *out = __atomic_fetch_xor((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static void jit_xtensa_atomic_exchange_8_out(volatile void* ptr, uint64_t val,
                                              uint64_t* out) {
    *out = __atomic_exchange_n((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static bool jit_xtensa_atomic_compare_exchange_8(volatile void* ptr, uint64_t* expected, uint64_t desired) {
    return __atomic_compare_exchange_n((volatile uint64_t*)ptr, expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static void jit_xtensa_atomic_load_8_out(volatile void* ptr, uint64_t* out) {
    *out = __atomic_load_n((volatile uint64_t*)ptr, __ATOMIC_SEQ_CST);
}

__attribute__((noinline))
static void jit_xtensa_atomic_store_8(volatile void* ptr, uint64_t val) {
    __atomic_store_n((volatile uint64_t*)ptr, val, __ATOMIC_SEQ_CST);
}

// Atomic fence
__attribute__((noinline))
static void jit_helper_atomic_fence(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

// ===== Extended opcode helpers (shared with RISC-V semantics) =====
__attribute__((noinline))
static EspbResult jit_helper_memory_init(EspbInstance *instance, uint32_t data_seg_idx,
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
static EspbResult jit_helper_data_drop(EspbInstance *instance, uint32_t data_seg_idx) {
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
static uint32_t jit_helper_table_size(EspbInstance* instance) {
    if (!instance) return 0;
    return instance->table_size;
}

__attribute__((noinline))
static uint32_t jit_helper_table_get(EspbInstance* instance, uint32_t table_idx, uint32_t index) {
    (void)table_idx;
    if (!instance || !instance->table_data || index >= instance->table_size) return 0;
    return (uint32_t)(uintptr_t)instance->table_data[index];
}

__attribute__((noinline))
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

__attribute__((noinline))
static void jit_helper_table_copy(EspbInstance* instance, uint32_t dst_table_idx, uint32_t src_table_idx,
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
static void jit_helper_table_fill(EspbInstance* instance, uint32_t table_idx, uint32_t start_index,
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
static void jit_helper_table_set(EspbInstance* instance, uint32_t table_idx, uint32_t index, uint32_t value) {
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
static void espb_jit_xtensa_cmp_i32(Value* v_regs, uint8_t opcode, uint8_t rd, uint8_t r1, uint8_t r2) {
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
static void espb_jit_xtensa_cmp_i64(Value* v_regs, uint8_t opcode, uint8_t rd, uint8_t r1, uint8_t r2) {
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
static uint32_t jit_helper_cmp_eq_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a == b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ne_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a != b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_lt_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a < b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_gt_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a > b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_le_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a <= b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ge_f32(uint32_t a_bits, uint32_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a >= b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_eq_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a == b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ne_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a != b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_lt_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a < b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_gt_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a > b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_le_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a <= b) ? 1u : 0u;
}

__attribute__((noinline))
static uint32_t jit_helper_cmp_ge_f64(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    return (a >= b) ? 1u : 0u;
}

// Helper for SELECT operations (0xBE, 0xBF, 0xD4, 0xD5, 0xD6)
// Rd = Rcond ? Rtrue : Rfalse
__attribute__((noinline))
static void espb_jit_xtensa_select(Value* v_regs, uint8_t rd, uint8_t r_cond, uint8_t r_true, uint8_t r_false) {
    if (!v_regs) return;
    bool condition = (V_I32(v_regs[r_cond]) != 0);
    v_regs[rd] = condition ? v_regs[r_true] : v_regs[r_false];
}

// Helper for SUB.I64.IMM8 (0x51)
// Using helper avoids subtle Xtensa windowed-ABI issues with 64-bit args/returns.
__attribute__((noinline))
static void espb_jit_xtensa_sub_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8) {
    if (!v_regs) return;
    int64_t val = V_I64(v_regs[r1]);
    int64_t subtrahend = (int64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = val - subtrahend;
}

// Helper for MUL.I64.IMM8 (0x52)
// Using helper avoids subtle Xtensa windowed-ABI issues with 64-bit args/returns.
__attribute__((noinline))
static void espb_jit_xtensa_mul_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8) {
    if (!v_regs) return;
    int64_t val = V_I64(v_regs[r1]);
    int64_t multiplier = (int64_t)imm8;
    const int64_t result = val * multiplier;
    ESP_LOGI(TAG, "[JIT-I64-IMM8-MUL] vregs=%p rd=%u r1=%u input=0x%016llx imm=%d result=0x%016llx",
             (void*)v_regs, (unsigned)rd, (unsigned)r1,
             (unsigned long long)(uint64_t)val, (int)imm8,
             (unsigned long long)(uint64_t)result);
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = result;
}

// Helpers for I64 IMM8 div/rem ops (0x53-0x56)
// Using helpers avoids subtle Xtensa windowed-ABI issues with 64-bit args/returns.
__attribute__((noinline))
static void espb_jit_xtensa_divs_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8) {
    if (!v_regs) return;
    int64_t dividend = V_I64(v_regs[r1]);
    int64_t divisor = (int64_t)imm8;
    const int64_t result = (divisor == 0) ? 0 : (dividend / divisor);
    ESP_LOGI(TAG, "[I64-IMM8] divs r1=%u rd=%u imm=%d dividend=%lld result=%lld",
             (unsigned)r1, (unsigned)rd, (int)imm8,
             (long long)dividend, (long long)result);
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = result;
    if (rd == 2u && r1 == 1u && imm8 == -10) {
        ESP_LOGI(TAG, "[I64-DIV-STORED] v2=%lld hi=0x%08lx",
                 (long long)V_I64(v_regs[2]),
                 (unsigned long)((uint64_t)V_I64(v_regs[2]) >> 32));
    }
}

__attribute__((noinline))
static void espb_jit_xtensa_divu_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, uint8_t imm8) {
    if (!v_regs) return;
    uint64_t dividend = (uint64_t)V_I64(v_regs[r1]);
    uint64_t divisor = (uint64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_U64);
    V_I64(v_regs[rd]) = (divisor == 0) ? 0 : (int64_t)(dividend / divisor);
}

__attribute__((noinline))
static void espb_jit_xtensa_rems_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, int8_t imm8) {
    if (!v_regs) return;
    int64_t dividend = V_I64(v_regs[r1]);
    int64_t divisor = (int64_t)imm8;
    const int64_t result = (divisor == 0) ? 0 : (dividend % divisor);
    if (rd == 1u && r1 == 1u && imm8 == 13) {
        ESP_LOGI(TAG, "[I64-REM-BEFORE] v2=%lld hi=0x%08lx",
                 (long long)V_I64(v_regs[2]),
                 (unsigned long)((uint64_t)V_I64(v_regs[2]) >> 32));
    }
    ESP_LOGI(TAG, "[I64-IMM8] rems r1=%u rd=%u imm=%d dividend=%lld result=%lld",
             (unsigned)r1, (unsigned)rd, (int)imm8,
             (long long)dividend, (long long)result);
    SET_TYPE(v_regs[rd], ESPB_TYPE_I64);
    V_I64(v_regs[rd]) = result;
    if (rd == 1u && r1 == 1u && imm8 == 13) {
        ESP_LOGI(TAG, "[I64-REM-AFTER] v1=%lld v2=%lld hi2=0x%08lx",
                 (long long)V_I64(v_regs[1]),
                 (long long)V_I64(v_regs[2]),
                 (unsigned long)((uint64_t)V_I64(v_regs[2]) >> 32));
    }
}

__attribute__((noinline))
static void espb_jit_xtensa_remu_i64_imm8(Value* v_regs, uint8_t rd, uint8_t r1, uint8_t imm8) {
    if (!v_regs) return;
    uint64_t dividend = (uint64_t)V_I64(v_regs[r1]);
    uint64_t divisor = (uint64_t)imm8;
    SET_TYPE(v_regs[rd], ESPB_TYPE_U64);
    V_I64(v_regs[rd]) = (divisor == 0) ? 0 : (int64_t)(dividend % divisor);
}

// Forward declaration for ExecutionContext functions
extern ExecutionContext* init_execution_context(void);
extern EspbResult espb_execute_function_jit_only(EspbInstance *instance, ExecutionContext *exec_ctx, uint32_t func_idx, const Value *args, Value *results);
extern EspbResult espb_execute_function(EspbInstance *instance, ExecutionContext *exec_ctx, uint32_t func_idx, const Value *args, Value *results);
extern EspbResult espb_call_function(EspbInstance *instance, ExecutionContext *exec_ctx, uint32_t func_idx, const Value *args, Value *results);

// Helper for CALL opcode (0x0A) - call local function
// Signature: void jit_call_espb_function_xtensa(instance, local_func_idx, v_regs, instance_slot, v_regs_slot)
__attribute__((noinline))
static void jit_call_espb_function_xtensa(EspbInstance* instance, uint32_t local_func_idx,
                                                  Value* v_regs,
                                                  EspbInstance **instance_slot,
                                                  Value **v_regs_slot) {
    static __thread uint32_t debug_raw_call_logs = 0;
    if (debug_raw_call_logs < 32u) {
        ++debug_raw_call_logs;
        ESP_LOGI(TAG, "[XTENSA-CALL-RAW] instance=%p local=%u vregs=%p instance_slot=%p vregs_slot=%p",
                 (void *)instance, (unsigned)local_func_idx, (void *)v_regs,
                 (void *)instance_slot, (void *)v_regs_slot);
    }
    /*
     * A local CALL is still inside the current JIT invocation. Its instance
     * must match the thread-local active instance; range-only validation is
     * insufficient because a corrupted, unaligned pointer can still fall
     * inside DRAM and fault when instance->module is read.
     */
    EspbInstance *active_instance = espb_jit_get_active_instance();
    static __thread uint32_t debug_context_recoveries = 0;
    const bool instance_aligned =
        instance && (((uintptr_t)instance & (_Alignof(EspbInstance) - 1u)) == 0u);
    const bool instance_in_memory = instance_aligned &&
        (esp_ptr_in_dram(instance) || esp_ptr_external_ram(instance));
    if (active_instance && instance != active_instance &&
        (esp_ptr_in_dram(active_instance) || esp_ptr_external_ram(active_instance)) &&
        active_instance->module) {
        if (debug_context_recoveries < 32u) {
            ++debug_context_recoveries;
            ESP_LOGW(TAG, "[XTENSA-CALL-CONTEXT-MISMATCH] supplied=%p active=%p aligned=%u in_memory=%u local=%u slot=%p",
                     (void *)instance, (void *)active_instance,
                     (unsigned)instance_aligned, (unsigned)instance_in_memory,
                     (unsigned)local_func_idx, (void *)instance_slot);
        }
        instance = active_instance;
    }
    bool instance_address_valid = instance &&
        (((uintptr_t)instance & (_Alignof(EspbInstance) - 1u)) == 0u) &&
        (esp_ptr_in_dram(instance) || esp_ptr_external_ram(instance));
    if (instance_address_valid && instance_slot) {
        *instance_slot = instance;
    }
    Value *active_vregs = espb_jit_get_active_vregs();
    if (active_vregs && active_vregs != v_regs) {
        ESP_LOGW(TAG, "[XTENSA-CALL-VREGS-RECOVER] supplied=%p active=%p local=%u",
                 (void *)v_regs, (void *)active_vregs,
                 (unsigned)local_func_idx);
        v_regs = active_vregs;
    }
    if (v_regs_slot && v_regs) {
        *v_regs_slot = v_regs;
    }
    if (!instance_address_valid || !v_regs || !instance->module) {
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
    static __thread uint32_t debug_call_entry_logs = 0;
    const bool trace_call_entry =
        ((module->num_functions == 12u &&
          (local_func_idx == 7u || local_func_idx == 8u)) ||
         (module->num_functions == 3u && local_func_idx <= 2u)) &&
        debug_call_entry_logs < 64u;
    if (trace_call_entry) {
        ++debug_call_entry_logs;
        ESP_LOGI(TAG, "[XTENSA-CALL-ENTER] local=%u argc=%u arg0=0x%016llx arg1=0x%016llx compiled=%u jit=%p internal=%u internal_entry=%p",
                 (unsigned)local_func_idx, (unsigned)num_args,
                 (unsigned long long)(num_args > 0u ? V_U64(v_regs[0]) : 0u),
                 (unsigned long long)(num_args > 1u ? V_U64(v_regs[1]) : 0u),
                 (unsigned)callee_body->is_jit_compiled,
                 callee_body->jit_code,
                 (unsigned)callee_body->jit_internal_abi,
                 callee_body->jit_code_internal);
    }
    
    // FAST PATH: if HOT function is JIT-compiled, call directly
    if (callee_body->is_jit_compiled && callee_body->jit_code != NULL) {
        // ESP_LOGI(TAG, "[CALL] FAST PATH: func_idx=%u is JIT-compiled", (unsigned)local_func_idx);
        typedef void (*JitFunc)(EspbInstance*, Value*);
        JitFunc jit_func = (JitFunc)callee_body->jit_code;

        /*
         * A JIT entry must live in the executable IRAM pool. A corrupted
         * pointer (observed: an emitter return address landing in
         * body->jit_code) would point into .flash.text and fault on the
         * indirect call. Validate the target; prefer the internal entry,
         * otherwise run the function in the interpreter.
         */
        const bool jit_target_valid =
            ((uintptr_t)jit_func >= 0x40080000u) &&
            ((uintptr_t)jit_func < 0x400A0000u);
        if (!jit_target_valid) {
            static __thread uint32_t debug_bad_jit_logs = 0;
            const bool internal_valid =
                callee_body->jit_code_internal != NULL &&
                (uintptr_t)callee_body->jit_code_internal >= 0x40080000u &&
                (uintptr_t)callee_body->jit_code_internal < 0x400A0000u;
            if (internal_valid) {
                if (debug_bad_jit_logs < 16u) {
                    ++debug_bad_jit_logs;
                    ESP_LOGW(TAG, "[XTENSA-CALL-BAD-JIT] local=%u jit=%p size=%u internal_entry=%p -- using internal entry",
                             (unsigned)local_func_idx, callee_body->jit_code,
                             (unsigned)callee_body->jit_code_size,
                             callee_body->jit_code_internal);
                }
                jit_func = (JitFunc)callee_body->jit_code_internal;
            } else {
                if (debug_bad_jit_logs < 16u) {
                    ++debug_bad_jit_logs;
                    ESP_LOGE(TAG, "[XTENSA-CALL-BAD-JIT] local=%u jit=%p size=%u compiled=%u internal=%p abi=%u -- interpreter fallback",
                             (unsigned)local_func_idx, callee_body->jit_code,
                             (unsigned)callee_body->jit_code_size,
                             (unsigned)callee_body->is_jit_compiled,
                             callee_body->jit_code_internal,
                             (unsigned)callee_body->jit_internal_abi);
                    if (debug_bad_jit_logs == 1u) {
                        for (uint32_t fi = 0; fi < module->num_functions; ++fi) {
                            const EspbFunctionBody *fb = &module->function_bodies[fi];
                            ESP_LOGE(TAG, "[XTENSA-CALL-BAD-JIT-MAP] func=%u jit=%p size=%u compiled=%u",
                                     (unsigned)fi, fb->jit_code,
                                     (unsigned)fb->jit_code_size,
                                     (unsigned)fb->is_jit_compiled);
                        }
                    }
                }
                goto bad_jit_interpreter;
            }
        }
        {
            static __thread uint32_t debug_jit_target_logs = 0;
            if (module->num_functions == 10u && debug_jit_target_logs < 32u) {
                ++debug_jit_target_logs;
                ESP_LOGI(TAG, "[XTENSA-CALL-TARGET] local=%u jit=%p size=%u internal=%p abi=%u",
                         (unsigned)local_func_idx, (void *)jit_func,
                         (unsigned)callee_body->jit_code_size,
                         callee_body->jit_code_internal,
                         (unsigned)callee_body->jit_internal_abi);
            }
        }

        const uint16_t declared_regs = callee_body->header.num_virtual_regs;
        const uint16_t max_used = (uint16_t)callee_body->header.max_reg_used + 1u;
        uint16_t needed_regs = declared_regs;
        static __thread uint32_t debug_local_call_prep_logs = 0;
        const bool trace_local_call =
            (module->num_functions == 7u || module->num_functions == 3u ||
             module->num_functions == 2u) &&
            local_func_idx <= 6u && debug_local_call_prep_logs < 256u;
        if (trace_local_call) {
            ++debug_local_call_prep_logs;
            ESP_LOGI(TAG, "[XTENSA-CALL-PREP] module_funcs=%u local=%u argc=%u declared=%u max_used=%u jit_compiled=%u jit=%p internal=%u",
                     (unsigned)module->num_functions, (unsigned)local_func_idx,
                     (unsigned)num_args, (unsigned)declared_regs,
                     (unsigned)max_used, (unsigned)callee_body->is_jit_compiled,
                     callee_body->jit_code, (unsigned)callee_body->jit_internal_abi);
        }
        if (needed_regs == 0 || needed_regs > 256) needed_regs = 256;
        if (max_used > needed_regs) needed_regs = max_used;
        /* The compiled SSA body may address Value[] slots beyond the
           declared register file; undersizing the alloca lets the callee
           clobber this helper's frame. */
        if (callee_body->jit_ssa_frame_regs > needed_regs)
            needed_regs = callee_body->jit_ssa_frame_regs;
        /* The callee frame must also hold every declared argument. */
        if (needed_regs < num_args) needed_regs = num_args;
        if (needed_regs == 0) needed_regs = 1;

        /*
         * Small local JIT calls are extremely frequent (e.g. nested leaf calls
         * inside a hot loop). Avoid a heap_caps_calloc/free pair on every call.
         * A bounded stack frame is naturally re-entrant: nested calls get
         * independent C frames, while unusually large virtual-register files
         * retain the heap-backed path. The JIT callee's ENTRY frame grows below
         * this helper's frame, so this scratch array remains live and stable.
         */
        enum { XTENSA_CALL_STACK_REGS = 32 };
        const bool callee_regs_heap = needed_regs > XTENSA_CALL_STACK_REGS;
        /*
         * Do not reserve the 32-Value scratch array in every helper frame.
         * Most larger callees take the heap path, and the unconditional
         * 256-byte local array needlessly deepens the Xtensa register-window
         * spill chain exactly while entering another JIT frame. Allocate the
         * small-call scratch area dynamically only on the small-call path.
         * Keep Value alignment explicit for targets whose ABI stack alignment
         * is weaker than Value's natural alignment.
         */
        Value *stack_callee_regs = NULL;
        if (!callee_regs_heap) {
            const size_t stack_bytes = (size_t)needed_regs * sizeof(Value) + 7u;
            uintptr_t stack_raw = (uintptr_t)__builtin_alloca(stack_bytes);
            stack_callee_regs = (Value*)((stack_raw + 7u) & ~(uintptr_t)7u);
        }
        Value *callee_regs = callee_regs_heap
            ? (Value*)heap_caps_calloc((size_t)needed_regs, sizeof(Value), MALLOC_CAP_8BIT)
            : stack_callee_regs;
        if (!callee_regs) goto slow_path;
        if (trace_local_call) {
            ESP_LOGI(TAG, "[XTENSA-CALL-ALLOC] local=%u needed=%u heap=%u regs=%p",
                     (unsigned)local_func_idx, (unsigned)needed_regs,
                     (unsigned)callee_regs_heap, (void *)callee_regs);
        }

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

        static __thread uint32_t debug_call_logs = 0;
        const bool trace_call = (instance != NULL && instance->module != NULL &&
                                 module->num_functions <= 12u &&
                                 local_func_idx <= 8u &&
                                 debug_call_logs < 32u);
        if (trace_call) {
            debug_call_logs++;
            ESP_LOGI(TAG, "[XTENSA-CALL-ARG] enter local=%u argc=%u arg0=0x%016llx arg1=0x%016llx jit=%p internal=%u",
                     (unsigned)local_func_idx, (unsigned)num_args,
                     (unsigned long long)(num_args > 0u ? V_U64(callee_regs[0]) : 0u),
                     (unsigned long long)(num_args > 1u ? V_U64(callee_regs[1]) : 0u),
                     (void *)jit_func, (unsigned)callee_body->jit_internal_abi);
        }

        const bool trace_local_boundary = trace_local_call;
        if (trace_local_boundary) {
            ESP_LOGI(TAG, "[XTENSA-CALL-DISPATCH] module_funcs=%u local=%u argc=%u caller_vregs=%p callee_regs=%p jit=%p internal=%u",
                     (unsigned)module->num_functions, (unsigned)local_func_idx,
                     (unsigned)num_args, (void *)v_regs, (void *)callee_regs,
                     (void *)jit_func, (unsigned)callee_body->jit_internal_abi);
        }
        uint32_t helper_sp_before = 0u;
        __asm__ volatile("mov %0, a1" : "=a"(helper_sp_before));
        const uint8_t *callee_code = (const uint8_t *)jit_func;
        if (trace_local_boundary) {
            ESP_LOGI(TAG, "[XTENSA-CALL-CALLEE-CODE] jit=%p code=%02x%02x%02x%02x helper_sp=%p",
                     (void *)jit_func, callee_code[0], callee_code[1],
                     callee_code[2], callee_code[3], (void *)helper_sp_before);
        }
        Value *previous_active_vregs = espb_jit_set_active_vregs(callee_regs);
        jit_func(instance, callee_regs);
        (void)espb_jit_set_active_vregs(previous_active_vregs);
        uint32_t helper_sp_after = 0u;
        __asm__ volatile("mov %0, a1" : "=a"(helper_sp_after));
        if (trace_local_boundary) {
            ESP_LOGI(TAG, "[XTENSA-CALL-HELPER-SP] before=%p after=%p delta=%d",
                     (void *)helper_sp_before, (void *)helper_sp_after,
                     (int32_t)(helper_sp_after - helper_sp_before));
        }
        if (trace_local_boundary) {
            ESP_LOGI(TAG, "[XTENSA-CALL-RETURN] local=%u result0=0x%016llx",
                     (unsigned)local_func_idx,
                     (unsigned long long)(sig->num_returns ? V_U64(callee_regs[0]) : 0u));
        }
        if (trace_local_boundary) {
            ESP_LOGI(TAG, "[XTENSA-CALL-POST] local=%u caller_sp=%p instance_slot=%p vregs_slot=%p",
                     (unsigned)local_func_idx,
                     instance_slot ? (void *)((uintptr_t)instance_slot - 32u) : NULL,
                     instance_slot ? (void *)*instance_slot : NULL,
                     v_regs_slot ? (void *)*v_regs_slot : NULL);
        }

        if (trace_call) {
            ESP_LOGI(TAG, "[XTENSA-CALL-ARG] return local=%u result0=0x%016llx",
                     (unsigned)local_func_idx,
                     (unsigned long long)(sig->num_returns ? V_U64(callee_regs[0]) : 0u));
        }

        // Copy return value back
        if (sig->num_returns > 0) {
            v_regs[0] = callee_regs[0];
            {
                static __thread uint32_t debug_call_wb_logs = 0;
                if (module->num_functions <= 3u && debug_call_wb_logs < 128u) {
                    ++debug_call_wb_logs;
                    ESP_LOGI(TAG, "[XTENSA-CALL-WB] local=%u vregs=%p v0=0x%016llx ret_type=%u",
                             (unsigned)local_func_idx, (void *)v_regs,
                             (unsigned long long)V_U64(v_regs[0]),
                             (unsigned)(sig->num_returns ? sig->return_types[0] : 0u));
                }
            }
        }
        if (callee_regs_heap) heap_caps_free(callee_regs);
        return;
    }

bad_jit_interpreter:
    // The cached JIT pointer is not executable code in the IRAM pool.
    // The dispatcher would re-enter the same broken pointer, so run the
    // interpreter directly.
    if (!temp_exec_ctx) {
        temp_exec_ctx = init_execution_context();
        if (!temp_exec_ctx) {
            ESP_LOGE(TAG, "Failed to create ExecutionContext for CALL");
            return;
        }
    }
    {
        Value bad_args[8];
        for (uint8_t i = 0; i < num_args && i < 8; i++) {
            bad_args[i] = v_regs[i];
        }
        Value bad_result;
        EspbResult bad_res = espb_call_function(instance, temp_exec_ctx, global_func_idx, bad_args, &bad_result);
        if (bad_res != ESPB_OK) {
            memset(&bad_result, 0, sizeof(bad_result));
        }
        if (sig->num_returns > 0) {
            v_regs[0] = bad_result;
        }
    }
    return;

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
static uint64_t jit_helper_divu64(uint64_t a, uint64_t b) {
    if (b == 0) return 0;  // Division by zero returns 0
    return a / b;
}

__attribute__((noinline))
static int64_t jit_helper_divs64(int64_t a, int64_t b) {
    if (b == 0) return 0;  // Division by zero returns 0
    if (a == INT64_MIN && b == -1) return INT64_MIN;  // Overflow case
    return a / b;
}

__attribute__((noinline))
static uint64_t jit_helper_remu64(uint64_t a, uint64_t b) {
    if (b == 0) return 0;  // Modulo by zero returns 0
    return a % b;
}

__attribute__((noinline))
static int64_t jit_helper_rems64(int64_t a, int64_t b) {
    if (b == 0) return 0;  // Modulo by zero returns 0
    if (a == INT64_MIN && b == -1) return 0;  // Overflow case
    return a % b;
}

__attribute__((noinline))
static uint64_t jit_helper_mulu64(uint64_t a, uint64_t b) {
    return a * b;
}

__attribute__((noinline))
static uint64_t jit_helper_addu64(uint64_t a, uint64_t b) {
    return a + b;
}

// NOTE: SUB.I64 (0x31) is now generated inline in the Xtensa JIT fast-path.
// Keep this helper for reference/fallback during bring-up, but it is not used by default.
__attribute__((noinline, unused))
static uint64_t jit_helper_subu64(uint64_t a, uint64_t b) {
    return a - b;
}

// ===== I32 division and remainder helpers (called from JIT code) =====
__attribute__((noinline))
static uint32_t jit_helper_divs32(uint32_t a, uint32_t b) {
    // Signed division
    return b == 0 ? 0u :
        (uint32_t)((int32_t)a / (int32_t)b);
}

__attribute__((noinline))
static uint32_t jit_helper_divu32(uint32_t a, uint32_t b) {
    // Unsigned division
    if (b == 0) return 0;  // Match interpreter behavior on div-by-zero
    return a / b;
}

__attribute__((noinline))
static uint32_t jit_helper_rems32(uint32_t a, uint32_t b) {
    // Signed remainder
    if (b == 0) return 0;  // Match interpreter behavior on div-by-zero
    return (uint32_t)((int32_t)a % (int32_t)b);
}

__attribute__((noinline))
static uint32_t jit_helper_remu32(uint32_t a, uint32_t b) {
    // Unsigned remainder
    if (b == 0) return 0;  // Match interpreter behavior on div-by-zero
    return a % b;
}

// ===== I64 shift helpers (called from JIT code) =====
// NOTE: Second argument is uint64_t to match the ABI of other i64 helpers,
// but only the low 6 bits are used for the shift amount.
__attribute__((noinline))
static int64_t jit_helper_shr64(int64_t a, uint64_t shift) {
    return a >> (shift & 63);
}

__attribute__((noinline))
static uint64_t jit_helper_ushr64(uint64_t a, uint64_t shift) {
    return a >> (shift & 63);
}

__attribute__((noinline))
static int64_t jit_helper_shl64(int64_t a, uint64_t shift) {
    return (int64_t)((uint64_t)a << (shift & 63));
}

// ===== I64 IMM8 value-ABI helpers (native-at-spill mixed path) =====
// The 64-bit operand arrives in a10:a11, the raw imm8 byte in a12 (only the
// low 8 bits are meaningful) and the result returns in a10:a11.
__attribute__((noinline))
static uint64_t jit_helper_muli64_imm8(uint64_t a, uint32_t imm_raw) {
    return a * (uint64_t)(int64_t)(int8_t)imm_raw;
}

__attribute__((noinline))
static uint64_t jit_helper_divsi64_imm8(uint64_t a, uint32_t imm_raw) {
    const int64_t divisor = (int64_t)(int8_t)imm_raw;
    if (divisor == 0) return 0;
    return (uint64_t)((int64_t)a / divisor);
}

__attribute__((noinline))
static uint64_t jit_helper_divui64_imm8(uint64_t a, uint32_t imm_raw) {
    const uint64_t divisor = (uint64_t)(uint8_t)imm_raw;
    if (divisor == 0) return 0;
    return a / divisor;
}

__attribute__((noinline))
static uint64_t jit_helper_remsi64_imm8(uint64_t a, uint32_t imm_raw) {
    const int64_t divisor = (int64_t)(int8_t)imm_raw;
    if (divisor == 0) return 0;
    return (uint64_t)((int64_t)a % divisor);
}

__attribute__((noinline))
static uint64_t jit_helper_remui64_imm8(uint64_t a, uint32_t imm_raw) {
    const uint64_t divisor = (uint64_t)(uint8_t)imm_raw;
    if (divisor == 0) return 0;
    return a % divisor;
}

// ===== F32<->F64 helpers (bits-preserving ABI) =====
__attribute__((noinline))
static uint64_t jit_helper_fpromote_f32_to_f64_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    double d = (double)f;
    uint64_t out;
    memcpy(&out, &d, sizeof(out));
    return out;
}

__attribute__((noinline))
static uint32_t jit_helper_fpround_f64_to_f32_bits(uint64_t f64_bits) {
    double d;
    memcpy(&d, &f64_bits, sizeof(d));
    float f = (float)d;
    uint32_t out;
    memcpy(&out, &f, sizeof(out));
    return out;
}

// ===== F32 arithmetic helpers (operate on raw IEEE754 bits) =====
__attribute__((noinline))
static uint32_t jit_helper_fadd_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    r = a + b;
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
static uint32_t jit_helper_fsub_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    r = a - b;
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
static uint32_t jit_helper_fmul_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    r = a * b;
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
static uint32_t jit_helper_fdiv_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    r = a / b;
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
static uint32_t jit_helper_fmin_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    r = fminf(a, b);
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
static uint32_t jit_helper_fmax_f32_bits(uint32_t a_bits, uint32_t b_bits) {
    float a, b, r;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    r = fmaxf(a, b);
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
static uint32_t jit_helper_fabs_f32_bits(uint32_t a_bits) {
    float a, r;
    memcpy(&a, &a_bits, sizeof(a));
    r = fabsf(a);
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

__attribute__((noinline))
static uint32_t jit_helper_fsqrt_f32_bits(uint32_t a_bits) {
    float a, r;
    memcpy(&a, &a_bits, sizeof(a));
    r = sqrtf(a);
    uint32_t out;
    memcpy(&out, &r, sizeof(out));
    return out;
}

// ===== CVT helpers (conversion between int and float types) =====
__attribute__((noinline))
static uint64_t jit_helper_cvt_u32_f64_bits(uint32_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

__attribute__((noinline))
static uint64_t jit_helper_cvt_u64_f64_bits(uint64_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

__attribute__((noinline))
static uint64_t jit_helper_cvt_i64_f64_bits(uint64_t val) {
    double d = (double)(int64_t)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

__attribute__((noinline))
static uint64_t jit_helper_cvt_i32_f64_bits(int32_t val) {
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

__attribute__((noinline))
static uint64_t jit_helper_cvt_f64_u64(uint64_t f64_bits) {
    double d;
    memcpy(&d, &f64_bits, sizeof(d));
    if (d < 0.0 || d != d) return 0;  // Negative or NaN
    if (d >= (double)UINT64_MAX) return UINT64_MAX;
    return (uint64_t)d;
}

__attribute__((noinline))
static uint32_t jit_helper_cvt_f64_u32(uint64_t f64_bits) {
    double d;
    memcpy(&d, &f64_bits, sizeof(d));
    if (d < 0.0 || d != d) return 0u;
    if (d >= (double)UINT32_MAX) return UINT32_MAX;
    return (uint32_t)d;
}

__attribute__((noinline))
static int64_t jit_helper_cvt_f64_i64(uint64_t f64_bits) {
    double d;
    memcpy(&d, &f64_bits, sizeof(d));
    if (d != d) return 0;  // NaN
    if (d >= (double)INT64_MAX) return INT64_MAX;
    if (d <= (double)INT64_MIN) return INT64_MIN;
    return (int64_t)d;
}

// U32 -> F32: returns float bits as uint32_t
__attribute__((noinline))
static uint32_t jit_helper_cvt_u32_f32_bits(uint32_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// I32 -> F32: returns float bits as uint32_t
__attribute__((noinline))
static uint32_t jit_helper_cvt_i32_f32_bits(int32_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// I64 -> F32: returns float bits as uint32_t
__attribute__((noinline))
static uint32_t jit_helper_cvt_i64_f32_bits(int64_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// U64 -> F32: returns float bits as uint32_t
__attribute__((noinline))
static uint32_t jit_helper_cvt_u64_f32_bits(uint64_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// F32 (raw bits) -> U32
__attribute__((noinline))
static uint32_t jit_helper_cvt_f32_u32_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    if (f < 0.0f || f != f) return 0u;
    if (f >= (float)UINT32_MAX) return UINT32_MAX;
    return (uint32_t)f;
}

// F32 (raw bits) -> U64
__attribute__((noinline))
static uint64_t jit_helper_cvt_f32_u64_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    if (f < 0.0f || f != f) return 0u;
    if (f >= (float)UINT64_MAX) return UINT64_MAX;
    return (uint64_t)f;
}

// F32 (raw bits) -> I32
__attribute__((noinline))
static int32_t jit_helper_cvt_f32_i32_bits(uint32_t f32_bits) {
    float f;
    memcpy(&f, &f32_bits, sizeof(f));
    if (f != f) return 0;
    if (f >= (float)INT32_MAX) return INT32_MAX;
    if (f <= (float)INT32_MIN) return INT32_MIN;
    return (int32_t)f;
}

// F32 (raw bits) -> I64
__attribute__((noinline))
static int64_t jit_helper_cvt_f32_i64_bits(uint32_t f32_bits) {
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
static uint64_t jit_helper_fadd_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = a + b;
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
static uint64_t jit_helper_fsub_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = a - b;
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
static uint64_t jit_helper_fmul_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = a * b;
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
static uint64_t jit_helper_fdiv_f64_bits(uint64_t a_bits, uint64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, sizeof(a));
    memcpy(&b, &b_bits, sizeof(b));
    double r = a / b;
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r));
    return r_bits;
}

__attribute__((noinline))
static uint64_t jit_helper_fabs_f64_bits(uint64_t a_bits) {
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
static void jit_helper_fabs_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs) {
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
static void jit_debug_check_vreg(uint64_t* v_regs, uint8_t rd) {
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
static void jit_helper_fmin_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs1, uint8_t rs2) {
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
static void jit_helper_fmax_f64_store(uint64_t* v_regs, uint8_t rd, uint8_t rs1, uint8_t rs2) {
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
static uint64_t jit_helper_fsqrt_f64_bits(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    double r = sqrt(a);
    uint64_t r_bits;
    memcpy(&r_bits, &r, sizeof(r_bits));
    return r_bits;
}

__attribute__((noinline))
static uint64_t jit_helper_fmin_f64_bits(uint64_t a_bits, uint64_t b_bits) {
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
static uint64_t jit_helper_fmax_f64_bits(uint64_t a_bits, uint64_t b_bits) {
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
static int32_t jit_helper_cvt_f64_i32_bits(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int32_t)a;
}

// ===== Xtensa Register Allocation =====
// s1 (a9): instance pointer
// s2 (a10): v_regs base pointer  
// Callee-saved: a12-a15 (if needed)
// Caller-saved: a2-a7 (arguments), a8 (scratch), a11 (scratch)

// ===== JIT Context =====
typedef struct XtensaCallFixup {
    uint32_t pos;      // offset of the CALL8 instruction within the buffer
    uintptr_t target;  // absolute callee address
} XtensaCallFixup;

typedef struct {
    uint8_t* buffer;
    size_t capacity;   // bytes
    size_t offset;     // logical byte offset
    bool error;

    // Physical write buffer for IRAM (word-only writes)
    uint32_t word_buf;
    uint8_t word_fill; // 0..3 bytes filled in word_buf
    
    // For updating bc_to_native after literal pool flush
    uint32_t* bc_to_native;
    size_t current_bc_off;
    size_t code_size;

    // Compile-time diagnostics only; these do not affect generated machine code.
    uint32_t emitted_loads;
    uint32_t emitted_stores;

    // Direct CALL8 branches resolved against the buffer address at emission
    // time. The shrink-to-fit realloc can move the block, so every site is
    // re-resolved against the final buffer address before the code is used.
    struct XtensaCallFixup* call_fixups;
    uint32_t call_fixup_count;
    uint32_t call_fixup_cap;
} XtensaJitContext;

// ===== Low-level Xtensa Emitters =====

// Forward declarations (some emitters call others defined later)
static void emit_mov_n(XtensaJitContext* ctx, uint8_t ar, uint8_t as);
static void emit_addi(XtensaJitContext* ctx, uint8_t ar, uint8_t as, int8_t imm);

// Forward declaration (emit_u8 calls emit_flush_words)
static inline void emit_flush_words(XtensaJitContext* ctx);

static inline void emit_u8(XtensaJitContext* ctx, uint8_t byte) {
    if (ctx->error) return;
    if (ctx->offset >= ctx->capacity) {
        ESP_LOGE(TAG, "[JIT-CODE-BUFFER-OVERFLOW] bc=%u native=%u capacity=%u",
                 (unsigned)ctx->current_bc_off, (unsigned)ctx->offset,
                 (unsigned)ctx->capacity);
        ctx->error = true;
        return;
    }

    // IRAM requires 32-bit aligned writes. We accumulate bytes into a word buffer
    // and commit when we have a full word at a word-aligned boundary.
    //
    // Key insight: byte position within word is determined by (offset % 4), NOT by word_fill!
    // word_fill tracks how many bytes we've accumulated since last commit.
    
    uint32_t byte_pos_in_word = ctx->offset & 3u;  // 0, 1, 2, or 3
    
    // If starting a new word (byte_pos == 0), ensure word_buf is clean
    if (byte_pos_in_word == 0 && ctx->word_fill != 0) {
        // We have leftover bytes from previous non-aligned sequence - this shouldn't happen
        // if alignment is done correctly, but let's handle it by flushing first.
        emit_flush_words(ctx);
        if (ctx->error) return;
    }
    
    // Place byte at correct position in word buffer
    ctx->word_buf |= ((uint32_t)byte) << (8u * byte_pos_in_word);
    ctx->word_fill++;
    ctx->offset++;

    // Commit when we complete a word (offset is now at next word boundary)
    if ((ctx->offset & 3u) == 0) {
        size_t word_start = ctx->offset - 4;
        if (word_start + 4 > ctx->capacity) {
            ctx->error = true;
            return;
        }
        // CRITICAL FIX: If we didn't fill all 4 bytes of the word (word_fill < 4),
        // we must use RMW merge to preserve bytes that were written by emit_flush_words
        // or store_u8_exec earlier. This happens when emit_flush_words is called mid-word
        // and then the next opcode continues emitting into the same word.
        if (ctx->word_fill < 4) {
            // RMW merge: preserve bytes we didn't write
            uint32_t existing = *(uint32_t*)(ctx->buffer + word_start);
            // Calculate which byte positions we filled (from offset - word_fill to offset - 1)
            uint32_t first_byte_pos = (ctx->offset - ctx->word_fill) & 3u;
            uint32_t mask = 0;
            for (uint32_t i = 0; i < (uint32_t)ctx->word_fill; i++) {
                mask |= (0xFFu << (8u * (first_byte_pos + i)));
            }
            uint32_t merged = (existing & ~mask) | (ctx->word_buf & mask);
            *(uint32_t*)(ctx->buffer + word_start) = merged;
        } else {
            // Full word write - we wrote all 4 bytes
            *(uint32_t*)(ctx->buffer + word_start) = ctx->word_buf;
        }
        ctx->word_buf = 0;
        ctx->word_fill = 0;
    }
}

static inline void emit_flush_words(XtensaJitContext* ctx) {
    // Commit a partially filled word WITHOUT changing logical ctx->offset.
    // This is used before patching operations that need to read-modify-write existing bytes.
    if (ctx->error) return;
    if (ctx->word_fill == 0) return;

    // word_start is the aligned address where our current word buffer should be written
    size_t word_start = ctx->offset & ~3u;
    
    // If offset is at word boundary, the bytes are from the previous word
    if ((ctx->offset & 3u) == 0) {
        word_start = ctx->offset - 4;
    }
    
    if (word_start + 4 > ctx->capacity) {
        ctx->error = true;
        return;
    }

    // Read existing word, merge our bytes, write back
    // This handles the case where we're writing to a partially-filled word
    uint32_t existing = *(uint32_t*)(ctx->buffer + word_start);
    
    // Create mask for bytes we've written (based on positions we filled)
    // Our bytes start at position (word_start) and we have word_fill bytes
    uint32_t first_byte_pos = (ctx->offset - ctx->word_fill) & 3u;
    uint32_t mask = 0;
    for (uint32_t i = 0; i < (uint32_t)ctx->word_fill; i++) {
        mask |= (0xFFu << (8u * (first_byte_pos + i)));
    }
    
    // Merge: keep existing bytes where we didn't write, use our bytes where we did
    uint32_t merged = (existing & ~mask) | (ctx->word_buf & mask);
    
    *(uint32_t*)(ctx->buffer + word_start) = merged;
    ctx->word_buf = 0;
    ctx->word_fill = 0;
}
static inline void emit_u16(XtensaJitContext* ctx, uint16_t val) {
    emit_u8(ctx, val & 0xFF);
    emit_u8(ctx, (val >> 8) & 0xFF);
}

static inline void emit_u24(XtensaJitContext* ctx, uint32_t val) {
    emit_u8(ctx, val & 0xFF);
    emit_u8(ctx, (val >> 8) & 0xFF);
    emit_u8(ctx, (val >> 16) & 0xFF);
}

// ===== Safe patching stores for EXEC memory (no byte stores) =====
static inline void store_u8_exec(uint8_t* buf, uint32_t pos, uint8_t v) {
    uint32_t word_pos = pos & ~3u;
    uint32_t shift = (pos & 3u) * 8u;
    uint32_t w = *(uint32_t*)(buf + word_pos);
    w = (w & ~(0xFFu << shift)) | ((uint32_t)v << shift);
    *(uint32_t*)(buf + word_pos) = w;
}

static inline void store_u16_exec(uint8_t* buf, uint32_t pos, uint16_t v) {
    // Little-endian 16-bit store via two byte RMWs.
    store_u8_exec(buf, pos + 0, (uint8_t)(v & 0xFF));
    store_u8_exec(buf, pos + 1, (uint8_t)((v >> 8) & 0xFF));
}

// MOVI.N aR, imm4s (narrow, -1..15)
static void emit_movi_n(XtensaJitContext* ctx, uint8_t ar, int8_t imm) {
    // Verified by objdump:
    //   movi.n a8,0  => word 0x080C (bytes 0C 08)
    //   movi.n a11,6 => word 0x6B0C (bytes 0C 6B)
    // Encoding: low byte = 0x0C, high byte = (imm4<<4) | reg
    // => ins = 0x000C | (reg<<8) | (imm4<<12)
    uint8_t imm4 = (uint8_t)imm & 0xF;
    uint16_t ins = (uint16_t)(0x000C | ((ar & 0xF) << 8) | ((imm4 & 0xF) << 12));
    emit_u16(ctx, ins);
}

// MOVI aR, imm12s (full, -2048..2047)
static void emit_movi(XtensaJitContext* ctx, uint8_t ar, int16_t imm) {
    // Verified by objdump (memory byte order):
    //   movi a12, -128 => bytes C2 AF 80
    //   movi a12, 127  => bytes C2 A0 7F
    // Encoding (memory order):
    //   byte0 = (ar << 4) | 0x02
    //   byte1 = 0xA0 | imm[11:8]
    //   byte2 = imm[7:0]
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | 0x02));     // byte0: ar/opcode
    emit_u8(ctx, (uint8_t)(0xA0 | ((imm >> 8) & 0x0F)));   // byte1: high 4 bits of imm
    emit_u8(ctx, (uint8_t)(imm & 0xFF));                   // byte2: low 8 bits of imm
}

// MOVEQZ ar, as, at - Move if equal to zero
// if (at == 0) ar = as
// Encoding: RRR format - op0=0, op1=3, op2=8
// Byte order: byte0 = (at<<4)|op0, byte1 = (as<<4)|(ar), byte2 = (op2<<4)|op1
static void emit_moveqz(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) {
    // MOVEQZ encoding: op0=0, op1=3, op2=8
    // From Xtensa ISA: MOVEQZ ar, as, at
    //   byte0 = (at << 4) | 0x00
    //   byte1 = (as << 4) | ar
    //   byte2 = 0x83  (op2=8, op1=3)
    emit_u8(ctx, (uint8_t)((at & 0xF) << 4));              // byte0
    emit_u8(ctx, (uint8_t)(((as & 0xF) << 4) | (ar & 0xF)));  // byte1
    emit_u8(ctx, 0x83);                                    // byte2: op2=8, op1=3
}

// L32I aT, aS, offset (load 32-bit, offset in words 0-1020)
// NOTE: Xtensa immediate field is 8-bit in words. For larger offsets we synthesize address arithmetic
// into a scratch register (a7) and then use l32i with offset 0.
static void emit_l32i_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    // Narrow form verified:
    //   l32i.n a8, a11, 0 => word 0x0B88 (bytes 88 0B)
    // Encoding: low byte encodes op+dest (a8), high byte = (offw<<4) | base
    // NOTE: we currently only support dest=a8 in narrow form.
    if (at == 8 && (offset_bytes % 4) == 0 && offset_bytes <= 60) {
        uint8_t offw = (uint8_t)(offset_bytes / 4);
        emit_u8(ctx, 0x88);
        emit_u8(ctx, (uint8_t)(((offw & 0xF) << 4) | (as & 0xF)));
        if (!ctx->error) ctx->emitted_loads++;
        return;
    }

    // Full 24-bit form verified by objdump:
    //   l32i a8, a11, 64  => 102b82 (bytes 82 2B 10)
    //   l32i a8, a11, 128 => 202b82 (bytes 82 2B 20)
    //   l32i a9, a11, 64  => 102b92 (bytes 92 2B 10)
    //   l32i a8, a10, 64  => 102a82 (bytes 82 2A 10)
    if ((offset_bytes % 4) == 0) {
        uint32_t offw = (uint32_t)(offset_bytes / 4);
        if (offw <= 0xFFu) {
            // Encoding (LE bytes):
            //   b0 = (at<<4) | 0x2
            //   b1 = (0x2<<4) | as
            //   b2 = offw
            emit_u8(ctx, (uint8_t)(((at & 0xF) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x20u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offw);
            if (!ctx->error) ctx->emitted_loads++;
            return;
        }
    }

    ESP_LOGE(TAG, "emit_l32i_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static void emit_l32i(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;

    if ((offset_bytes % 4) == 0) {
        uint32_t offw = (uint32_t)(offset_bytes / 4);
        if (offw <= 0xFFu) {
            emit_l32i_raw(ctx, at, as, offset_bytes);
            return;
        }

        // Large offset: use a7 as scratch address
        // Requirements: a7 must not conflict with src/base/dst regs.
        if (at == 7 || as == 7) {
            ESP_LOGE(TAG, "emit_l32i: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
            ctx->error = true;
            return;
        }

        emit_mov_n(ctx, 7, as); // a7 = base

        // Add offset in chunks of +/-127 bytes using ADDI (imm8s)
        int32_t rem = (int32_t)offset_bytes;
        while (rem > 127) {
            emit_addi(ctx, 7, 7, 127);
            rem -= 127;
        }
        while (rem < -128) {
            emit_addi(ctx, 7, 7, -128);
            rem += 128;
        }
        if (rem != 0) {
            emit_addi(ctx, 7, 7, (int8_t)rem);
        }

        emit_l32i_raw(ctx, at, 7, 0);
        return;
    }

    ESP_LOGE(TAG, "emit_l32i: unsupported unaligned offset at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

// S32I aT, aS, offset (store 32-bit, offset in words 0-1020)
static void emit_s32i_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    // Narrow form verified:
    //   s32i.n a8, a1, 0  => word 0x0189 (bytes 89 01)
    //   s32i.n a8, a1,16  => word 0x4189 (bytes 89 41)
    // Encoding: low byte 0x89 for src=a8, high byte = (offw<<4) | base
    // NOTE: we currently only support src=a8 in narrow form.
    if (at == 8 && (offset_bytes % 4) == 0 && offset_bytes <= 60) {
        uint8_t offw = (uint8_t)(offset_bytes / 4);
        emit_u8(ctx, 0x89);
        emit_u8(ctx, (uint8_t)(((offw & 0xF) << 4) | (as & 0xF)));
        if (!ctx->error) ctx->emitted_stores++;
        return;
    }

    // Full 24-bit form verified by objdump:
    //   s32i a8, a11, 64  => 106b82 (bytes 82 6B 10)
    //   s32i a8, a11, 128 => 206b82 (bytes 82 6B 20)
    //   s32i a9, a11, 64  => 106b92 (bytes 92 6B 10)
    //   s32i a8, a10, 64  => 106a82 (bytes 82 6A 10)
    if ((offset_bytes % 4) == 0) {
        uint32_t offw = (uint32_t)(offset_bytes / 4);
        if (offw <= 0xFFu) {
            emit_u8(ctx, (uint8_t)(((at & 0xF) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x60u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offw);
            if (!ctx->error) ctx->emitted_stores++;
            return;
        }
    }

    ESP_LOGE(TAG, "emit_s32i_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

/* 16-bit L32I.N: registers a8-a15, base a8-a15, offset 0..60 / 4. */
static void emit_l32i_n(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;
    if (at < 8u || at > 15u || as < 8u || as > 15u ||
        (offset_bytes & 3u) != 0 || offset_bytes > 60u) {
        ctx->error = true; return;
    }
    const uint16_t instr = (uint16_t)(((offset_bytes / 4u) << 12) |
                                      ((uint16_t)as << 8) |
                                      ((uint16_t)at << 4) | 0x0008u);
    emit_u16(ctx, instr);
}

static void emit_s32i(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;

    if ((offset_bytes % 4) == 0) {
        uint32_t offw = (uint32_t)(offset_bytes / 4);
        if (offw <= 0xFFu) {
            emit_s32i_raw(ctx, at, as, offset_bytes);
            return;
        }

        // Large offset: use a7 as scratch address
        if (at == 7 || as == 7) {
            ESP_LOGE(TAG, "emit_s32i: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
            ctx->error = true;
            return;
        }

        emit_mov_n(ctx, 7, as);
        int32_t rem = (int32_t)offset_bytes;
        while (rem > 127) {
            emit_addi(ctx, 7, 7, 127);
            rem -= 127;
        }
        while (rem < -128) {
            emit_addi(ctx, 7, 7, -128);
            rem += 128;
        }
        if (rem != 0) {
            emit_addi(ctx, 7, 7, (int8_t)rem);
        }

        emit_s32i_raw(ctx, at, 7, 0);
        return;
    }

    ESP_LOGE(TAG, "emit_s32i: unsupported unaligned offset at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

// S8I aT, aS, off (store byte)
// Verified by objdump:
//   s8i a8,a1,16 => 104182 (82 41 10)
//   s8i a8,a1,17 => 114182 (82 41 11)
// Encoding (3-byte): byte0 = (aT<<4)|0x2, byte1 = 0x40|aS, byte2 = off
static void emit_s8i_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (offset_bytes <= 0xFFu) {
        emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));
        emit_u8(ctx, (uint8_t)(0x40u | (as & 0xFu)));
        emit_u8(ctx, (uint8_t)offset_bytes);
        return;
    }

    ESP_LOGE(TAG, "emit_s8i_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static void emit_s8i(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;

    if (offset_bytes <= 0xFFu) {
        emit_s8i_raw(ctx, at, as, offset_bytes);
        return;
    }

    // Large offset: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_s8i: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }

    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);

    emit_s8i_raw(ctx, at, 7, 0);
}

// S16I aT, aS, off (store halfword)
// Verified by objdump:
//   s16i a8,a1,16 => 085182 (82 51 08)
//   s16i a8,a1,18 => 095182 (82 51 09)
// Encoding (3-byte): byte0 = (aT<<4)|0x2, byte1 = 0x50|aS, byte2 = off/2
static void emit_s16i_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x50u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offh);
            return;
        }
    }

    ESP_LOGE(TAG, "emit_s16i_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static void emit_s16i(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;

    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_s16i_raw(ctx, at, as, offset_bytes);
            return;
        }
    }

    // Large offset: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_s16i: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }

    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);

    emit_s16i_raw(ctx, at, 7, 0);
}

// L8UI aT, aS, off (load unsigned byte)
// Encoding (3-byte RRI8): byte0 = (t<<4)|op0, byte1 = (op1<<4)|s, byte2 = imm8
// For L8UI: op0=2, op1=0
// Verified by Xtensa ISA: L8UI uses op0=2, op1=0
static void emit_l8ui_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (offset_bytes <= 0xFFu) {
        emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));       // byte0: t[7:4], op0=2[3:0]
        emit_u8(ctx, (uint8_t)(0x00u | (as & 0xFu)));             // byte1: op1=0[7:4], s[3:0]
        emit_u8(ctx, (uint8_t)offset_bytes);                      // byte2: imm8
        return;
    }
    ESP_LOGE(TAG, "emit_l8ui_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static void emit_l8ui(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;
    if (offset_bytes <= 0xFFu) {
        emit_l8ui_raw(ctx, at, as, offset_bytes);
        return;
    }
    // Large offset: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_l8ui: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }
    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);
    emit_l8ui_raw(ctx, at, 7, 0);
}

// L16UI aT, aS, off (load unsigned 16-bit)
// Encoding (3-byte): byte0 = (aT<<4)|0x2, byte1 = 0x10|aS, byte2 = off/2
// Verified by Xtensa ISA: L16UI uses op0=2, op1=1
static void emit_l16ui_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x10u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offh);
            return;
        }
    }
    ESP_LOGE(TAG, "emit_l16ui_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static void emit_l16ui(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_l16ui_raw(ctx, at, as, offset_bytes);
            return;
        }
    }
    // Large offset or unaligned: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_l16ui: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }
    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);
    emit_l16ui_raw(ctx, at, 7, 0);
}

// L16SI aT, aS, off (load signed 16-bit)
// Encoding (3-byte): byte0 = (aT<<4)|0x2, byte1 = 0x90|aS, byte2 = off/2
// Verified by Xtensa ISA: L16SI uses op0=2, op1=9
static void emit_l16si_raw(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_u8(ctx, (uint8_t)(((at & 0xFu) << 4) | 0x2u));
            emit_u8(ctx, (uint8_t)(0x90u | (as & 0xFu)));
            emit_u8(ctx, (uint8_t)offh);
            return;
        }
    }
    ESP_LOGE(TAG, "emit_l16si_raw: unsupported form at=%u as=%u off_bytes=%u", (unsigned)at, (unsigned)as, (unsigned)offset_bytes);
    ctx->error = true;
}

static void emit_l16si(XtensaJitContext* ctx, uint8_t at, uint8_t as, uint16_t offset_bytes) {
    if (ctx->error) return;
    if ((offset_bytes % 2) == 0) {
        uint32_t offh = (uint32_t)(offset_bytes / 2);
        if (offh <= 0xFFu) {
            emit_l16si_raw(ctx, at, as, offset_bytes);
            return;
        }
    }
    // Large offset or unaligned: use a7 as scratch address
    if (at == 7 || as == 7) {
        ESP_LOGE(TAG, "emit_l16si: large offset needs scratch a7, conflict at=%u as=%u", (unsigned)at, (unsigned)as);
        ctx->error = true;
        return;
    }
    emit_mov_n(ctx, 7, as);
    int32_t rem = (int32_t)offset_bytes;
    while (rem > 127) { emit_addi(ctx, 7, 7, 127); rem -= 127; }
    while (rem < -128) { emit_addi(ctx, 7, 7, -128); rem += 128; }
    if (rem != 0) emit_addi(ctx, 7, 7, (int8_t)rem);
    emit_l16si_raw(ctx, at, 7, 0);
}

// SLLI aR, aS, sa (shift left logical immediate)
// Verified by objdump (big-endian display, little-endian memory):
//   slli a8, a8, 1   => f08811 => bytes: f0 88 11 (imm=31)
//   slli a8, a8, 8   => 808811 => bytes: 80 88 11 (imm=24)
//   slli a8, a8, 16  => 008811 => bytes: 00 88 11 (imm=16)
//   slli a8, a8, 24  => 808801 => bytes: 80 88 01 (imm=8)
//   slli a8, a9, 16  => 008911 => bytes: 00 89 11 (imm=16)
// Encoding: imm = 32 - sa
//   byte0 = (imm & 0xF) << 4
//   byte1 = (ar << 4) | as
//   byte2 = ((imm >> 4) << 4) | 0x01
static void emit_slli(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t sa) {
    if (sa == 0 || sa > 31) {
        ESP_LOGE(TAG, "emit_slli: invalid shift amount sa=%u", (unsigned)sa);
        ctx->error = true;
        return;
    }
    uint8_t imm = (uint8_t)(32 - sa);
    emit_u8(ctx, (uint8_t)((imm & 0xF) << 4));
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (as & 0xF)));
    emit_u8(ctx, (uint8_t)(((imm >> 4) << 4) | 0x01u));
}

// SRAI aR, aS, sa (shift right arithmetic immediate)
// Verified by objdump (big-endian display, little-endian memory):
//   srai a8, a8, 1   => 808121 => bytes: 80 81 21
//   srai a8, a8, 8   => 808821 => bytes: 80 88 21
//   srai a8, a8, 16  => 808031 => bytes: 80 80 31
//   srai a8, a8, 24  => 808831 => bytes: 80 88 31
//   srai a8, a9, 16  => 908031 => bytes: 90 80 31
// Encoding:
//   byte0 = (as << 4)
//   byte1 = (ar << 4) | (sa & 0xF)
//   byte2 = ((sa >> 4) << 4) | 0x21
static void emit_srai(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t sa) {
    if (sa > 31) {
        ESP_LOGE(TAG, "emit_srai: invalid shift amount sa=%u", (unsigned)sa);
        ctx->error = true;
        return;
    }
    emit_u8(ctx, (uint8_t)((as & 0xF) << 4));
    emit_u8(ctx, (uint8_t)(((ar & 0xF) << 4) | (sa & 0xF)));
    emit_u8(ctx, (uint8_t)(((sa >> 4) << 4) | 0x21u));
}

// Sign-extend 8-bit to 32-bit using shift left then arithmetic shift right
// result = (val << 24) >> 24  (arithmetic)
static void emit_sext_i8(XtensaJitContext* ctx, uint8_t ar, uint8_t as) {
    emit_slli(ctx, ar, as, 24);
    emit_srai(ctx, ar, ar, 24);
}

// ADDI a8, a1, 16
// Verified by objdump: addi a8, a1, 16 => 10c182 (bytes 82 C1 10)
static void emit_addi_a8_a1_16(XtensaJitContext* ctx) {
    emit_u8(ctx, 0x82);
    emit_u8(ctx, 0xC1);
    emit_u8(ctx, 0x10);
}

// MOV.N aR, aS (narrow move, 2 bytes)
static void emit_mov_n(XtensaJitContext* ctx, uint8_t ar, uint8_t as) {
    // Verified by objdump:
    //   mov.n a12,a11 => bytes CD 0B
    // Encoding: base 0x0D, reg fields packed.
    uint16_t ins = (uint16_t)(0x000D | ((ar & 0xF) << 4) | ((as & 0xF) << 8));
    emit_u16(ctx, ins);
}

// SUB a8, a8, a9 (3-byte)
static void emit_sub_a8_a8_a9(XtensaJitContext* ctx) {
    // Verified by objdump: sub a8, a8, a9 => bytes 90 88 C0
    emit_u8(ctx, 0x90);
    emit_u8(ctx, 0x88);
    emit_u8(ctx, 0xC0);
}

// ADD.N aR, aS, aT (2-byte): aR = aS + aT (aR is the destination).
// Narrow RRRN layout: op0 = byte0 bits [3:0], t = byte0 bits [7:4],
// s = byte1 bits [3:0], r = byte1 bits [7:4]. ADD.N puts the destination
// in the r field (unlike MOV.N / ADDI, whose destination is the t field):
//   add.n a8, a8, a9  => bytes 9A 88 (t=9, s=8, r=8)
//   add.n a10, a8, a9 => bytes 9A A8 (t=9, s=8, r=10)
// Callers pass (destination, source1, source2):
//   byte0 = (aT << 4) | 0xA
//   byte1 = (aR << 4) | aS
static void emit_add_n(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) {
    if ((ar | as | at) & 0xF0) {
        ESP_LOGE(TAG, "emit_add_n: regs out of range ar=%u as=%u at=%u", (unsigned)ar, (unsigned)as, (unsigned)at);
        ctx->error = true;
        return;
    }
    uint8_t b0 = (uint8_t)(((at & 0xF) << 4) | 0xAu);
    uint8_t b1 = (uint8_t)(((ar & 0xF) << 4) | (as & 0xF));
    emit_u8(ctx, b0);
    emit_u8(ctx, b1);
}

// OR aR, aS, aT (3-byte) - bitwise OR
// Verified by objdump:
//   or a9, a9, a10 => 2099a0 (bytes a0 99 20)
//   or a8, a9, a10 => 2089a0 (bytes a0 89 20)
// Encoding: byte0 = (at << 4) | 0x0, byte1 = (as << 4) | ar, byte2 = 0x20
static void emit_or(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t at) {
    if ((ar | as | at) & 0xF0) {
        ESP_LOGE(TAG, "emit_or: regs out of range ar=%u as=%u at=%u", (unsigned)ar, (unsigned)as, (unsigned)at);
        ctx->error = true;
        return;
    }
    uint8_t b0 = (uint8_t)(((at & 0xF) << 4) | 0x0u);
    uint8_t b1 = (uint8_t)(((ar & 0xF) << 4) | (as & 0xF));
    uint8_t b2 = 0x20u;
    emit_u8(ctx, b0);
    emit_u8(ctx, b1);
    emit_u8(ctx, b2);
}

// EXTUI aR, aS, shift, width (3-byte) - extract unsigned immediate
// Xtensa RRR encoding (little-endian instruction bytes):
//   extui a10, a9, 8, 8   => bytes: 90 a8 74
//   extui a10, a9, 16, 8  => bytes: 90 a0 75
//   extui a10, a9, 24, 8  => bytes: 90 a8 75
//   extui a8, a8, 0, 16   => bytes: 80 80 f4
// Destination ar is in byte1; source as is in byte0.
// Encoding:
//   byte0 = (as << 4) | 0x0
//   byte1 = (ar << 4) | (shift & 0xF)
//   byte2 = ((width-1) << 4) | 0x04 | (shift >= 16 ? 1 : 0)
static void emit_extui(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t shift, uint8_t width) {
    if ((ar | as) & 0xF0) {
        ESP_LOGE(TAG, "emit_extui: regs out of range ar=%u as=%u", (unsigned)ar, (unsigned)as);
        ctx->error = true;
        return;
    }
    uint8_t shift_low = shift & 0xF;
    uint8_t shift_high = (shift >> 4) & 0x1;
    uint8_t b0 = (uint8_t)(((as & 0xF) << 4) | 0x0u);
    uint8_t b1 = (uint8_t)(((ar & 0xF) << 4) | shift_low);
    uint8_t b2 = (uint8_t)(((width - 1) << 4) | 0x04u | shift_high);
    emit_u8(ctx, b0);
    emit_u8(ctx, b1);
    emit_u8(ctx, b2);
}

// SRLI aR, aS, sa - shift right logical immediate (for sa <= 15)
// For sa > 15, use emit_extui instead
static void emit_srli(XtensaJitContext* ctx, uint8_t ar, uint8_t as, uint8_t sa) {
    if (sa > 15) {
        // Use EXTUI for larger shifts - extract remaining bits
        // This effectively does ar = (as >> sa) with zero-extension
        emit_extui(ctx, ar, as, sa, 32 - sa);
        return;
    }
    if ((ar | as) & 0xF0) {
        ESP_LOGE(TAG, "emit_srli: regs out of range ar=%u as=%u", (unsigned)ar, (unsigned)as);
        ctx->error = true;
        return;
    }
    // Verified by objdump: srli a10, a9, 8 => 90 a8 41
    // Encoding:
    //   byte0 = (as << 4) | 0x0
    //   byte1 = (ar << 4) | sa
    //   byte2 = 0x41
    uint8_t b0 = (uint8_t)(((as & 0xF) << 4) | 0x0u);
    uint8_t b1 = (uint8_t)(((ar & 0xF) << 4) | (sa & 0xF));
    uint8_t b2 = 0x41u;
    emit_u8(ctx, b0);
    emit_u8(ctx, b1);
    emit_u8(ctx, b2);
}

// BLTU aS, aT, target (3-byte) -- forward patchable, small range
// Verified by objdump:
//   bltu a8, a12, +? => bytes C7 38 imm
//   bltu a8, a13, +? => bytes D7 38 imm
//   bltu a9, a12, +? => bytes C7 39 imm
// Encoding (LE bytes) verified by objdump:
//   bltu a8, a13, +? => bytes D7 38 imm
//   bltu a8, a12, +? => bytes C7 38 imm
//   bltu a9, a12, +? => bytes C7 39 imm
// So:
//   byte0 = (aT << 4) | 0x7
//   byte1 = 0x30 | (aS & 0xF)
//   byte2 = imm8, where delta_bytes = (imm8 + 1)
static uint32_t emit_bltu_placeholder(XtensaJitContext* ctx, uint8_t as, uint8_t at) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, (uint8_t)(((at & 0xF) << 4) | 0x7u));
    emit_u8(ctx, (uint8_t)(0x30u | (as & 0xFu)));
    emit_u8(ctx, 0x00); // imm placeholder (delta=1)
    return pos;
}

static void patch_bltu_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    // pc_after = br_pos + 3
    int32_t delta = target - (int32_t)(br_pos + 3);
    // encoding uses delta = imm + 1
    int32_t imm = delta - 1;
    if (imm < 0 || imm > 0xFF) {
        ESP_LOGE(TAG, "patch_bltu_at: out of range br_pos=%u target=%d delta=%d imm=%d", (unsigned)br_pos, (int)target, (int)delta, (int)imm);
        return;
    }
    store_u8_exec(buf, br_pos + 2, (uint8_t)imm);
}

// BGEU aS, aT, target (3-byte) forward patchable.
// Verified by objdump:
//   bgeu a8, a13, +? => bytes D7 B8 imm
// So:
//   byte0 = (aT << 4) | 0x7
//   byte1 = 0xB0 | (aS & 0xF)
//   byte2 = imm8, where delta_bytes = (imm8 + 1)
static uint32_t emit_bgeu_placeholder(XtensaJitContext* ctx, uint8_t as, uint8_t at) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, (uint8_t)(((at & 0xF) << 4) | 0x7u));
    emit_u8(ctx, (uint8_t)(0xB0u | (as & 0xFu)));
    emit_u8(ctx, 0x00);
    return pos;
}

static void patch_bgeu_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    int32_t delta = target - (int32_t)(br_pos + 3);
    int32_t imm = delta - 1;
    if (imm < 0 || imm > 0xFF) {
        ESP_LOGE(TAG, "patch_bgeu_at: out of range br_pos=%u target=%d delta=%d imm=%d", (unsigned)br_pos, (int)target, (int)delta, (int)imm);
        return;
    }
    store_u8_exec(buf, br_pos + 2, (uint8_t)imm);
}

// Generic conditional branches for a8,a9 using 0x97 form (3 bytes), patchable forward.
// Verified by objdump for a8,a9:
//   beq  => bytes 97 18 imm
//   bne  => bytes 97 98 imm
//   blt  => bytes 97 28 imm
//   bge  => bytes 97 A8 imm
//   bltu => bytes 97 38 imm
//   bgeu => bytes 97 B8 imm
// Encoding:
//   byte0 = 0x97
//   byte1 = (cond_nibble << 4) | 0x8
//   byte2 = imm8, delta_bytes = (imm8 + 1)

static uint32_t emit_bcc_reg_placeholder(XtensaJitContext* ctx, uint8_t cond_nibble,
                                         uint8_t rs, uint8_t rt) {
    if (rs > 15u || rt > 15u || cond_nibble > 15u) { ctx->error = true; return (uint32_t)ctx->offset; }
    const uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, (uint8_t)((rt << 4) | 0x07u));
    emit_u8(ctx, (uint8_t)((cond_nibble << 4) | rs));
    emit_u8(ctx, 0);
    return pos;
}

static void patch_bcc_reg_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    const int32_t delta = target - (int32_t)(br_pos + 3u);
    const int32_t imm = delta - 1;
    if (imm < 0 || imm > 0xFF) {
        ESP_LOGE(TAG, "patch_bcc_reg_at: out of range br_pos=%u target=%d imm=%d",
                 (unsigned)br_pos, (int)target, (int)imm);
        return;
    }
    store_u8_exec(buf, br_pos + 2u, (uint8_t)imm);
}

static uint32_t emit_bcc_a8_a9_placeholder(XtensaJitContext* ctx, uint8_t cond_nibble) {
    // BNE/BEQ a8, a9 - verified by objdump:
    //   bne a8, a9, +6 => bytes 97 98 02 in memory
    // So: byte0=0x97, byte1=(cond<<4)|0x8, byte2=imm8
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, 0x97);  // byte 0: opcode base
    emit_u8(ctx, (uint8_t)((cond_nibble << 4) | 0x08));  // byte 1: (cond << 4) | 0x8
    emit_u8(ctx, 0x00);  // byte 2: imm8 placeholder
    return pos;
}

static void patch_bcc_a8_a9_at(uint8_t* buf, uint32_t br_pos, int32_t target) {
    // BNE/BEQ a8, a9 - verified by objdump:
    //   bne a8, a9, +6 => bytes 97 98 02 in memory
    // imm8 is in byte 2 (third byte)
    // Formula: target = PC + 4 + imm8, so imm8 = target - (br_pos + 4)
    // But from testing: delta_bytes = imm8 + 1, so imm8 = delta - 1 where delta = target - (br_pos + 3)
    int32_t delta = target - (int32_t)(br_pos + 3);
    int32_t imm = delta - 1;
    if (imm < 0 || imm > 0xFF) {
        ESP_LOGE(TAG, "patch_bcc_a8_a9_at: out of range br_pos=%u target=%d delta=%d imm=%d", (unsigned)br_pos, (int)target, (int)delta, (int)imm);
        return;
    }
    store_u8_exec(buf, br_pos + 2, (uint8_t)imm);  // imm8 is in byte 2
}

// Forward decl for literal pool (used by some emitters before the full definition)
typedef struct XtensaLiteralPool XtensaLiteralPool;

// NOP.N (2-byte)
static void emit_nop_n(XtensaJitContext* ctx) {
    // Verified by objdump: nop.n => halfword 0xF03D (bytes 3D F0)
    emit_u16(ctx, 0xF03D);
}

// NOP (3-byte)
static void emit_nop3(XtensaJitContext* ctx) {
    // Verified by objdump: nop => 0020f0 (bytes F0 20 00)
    emit_u8(ctx, 0xF0);
    emit_u8(ctx, 0x20);
    emit_u8(ctx, 0x00);
}

static void emit_align4_with_nops(XtensaJitContext* ctx) {
    // Align code position to 4 bytes.
    // Handle both odd and even misalignment cases:
    //   offset % 4 == 1: emit 3-byte NOP to reach 4-byte boundary
    //   offset % 4 == 2: emit 2-byte NOP.N to reach 4-byte boundary
    //   offset % 4 == 3: emit 3-byte NOP (to reach 6, mod 4 = 2), then 2-byte NOP.N
    //   offset % 4 == 0: already aligned
    uint32_t rem = ctx->offset & 3u;
    if (rem == 0) {
        return;
    } else if (rem == 1) {
        emit_nop3(ctx);  // +3 -> offset % 4 == 0
    } else if (rem == 2) {
        emit_nop_n(ctx); // +2 -> offset % 4 == 0
    } else { // rem == 3
        emit_nop3(ctx);  // +3 -> offset % 4 == 2
        emit_nop_n(ctx); // +2 -> offset % 4 == 0
    }
}

/* Xtensa zero-overhead LOOP.  LOOP starts at 2 mod 4; LEND is
   encoded as (target - (loop_pc + 4)) in byte 2. */
static void emit_align_loop_start(XtensaJitContext* ctx) {
    const uint32_t rem = ctx->offset & 3u;
    if (rem == 0u) {
        emit_nop_n(ctx);
    } else if (rem == 1u) {
        emit_nop3(ctx);
        emit_nop_n(ctx);
    } else if (rem == 3u) {
        emit_nop3(ctx);
    }
}

static uint32_t emit_loop_placeholder(XtensaJitContext* ctx, uint8_t ar) {
    if (ar > 15u) { ctx->error = true; return (uint32_t)ctx->offset; }
    const uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, 0x76u);
    emit_u8(ctx, (uint8_t)(0x80u | ar));
    emit_u8(ctx, 0u);
    return pos;
}

// JX a8 (absolute jump via register) (3-byte)
static void emit_jx_a8(XtensaJitContext* ctx) {
    // Verified by objdump: jx a8 => bytes A0 08 00
    emit_u8(ctx, 0xA0);
    emit_u8(ctx, 0x08);
    emit_u8(ctx, 0x00);
}

// BEQZ.N a8, target (2-byte) -- patchable
// Encoding derived from multiple objdump samples (a8 only):
//   word = 0x?88C / 0x?89C, where immediate imm5 encodes delta_bytes.
// We use the form emitted by the assembler for 'beqz a8, label' which becomes 'beqz.n'.
// imm = (delta_bytes - 2), where delta_bytes = target - pc_after_branch.
// imm is 5 bits (0..31) split as: imm[3:0] -> bits[15:12], imm[4] -> bit[4].
static uint32_t emit_beqz_n_a8_placeholder(XtensaJitContext* ctx) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u16(ctx, 0x088C); // imm=0 placeholder (beqz.n a8, +2)
    return pos;
}

static void patch_beqz_n_a8_at(uint8_t* buf, uint32_t br_pos, int32_t delta_bytes) {
    int32_t imm = delta_bytes - 2;
    if (imm < 0 || imm > 31) {
        ESP_LOGE(TAG, "patch_beqz_n_a8_at: delta=%d imm=%d OUT OF RANGE! br_pos=%u",
                 (int)delta_bytes, (int)imm, (unsigned)br_pos);
        return;
    }
    uint16_t ins = (uint16_t)(0x088C | ((imm & 0xF) << 12) | (imm & 0x10));
    store_u16_exec(buf, br_pos, ins);
}

// BEQZ.N with a selectable register (a8..a15), including vcache GPRs a12..a15.
static uint32_t emit_beqz_n_reg_placeholder(XtensaJitContext* ctx, uint8_t reg) {
    if (reg < 8u || reg > 15u) { ctx->error = true; return (uint32_t)ctx->offset; }
    const uint32_t pos = (uint32_t)ctx->offset;
    emit_u16(ctx, (uint16_t)(0x008Cu | ((uint16_t)reg << 8)));
    return pos;
}

static void patch_beqz_n_reg_at(uint8_t* buf, uint32_t br_pos, uint8_t reg, int32_t delta_bytes) {
    const int32_t imm = delta_bytes - 2;
    if (reg < 8u || reg > 15u || imm < 0 || imm > 31) {
        ESP_LOGE(TAG, "patch_beqz_n_reg_at: reg=%u delta=%d imm=%d OUT OF RANGE!",
                 (unsigned)reg, (int)delta_bytes, (int)imm);
        return;
    }
    const uint16_t ins = (uint16_t)(0x008Cu | ((uint16_t)reg << 8) |
                                    ((imm & 0x0F) << 12) | (imm & 0x10));
    store_u16_exec(buf, br_pos, ins);
}

// BEQZ a8, target (3-byte, wider range) -- patchable
// Derived from objdump for far branches:
//   beqz a8, L => word 0x195816 => bytes 16 58 19
// Displacement unit appears to be 16 bytes, relative to pc_after (3-byte insn).
static uint32_t emit_beqz_a8_placeholder(XtensaJitContext* ctx) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u8(ctx, 0x16);
    emit_u8(ctx, 0x58);
    emit_u8(ctx, 0x00);
    return pos;
}

static void patch_beqz_a8_at(uint8_t* buf, uint32_t br_pos, int32_t delta_bytes) {
    // pc_after = br_pos + 3
    // imm8 = floor(delta/16)
    if (delta_bytes < 0) return;
    uint32_t imm = (uint32_t)delta_bytes >> 4;
    if (imm > 0xFFu) return;
    // NOTE: IRAM does not support byte writes - use word RMW via store_u8_exec
    store_u8_exec(buf, br_pos + 2, (uint8_t)imm);
}

// BNEZ.N a8, target (2-byte) -- patchable (same imm encoding as BEQZ.N, different base opcode)
static uint32_t emit_bnez_n_a8_placeholder(XtensaJitContext* ctx) {
    uint32_t pos = (uint32_t)ctx->offset;
    emit_u16(ctx, 0x08CC); // imm=0 placeholder
    return pos;
}

static void patch_bnez_n_a8_at(XtensaJitContext* ctx, uint32_t br_pos, int32_t delta_bytes) {
    const int32_t imm = delta_bytes - 2;
    if (!ctx || !ctx->buffer || imm < 0 || imm > 31) {
        ESP_LOGE(TAG, "BNEZ.N a8 patch out of range: pos=%u delta=%d imm=%d",
                 (unsigned)br_pos, (int)delta_bytes, (int)imm);
        if (ctx) ctx->error = true;
        return;
    }
    const uint16_t ins = (uint16_t)(0x08CC | ((imm & 0x0F) << 12) | (imm & 0x10));
    store_u16_exec(ctx->buffer, br_pos, ins);
}

// ADDI aR, aS, imm8s (add immediate -128..127)
static void emit_addi(XtensaJitContext* ctx, uint8_t ar, uint8_t as, int8_t imm) {
    // Format verified by objdump:
    //   addi a8, a8, 100 => 64 c8 82 (bytes in memory order)
    //   addi a8, a9, 50  => 32 c9 82
    // 
    // Encoding (24-bit, little-endian):
    //   byte0 = (ar << 4) | 0x02   (ar in bits [7:4], opcode=2 in bits [3:0])
    //   byte1 = (op1 << 4) | as    (op1=0xC in bits [7:4], as in bits [3:0])
    //   byte2 = imm                (signed 8-bit immediate)
    //
    // As 24-bit word: ((imm & 0xFF) << 16) | (0xC0 << 8) | ((as & 0xF) << 8) | ((ar & 0xF) << 4) | 0x02
    //               = ((imm & 0xFF) << 16) | ((0xC0 | (as & 0xF)) << 8) | ((ar & 0xF) << 4) | 0x02
    uint32_t instr = (((uint8_t)imm) << 16) | ((0xC0 | (as & 0xF)) << 8) | ((ar & 0xF) << 4) | 0x02;
    emit_u24(ctx, instr);
}

/* Split large stack adjustments into encodable signed ADDI chunks. */
static void emit_addi_large(XtensaJitContext* ctx, uint8_t reg, int32_t delta) {
    while (delta > 112) { emit_addi(ctx, reg, reg, 112); delta -= 112; }
    while (delta < -112) { emit_addi(ctx, reg, reg, -112); delta += 112; }
    if (delta != 0) emit_addi(ctx, reg, reg, (int8_t)delta);
}

// ENTRY aS, framesize (windowed call entry)
// Xtensa encodes the frame size in 8-byte units across the upper 12 bits
// of the 24-bit instruction (0-4095 units, 0-32760 bytes).
static void emit_entry(XtensaJitContext* ctx, uint8_t as, uint16_t framesize_bytes) {
    // Known encodings: entry a1,16 => 36 21 00; entry a1,64 => 36 81 00.
    // Keep all frame-size bits: SSA spill frames commonly exceed 112 bytes.
    if (as == 1u && framesize_bytes >= 16u && framesize_bytes <= 32760u &&
        (framesize_bytes & 0x0Fu) == 0u) {
        const uint16_t frame_units = (uint16_t)(framesize_bytes / 8u);
        emit_u8(ctx, 0x36u);
        emit_u8(ctx, (uint8_t)(0x01u | ((frame_units & 0x0Fu) << 4)));
        emit_u8(ctx, (uint8_t)(frame_units >> 4));
        return;
    }
    ctx->error = true;
}

// RETW (windowed return)
static void emit_retw(XtensaJitContext* ctx) {
    // Verified by objdump: retw.n => bytes 1D F0
    emit_u16(ctx, 0xF01D);
}

// CALL8 offset (windowed call, offset in words, PC-relative)
static void emit_call8(XtensaJitContext* ctx, int32_t offset_bytes) {
    // CALL8 opcode 0x25 verified against xtensa-esp32-elf-gcc/objdump.
    int32_t offset_words = offset_bytes / 4;
    uint32_t instr = 0x000025 | (((uint32_t)offset_words & 0x3FFFF) << 6);
    emit_u24(ctx, instr);
}

// L32R a8, <literal_back>
// Verified by objdump:
//   NOPs=0  : ffff81  (bytes 81 FF FF)
//   NOPs=1  : fffe81  (bytes 81 FE FF)
// Encoding:
//   byte0 encodes target reg (we use a8 only => 0x81)
//   bytes1..2 are signed 16-bit offset_words (little-endian) relative to base = ((PC+3) & ~3)
static void emit_l32r_reg_back_to(XtensaJitContext* ctx, uint8_t ar,
                                  uintptr_t pc_abs, uintptr_t lit_abs) {
    if (ar >= 16u) { ctx->error = true; return; }
    const uintptr_t base = (pc_abs + 3u) & ~3u;
    const int32_t off_bytes = (int32_t)((intptr_t)lit_abs - (intptr_t)base);
    if ((off_bytes % 4) != 0) {
        ESP_LOGE(TAG, "l32r: off_bytes not aligned: pc=%p base=%p lit=%p off_bytes=%d", (void*)pc_abs, (void*)base, (void*)lit_abs, (int)off_bytes);
        ctx->error = true;
        return;
    }
    const int32_t off_words = off_bytes / 4;
    if (off_words < -32768 || off_words > 32767) {
        ESP_LOGE(TAG, "l32r: off_words out of range: pc=%p base=%p lit=%p off_words=%d", (void*)pc_abs, (void*)base, (void*)lit_abs, (int)off_words);
        ctx->error = true;
        return;
    }
    /* L32R: low nibble is opcode 1, high nibble selects destination GPR. */
    emit_u8(ctx, (uint8_t)((ar << 4) | 0x01u));
    emit_u8(ctx, (uint8_t)(off_words & 0xFF));
    emit_u8(ctx, (uint8_t)((off_words >> 8) & 0xFF));
}

static void emit_l32r_a8_back_to(XtensaJitContext* ctx, uintptr_t pc_abs,
                                 uintptr_t lit_abs) {
    emit_l32r_reg_back_to(ctx, 8u, pc_abs, lit_abs);
}

// CALLX8 a8
// Verified by objdump (.text bytes) for callx8 a8: 0008e0 => bytes E0 08 00
static void emit_callx8_a8(XtensaJitContext* ctx) {
    /* Preserve the current Value[] base across the call. The shared restore
       sites reload it from a1+36, which the main prologue only populates on
       the external (instance, v_regs) entry; internal-ABI invocations keep a
       scratch base in a6, so the restore must read what this call actually
       started with, not a stale incoming-argument slot. */
    emit_s32i(ctx, 6, 1, 36);
    emit_u8(ctx, 0xE0);
    emit_u8(ctx, 0x08);
    emit_u8(ctx, 0x00);
}

// ===== Literal pool manager (backward) =====
#define XTENSA_LIT_MAX 64

typedef struct {
    uint32_t value;
    uint32_t offset; // offset within code buffer
} XtensaLitEntry;

typedef struct XtensaLiteralPool {
    XtensaLitEntry entries[XTENSA_LIT_MAX];
    uint32_t count;
    bool has_pool; // whether we have emitted at least one pool
} XtensaLiteralPool;

static int lit_find(const XtensaLiteralPool* pool, uint32_t value) {
    for (uint32_t i = 0; i < pool->count; i++) {
        if (pool->entries[i].value == value) return (int)i;
    }
    return -1;
}

static int lit_add(XtensaLiteralPool* pool, uint32_t value) {
    if (pool->count >= XTENSA_LIT_MAX) return -1;
    pool->entries[pool->count] = (XtensaLitEntry){ .value = value, .offset = 0xFFFFFFFFu };
    return (int)(pool->count++);
}

// Emit unconditional jump (j) with a 16-bit immediate.
// Encoding verified by objdump:
//   j +4  => 0000c6 (bytes C6 00 00)
//   j +8  => 0001c6 (bytes C6 01 00)
//   j +12 => 0002c6 (bytes C6 02 00)
// Immediate encoding is in 4-byte units and is relative to the address *after* the 3-byte j instruction:
//   imm16 = (delta_bytes/4) - 1
// where delta_bytes = target - (pc_after_j)
static int32_t floor_div4(int32_t x) {
    // floor(x/4) for signed x (C division truncates toward 0).
    if (x >= 0) return x >> 2;
    int32_t ax = -x;
    return -((ax + 3) >> 2);
}

static int32_t compute_j_imm18_from_jpos(uint32_t j_pos, uint32_t target) {
    // Xtensa 'j' instruction encoding:
    //   target = PC + 4 + sign_extend(imm18)
    // where PC is the address of the 'j' instruction (NOT aligned!)
    // and imm18 is a RAW BYTE OFFSET.
    //
    // IMPORTANT: The formula does NOT mask PC to alignment!
    // This was verified by objdump testing:
    //   - j at PC=0 with imm=19 jumps to target=23 (0 + 4 + 19 = 23) ✓
    //   - j at PC=13 with imm=20 jumps to target=37 (13 + 4 + 20 = 37) ✓
    //
    // The 18-bit immediate is encoded as:
    //   byte0[7:6] = imm[1:0]
    //   byte1[7:0] = imm[9:2]
    //   byte2[7:0] = imm[17:10]
    
    int32_t imm = (int32_t)target - (int32_t)(j_pos + 4u);
    return imm;  // Return raw byte offset
}

static void emit_j_imm18(XtensaJitContext* ctx, int32_t imm18) {
    // Encode Xtensa 'j' instruction with 18-bit signed immediate (raw byte offset).
    //
    // Instruction format (3 bytes, little-endian):
    //   byte0 = 0x06 | (imm[1:0] << 6)
    //   byte1 = imm[9:2]
    //   byte2 = imm[17:10]
    //
    // Range check: imm18 is signed 18-bit, so -131072 to +131071
    if (imm18 < -131072 || imm18 > 131071) { 
        ESP_LOGE(TAG, "emit_j_imm18: imm out of 18-bit range: %d", (int)imm18);
        ctx->error = true; 
        return; 
    }
    
    uint32_t uimm = (uint32_t)imm18 & 0x3FFFFu;  // 18 bits
    uint8_t byte0 = 0x06u | (uint8_t)((uimm & 0x3u) << 6);       // opcode | imm[1:0]
    uint8_t byte1 = (uint8_t)((uimm >> 2) & 0xFFu);              // imm[9:2]
    uint8_t byte2 = (uint8_t)((uimm >> 10) & 0xFFu);             // imm[17:10]
    
    JIT_LOGI(TAG, "[j] off=%u imm=%d -> bytes %02X %02X %02X", 
             (unsigned)ctx->offset, (int)imm18, byte0, byte1, byte2);
    
    emit_u8(ctx, byte0);
    emit_u8(ctx, byte1);
    emit_u8(ctx, byte2);
}

static void emit_j_to_target(XtensaJitContext* ctx, uint32_t target) {
    uint32_t j_pos = (uint32_t)ctx->offset;
    int32_t imm = compute_j_imm18_from_jpos(j_pos, target);
    emit_j_imm18(ctx, imm);
}

static void emit_j_rel_bytes(XtensaJitContext* ctx, int32_t delta_bytes) {
    // Backward-compat helper: compute target from current position.
    uint32_t j_pos = (uint32_t)ctx->offset;
    uint32_t after_j = j_pos + 3u;
    uint32_t target = (uint32_t)((int32_t)after_j + delta_bytes);
    emit_j_to_target(ctx, target);
}

// Emit unconditional jump (j) forward by byte offset.
// Kept for literal-pool skipping code.
static void emit_j_fwd_bytes(XtensaJitContext* ctx, uint32_t bytes) {
    // We want to skip 'bytes' forward from the END of the j instruction (j_pos + 3),
    // so target = j_pos + 3 + bytes.
    //
    // IMPORTANT: We require that (j_pos + 3 + bytes) is 4-byte aligned (caller's responsibility).
    
    uint32_t j_pos = (uint32_t)ctx->offset;
    uint32_t target = j_pos + 3u + bytes;
    
    // Verify target is 4-byte aligned
    if ((target & 3u) != 0) {
        ESP_LOGE(TAG, "emit_j_fwd_bytes: target not 4-aligned! j_pos=%u bytes=%u target=%u",
                 (unsigned)j_pos, (unsigned)bytes, (unsigned)target);
        ctx->error = true;
        return;
    }
    
    // Use the unified imm calculation and encoding
    emit_j_to_target(ctx, target);
}

// Emit a patchable j placeholder (delta_bytes computed later). Returns patch position.
static uint32_t emit_j_placeholder(XtensaJitContext* ctx) {
    uint32_t pos = (uint32_t)ctx->offset;
    // Emit j with imm18=0 as placeholder (opcode 0x06, imm[1:0]=0 -> byte0=0x06)
    emit_u8(ctx, 0x06);
    emit_u8(ctx, 0x00);
    emit_u8(ctx, 0x00);
    return pos;
}

static void patch_j_at(uint8_t* buf, uint32_t j_pos, int32_t delta_bytes) {
    uint32_t target = (uint32_t)((int32_t)(j_pos + 3u) + delta_bytes);
    
    // Log alignment issue but don't abort - j can jump to any address
    if ((target & 3u) != 0) {
        JIT_LOGW(TAG, "patch_j_at: target not 4-byte aligned (ok for j): j_pos=%u delta=%d target=%u", 
                 (unsigned)j_pos, (int)delta_bytes, (unsigned)target);
    }
    
    int32_t imm = compute_j_imm18_from_jpos(j_pos, target);
    
    // Range check
    if (imm < -131072 || imm > 131071) {
        ESP_LOGE(TAG, "patch_j_at: imm out of 18-bit range: %d", (int)imm);
        return;
    }
    
    // Encode imm18 into 3 bytes:
    //   byte0 = 0x06 | (imm[1:0] << 6)
    //   byte1 = imm[9:2]
    //   byte2 = imm[17:10]
    uint32_t uimm = (uint32_t)imm & 0x3FFFFu;
    uint8_t byte0 = 0x06u | (uint8_t)((uimm & 0x3u) << 6);
    uint8_t byte1 = (uint8_t)((uimm >> 2) & 0xFFu);
    uint8_t byte2 = (uint8_t)((uimm >> 10) & 0xFFu);
    
    store_u8_exec(buf, j_pos + 0, byte0);
    store_u8_exec(buf, j_pos + 1, byte1);
    store_u8_exec(buf, j_pos + 2, byte2);
}

static void flush_literal_pool(XtensaJitContext* ctx, XtensaLiteralPool* pool) {
    JIT_LOGI(TAG, "[litpool] flush at off=%u", (unsigned)ctx->offset);
    // Emit only literals with offset unset.
    // IMPORTANT: literal pool is data and must NOT be executed.
    // We therefore emit a forward jump over the pool, then emit the pool bytes.

    // Compute how many bytes will be emitted.
    uint32_t new_count = 0;
    for (uint32_t i = 0; i < pool->count; i++) {
        if (pool->entries[i].offset == 0xFFFFFFFFu) new_count++;
    }
    if (new_count == 0) { pool->has_pool = true; return; }

    // Strategy: we want j to land on a 4-byte aligned address for clean code generation.
    // 
    // Layout after flush:
    //   [j instruction, 3 bytes]
    //   [pre-align padding, 0-3 bytes to align to 4]
    //   [literals, new_count * 4 bytes, 4-byte aligned]
    //   [post-align padding, 0-3 bytes to make total skip multiple of 4 AND land on 4-byte aligned]
    //   <- j lands here, this should be 4-byte aligned
    //
    // j encoding: j skips (skip_bytes) where skip_bytes must be multiple of 4.
    // j lands at: j_pos + 3 + skip_bytes
    // We want (j_pos + 3 + skip_bytes) % 4 == 0
    //
    // Let's compute:
    //   j_pos = ctx->offset (current)
    //   after_j = j_pos + 3
    //   pre_align = bytes to align after_j to 4
    //   literals_bytes = new_count * 4 (always multiple of 4)
    //   
    // After pre_align + literals, offset = after_j + pre_align + literals_bytes
    // This is 4-byte aligned because (after_j + pre_align) is 4-byte aligned and literals_bytes is multiple of 4.
    //
    // So if we set skip_bytes = pre_align + literals_bytes, then:
    //   landing = j_pos + 3 + skip_bytes = after_j + pre_align + literals_bytes
    // This is 4-byte aligned!
    //
    // But wait, skip_bytes must be multiple of 4 for j encoding.
    // pre_align can be 0,1,2,3, so skip_bytes = pre_align + literals_bytes may not be multiple of 4.
    //
    // Solution: add post_pad to make skip_bytes multiple of 4.
    //   skip_bytes = pre_align + literals_bytes + post_pad, where post_pad makes it multiple of 4.
    //   post_pad = (4 - ((pre_align + literals_bytes) % 4)) % 4
    //
    // Then landing = after_j + skip_bytes = after_j + pre_align + literals_bytes + post_pad
    // Is this 4-byte aligned?
    //   after_j % 4 can be anything (0,1,2,3)
    //   (after_j + pre_align) % 4 == 0 (by definition of pre_align)
    //   (after_j + pre_align + literals_bytes) % 4 == 0 (literals_bytes is multiple of 4)
    //   (after_j + pre_align + literals_bytes + post_pad) % 4 == post_pad % 4
    //
    // So landing is 4-byte aligned only if post_pad % 4 == 0, i.e., post_pad == 0.
    // But post_pad can be 0,1,2,3.
    //
    // NEW APPROACH: Always ensure skip_bytes is such that landing is 4-byte aligned.
    //   landing = j_pos + 3 + skip_bytes
    //   We want landing % 4 == 0.
    //   Minimum content = pre_align + literals_bytes
    //   We need skip_bytes >= minimum content AND skip_bytes % 4 == 0 AND (j_pos + 3 + skip_bytes) % 4 == 0.
    //
    // Since (j_pos + 3 + skip_bytes) % 4 == 0 and skip_bytes % 4 == 0:
    //   (j_pos + 3) % 4 == 0 is required for both conditions to be satisfied.
    //
    // But (j_pos + 3) % 4 can be anything! So we need to add extra padding.
    //
    // SIMPLEST FIX: Align ctx->offset to 4 BEFORE emitting j, so j_pos % 4 == 0.
    // Then after_j = j_pos + 3, after_j % 4 == 3.
    // pre_align = 1 (to get to 4-byte boundary).
    // skip_bytes = 1 + literals_bytes, which is NOT multiple of 4 unless literals_bytes % 4 == 3.
    // literals_bytes = new_count * 4, so literals_bytes % 4 == 0.
    // So skip_bytes = 1 + 0 = 1 (mod 4), not valid.
    //
    // OK let's try a different approach: pad to make skip_bytes work, then set ctx->offset to landing.
    
    // Current position
    uint32_t j_pos = (uint32_t)ctx->offset;
    
    // Literals
    uint32_t literals_bytes = new_count * 4u;
    
    // We need:
    // 1) skip_bytes >= content_bytes
    // 2) skip_bytes % 4 == 0 (for j encoding)
    // 3) (after_j + skip_bytes) % 4 == 0 (so landing is 4-byte aligned)
    //
    // Condition 3: (after_j + skip_bytes) % 4 == 0
    //   => skip_bytes % 4 == (4 - (after_j % 4)) % 4 == (4 - (after_j & 3)) & 3
    //
    // But condition 2 requires skip_bytes % 4 == 0.
    // So we need (4 - (after_j & 3)) & 3 == 0, i.e., after_j % 4 == 0.
    //
    // after_j = j_pos + 3. For after_j % 4 == 0, we need j_pos % 4 == 1.
    //
    // If j_pos % 4 != 1, conditions 2 and 3 cannot both be satisfied with same skip_bytes.
    //
    // SOLUTION: Add pre-j padding to make j_pos % 4 == 1, so after_j % 4 == 0.
    // Then skip_bytes % 4 == 0 automatically satisfies condition 3.
    
    // Compute pre-j padding to align j_pos to (j_pos % 4 == 1)
    uint32_t pre_j_pad = (1u - (j_pos & 3u)) & 3u;  // 0,1,2,3 to reach j_pos % 4 == 1
    
    // Adjusted positions
    uint32_t adj_j_pos = j_pos + pre_j_pad;
    uint32_t adj_after_j = adj_j_pos + 3u;  // adj_after_j % 4 == 0
    
    // Pre-align after adjusted j: since adj_after_j % 4 == 0, no pre-align needed
    uint32_t adj_pre_align = 0u;
    
    // Content bytes with adjusted pre-align
    uint32_t adj_content_bytes = adj_pre_align + literals_bytes;
    
    // skip_bytes must be >= adj_content_bytes AND multiple of 4
    uint32_t skip_bytes = (adj_content_bytes + 3u) & ~3u;
    if (skip_bytes < 4u) skip_bytes = 4u;
    
    // Post-padding = skip_bytes - adj_content_bytes
    uint32_t post_pad = skip_bytes - adj_content_bytes;
    
    // Landing position (should be 4-byte aligned)
    uint32_t landing = adj_after_j + skip_bytes;
    
    JIT_LOGI(TAG, "[litpool] new=%u pre_j=%u literals=%u post_pad=%u skip=%u landing=%u (land%%4=%u)", 
             (unsigned)new_count, (unsigned)pre_j_pad, (unsigned)literals_bytes, 
             (unsigned)post_pad, (unsigned)skip_bytes, (unsigned)landing, (unsigned)(landing & 3u));

    // Emit pre-j padding (NOPs) to align j_pos so that (j_pos + 3) % 4 == 0
    // IMPORTANT: Must use real NOP instructions, not zero bytes (0x00 is illegal instruction on Xtensa)
    // We need adj_after_j = adj_j_pos + 3 to be 4-byte aligned.
    // Loop until we reach this condition.
    {
        uint32_t cur_pos = (uint32_t)ctx->offset;
        uint32_t after_j_if_emit_now = cur_pos + 3u;
        
        // Keep emitting NOPs until (cur_pos + 3) % 4 == 0
        while ((after_j_if_emit_now & 3u) != 0 && !ctx->error) {
            // Choose NOP size based on how many bytes we need
            uint32_t need = (4u - (after_j_if_emit_now & 3u)) & 3u;
            if (need == 0) break;
            
            if (need >= 3 || need == 1) {
                // For need=1, we can't emit 1-byte NOP. Emit 3-byte NOP which will overshoot.
                // For need=3, emit 3-byte NOP exactly.
                emit_nop3(ctx);
            } else if (need == 2) {
                emit_nop_n(ctx);  // 2-byte NOP
            }
            
            cur_pos = (uint32_t)ctx->offset;
            after_j_if_emit_now = cur_pos + 3u;
        }
        
        // Update adjusted values
        adj_j_pos = cur_pos;
        adj_after_j = after_j_if_emit_now;
        
        // Recalculate skip_bytes and landing with updated positions
        adj_content_bytes = literals_bytes;  // no pre_align needed since adj_after_j % 4 == 0
        skip_bytes = (adj_content_bytes + 3u) & ~3u;
        if (skip_bytes < 4u) skip_bytes = 4u;
        post_pad = skip_bytes - adj_content_bytes;
        landing = adj_after_j + skip_bytes;
        
        JIT_LOGI(TAG, "[litpool] FINAL: j_pos=%u after_j=%u skip=%u landing=%u",
                 (unsigned)adj_j_pos, (unsigned)adj_after_j, (unsigned)skip_bytes, (unsigned)landing);
    }

    // Emit j that skips skip_bytes
    emit_j_fwd_bytes(ctx, skip_bytes);
    
    // CRITICAL: Flush word buffer after j instruction!
    // Without this, the j bytes may not be written to memory before we start
    // writing literals, causing corruption.
    emit_flush_words(ctx);

    // No pre-align needed after j since adj_after_j % 4 == 0

    // Emit literals (each 4 bytes)
    for (uint32_t i = 0; i < pool->count; i++) {
        if (pool->entries[i].offset != 0xFFFFFFFFu) continue;
        pool->entries[i].offset = (uint32_t)ctx->offset;
        uint32_t v = pool->entries[i].value;
        emit_u8(ctx, (uint8_t)(v & 0xFF));
        emit_u8(ctx, (uint8_t)((v >> 8) & 0xFF));
        emit_u8(ctx, (uint8_t)((v >> 16) & 0xFF));
        emit_u8(ctx, (uint8_t)((v >> 24) & 0xFF));
    }
    
    // Flush after literals too
    emit_flush_words(ctx);

    // Emit post-padding to reach landing point.
    // IMPORTANT: Use NOP instructions instead of 0x00 bytes!
    // On Xtensa, 0x00 is an illegal instruction opcode. Even though this padding
    // is inside the literal pool (data) and should never be executed, using valid
    // NOP opcodes is safer for debugging and in case of control flow bugs.
    // 
    // We emit NOP.N (2 bytes: 0x3D 0xF0) or fill with 0xF0 0x20 0x00 (3-byte NOP)
    // as needed to reach the landing point.
    {
        uint32_t pad_remaining = post_pad;
        while (pad_remaining > 0) {
            if (pad_remaining >= 3) {
                // Emit 3-byte NOP: F0 20 00
                emit_u8(ctx, 0xF0);
                emit_u8(ctx, 0x20);
                emit_u8(ctx, 0x00);
                pad_remaining -= 3;
            } else if (pad_remaining >= 2) {
                // Emit 2-byte NOP.N: 3D F0
                emit_u8(ctx, 0x3D);
                emit_u8(ctx, 0xF0);
                pad_remaining -= 2;
            } else {
                // 1 byte remaining - can't emit a valid 1-byte instruction on Xtensa.
                // This should not happen if our calculations are correct.
                // Use 0x00 as a fallback (will crash if executed, but this is a bug).
                ESP_LOGE(TAG, "[litpool] BUG: 1-byte post_pad remaining!");
                emit_u8(ctx, 0x00);
                pad_remaining -= 1;
            }
        }
    }

    // Verify we're at landing
    if (ctx->offset != landing && !ctx->error) {
        ESP_LOGE(TAG, "[litpool] offset mismatch: expected %u, got %u", (unsigned)landing, (unsigned)ctx->offset);
        ctx->error = true;
    }

    // ИСПРАВЛЕНИЕ: НЕ обновляем bc_to_native здесь!
    // bc_map должен указывать на НАЧАЛО опкода, а не на середину.
    // Если обновлять bc_map при каждом flush, то переходы к этому опкоду
    // будут приземляться на середину кода, пропуская начальные инструкции.
    // 
    // Переходы (BR, BR_IF) патчатся в КОНЦЕ компиляции функции и используют
    // bc_map для определения целевого адреса. Если bc_map указывает на середину
    // опкода, то часть кода будет пропущена.
    //
    // Старый код (УДАЛЁН):
    // if (ctx->bc_to_native && ctx->current_bc_off <= ctx->code_size) {
    //     ctx->bc_to_native[ctx->current_bc_off] = (uint32_t)ctx->offset;
    // }

    pool->has_pool = true;
}

static void emit_load_u32_to_reg(XtensaJitContext* ctx, XtensaLiteralPool* pool,
                                    uint8_t ar, uint32_t value) {
    if (ar >= 16u) { ctx->error = true; return; }
    int idx = lit_find(pool, value);
    if (idx < 0) {
        idx = lit_add(pool, value);
        if (idx < 0) {
            JIT_LOGW(TAG, "[lit] pool full (count=%u). flushing and starting new pool", (unsigned)pool->count);
            flush_literal_pool(ctx, pool);
            memset(pool->entries, 0, sizeof(pool->entries));
            pool->count = 0;
            pool->has_pool = true;
            idx = lit_add(pool, value);
        }
        JIT_LOGI(TAG, "[lit] Added new literal idx=%d value=0x%08X at pool->count=%u",
                 idx, (unsigned)value, (unsigned)pool->count);
    }
    if (idx < 0) { ctx->error = true; return; }
    if (pool->entries[idx].offset == 0xFFFFFFFFu) {
        JIT_LOGI(TAG, "[lit] Flushing pool for literal idx=%d value=0x%08X", idx, (unsigned)value);
        flush_literal_pool(ctx, pool);
        JIT_LOGI(TAG, "[lit] After flush: literal idx=%d offset=%u", idx, (unsigned)pool->entries[idx].offset);
    }
    const uintptr_t pc_abs = (uintptr_t)(ctx->buffer + ctx->offset);
    const uintptr_t lit_abs = (uintptr_t)(ctx->buffer + pool->entries[idx].offset);
    JIT_LOGI(TAG, "[L32R] reg=a%u idx=%d value=0x%08X pc_off=%u lit_off=%u",
             (unsigned)ar, idx, (unsigned)value, (unsigned)ctx->offset,
             (unsigned)pool->entries[idx].offset);
    emit_l32r_reg_back_to(ctx, ar, pc_abs, lit_abs);
}

static void emit_load_u32_to_a8(XtensaJitContext* ctx, XtensaLiteralPool* pool,
                                uint32_t value) {
    emit_load_u32_to_reg(ctx, pool, 8u, value);
}

static void emit_jump_to_target(XtensaJitContext* ctx, XtensaLiteralPool* lp, uint32_t target_off, bool prefer_abs) {
    (void)lp;
    (void)prefer_abs;
    // With per-instruction alignment, target_off is 4B-aligned.
    emit_j_to_target(ctx, target_off);
}

// ===== High-level: Call C helper =====
// CALL8 rel (PC-relative)
// We will prefer call8 when the offset fits, to avoid callx8 issues.
static void record_call_fixup(XtensaJitContext* ctx, uint32_t pos, uintptr_t target) {
    if (ctx->call_fixup_count == ctx->call_fixup_cap) {
        const uint32_t cap = ctx->call_fixup_cap ? ctx->call_fixup_cap * 2u : 32u;
        struct XtensaCallFixup *grown = (struct XtensaCallFixup*)
            heap_caps_realloc(ctx->call_fixups, (size_t)cap * sizeof(struct XtensaCallFixup), MALLOC_CAP_8BIT);
        if (!grown) { ctx->error = true; return; }
        ctx->call_fixups = grown;
        ctx->call_fixup_cap = cap;
    }
    ctx->call_fixups[ctx->call_fixup_count].pos = pos;
    ctx->call_fixups[ctx->call_fixup_count].target = target;
    ctx->call_fixup_count++;
}

static void patch_call8_at(uint8_t* buf, uint32_t pos, int32_t delta_bytes) {
    const uint32_t words = (uint32_t)(delta_bytes / 4) & 0x3FFFFu;
    const uint32_t instr = 0x000025u | (words << 6);
    store_u8_exec(buf, pos + 0, (uint8_t)(instr & 0xFFu));
    store_u8_exec(buf, pos + 1, (uint8_t)((instr >> 8) & 0xFFu));
    store_u8_exec(buf, pos + 2, (uint8_t)((instr >> 16) & 0xFFu));
}

/* Direct CALL8 displacements must survive a post-emission buffer move:
 * the shrink realloc can relocate the code block, and the repatch range
 * check runs against the final address. Only record direct calls that
 * keep a full 128KB safety margin below the CALL8 window; everything
 * closer to the limit falls back to an indirect CALLX8 at emission. */
#define XTENSA_CALL8_SAFE_MIN_WORDS (-98304LL)
#define XTENSA_CALL8_SAFE_MAX_WORDS (98303LL)

static void emit_call8_rel(XtensaJitContext* ctx, uintptr_t pc_abs, uintptr_t target_abs) {
    /* CALL8 displacement is signed 18-bit words from PC+4. */
    const int64_t delta = (int64_t)target_abs - ((int64_t)pc_abs + 4);
    if ((delta & 3) != 0) { ctx->error = true; return; }
    const int64_t words = delta / 4;
    if (words < XTENSA_CALL8_SAFE_MIN_WORDS || words > XTENSA_CALL8_SAFE_MAX_WORDS) {
        ctx->error = true;
        return;
    }
    record_call_fixup(ctx, ctx->offset, target_abs);
    if (ctx->error) return;
    emit_call8(ctx, (int32_t)delta);
}

#if ESPB_JIT_TRACE_BACKEDGES
static void emit_call_helper(XtensaJitContext* ctx, XtensaLiteralPool* pool, void* helper_func);

static void emit_trace_backedge(XtensaJitContext* ctx, XtensaLiteralPool* pool,
                                uint32_t source_bc, uint32_t target_bc, uint8_t opcode)
{
    emit_load_u32_to_a8(ctx, pool, source_bc);
    emit_mov_n(ctx, 10, 8);
    emit_load_u32_to_a8(ctx, pool, target_bc);
    emit_mov_n(ctx, 11, 8);
    emit_movi_n(ctx, 12, (int8_t)opcode);
    emit_call_helper(ctx, pool, (void*)&jit_xtensa_trace_backedge);
    // Restore the generated-code convention: a11 holds the v_regs pointer.
    emit_l32i(ctx, 11, 1, 8);
}
#endif

static void emit_call_direct_entry(XtensaJitContext* ctx, XtensaLiteralPool* pool, void* entry) {
    const uintptr_t target = (uintptr_t)entry;
    const uint32_t rem = ctx->offset & 3u;
    const uint32_t pad = rem == 0u ? 0u : (rem == 1u ? 3u : (rem == 2u ? 2u : 5u));
    if ((target & 3u) == 0u) {
        const uintptr_t aligned_pc = (uintptr_t)(ctx->buffer + ctx->offset + pad);
        const int64_t delta = (int64_t)target - ((int64_t)aligned_pc + 4);
        const int64_t words = delta / 4;
        if ((delta & 3) == 0 && words >= XTENSA_CALL8_SAFE_MIN_WORDS &&
            words <= XTENSA_CALL8_SAFE_MAX_WORDS) {
            if (pad) emit_align4_with_nops(ctx);
            const uintptr_t call_pc = (uintptr_t)(ctx->buffer + ctx->offset);
            emit_call8_rel(ctx, call_pc, target);
            if (!ctx->error) ESP_LOGI(TAG, "[XTENSA-DIRECT-CALL8] pc=%p target=%p delta=%ld",
                                      (void*)call_pc, entry, (long)(target - (call_pc + 4u)));
            return;
        }
    }
    emit_load_u32_to_a8(ctx, pool, (uint32_t)target);
    emit_callx8_a8(ctx);
}

static void emit_call_helper(XtensaJitContext* ctx, XtensaLiteralPool* pool, void* helper_func) {
    /* CALL8 window spills use the final 32 bytes of the caller's JIT frame. */
    uintptr_t tgt_abs = (uintptr_t)helper_func;
    /* Snapshot the current Value[] base so the post-call restore is valid for
       both entry ABIs (the main prologue only populates a1+36 on the external
       entry; internal-ABI frames keep a scratch base in a6). */
    emit_s32i(ctx, 6, 1, 36);
    /* pc_abs must be taken AFTER the snapshot store above: CALL8 is encoded
       relative to the address the instruction is actually emitted at, and the
       snapshot advances ctx->offset. */
    uintptr_t pc_abs = (uintptr_t)(ctx->buffer + ctx->offset);
    emit_call8_rel(ctx, pc_abs, tgt_abs);
    if (ctx->error) {
        /* Fallback: indirect callx8 uses the same reserved outgoing area. */
        ctx->error = false;
        emit_load_u32_to_a8(ctx, pool, (uint32_t)(uintptr_t)helper_func);
        emit_callx8_a8(ctx);
    }
    /* Some helper builds use call0 internally; restore the reserved Value[] base. */
    emit_l32i(ctx, 6, 1, 36);
}

// ===== Helper: Sync code cache =====
static void xtensa_sync_code(void* code, size_t size) {
    esp_cache_msync(code, size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
}

// ===== High-level helpers =====

// Load 32-bit immediate (using L32R literal pool if needed)
static void emit_load_imm32(XtensaJitContext* ctx, XtensaLiteralPool* pool, uint8_t ar, uint32_t imm32) {
    if (imm32 <= 15) {
        emit_movi_n(ctx, ar, (int8_t)imm32);
        return;
    }
    if ((int32_t)imm32 >= -2048 && (int32_t)imm32 <= 2047) {
        emit_movi(ctx, ar, (int16_t)(int32_t)imm32);
        return;
    }

    /* L32R supports every GPR; loading the destination directly preserves live a8 values. */
    emit_load_u32_to_reg(ctx, pool, ar, imm32);
}

// Load v_regs[rd] into register ar
static void emit_load_vreg(XtensaJitContext* ctx, uint8_t ar, uint8_t rd) {
    // a6 is the stable v_regs base for inline code. a11 is caller-saved and
    // may be overwritten by CALLX8 helpers (for example DIVU/REMU).
    uint16_t offset = rd * 8;
    emit_l32i(ctx, ar, 6, offset);
}

// Store register ar into v_regs[rd]
static void emit_store_vreg(XtensaJitContext* ctx, uint8_t ar, uint8_t rd) {
    // Keep the same stable base used by the other inline opcode emitters.
    uint16_t offset = rd * 8;
    emit_s32i(ctx, ar, 6, offset);
}

// ===== Debug helpers (opcode profiler) =====
#if ESPB_JIT_DUMP_USED_OPCODES
static uint32_t espb_jit_xtensa_debug_op_len(uint8_t o, const uint8_t* p, const uint8_t* e) {
    (void)p; (void)e;
    switch (o) {
        case 0x02: return 1 + 2;           // BR rel16
        case 0x03: return 1 + 1 + 2;       // BR_IF cond(u8) rel16
        case 0x04: {                       // BR_TABLE Ridx(u8), num_targets(u16), [targets:i16*num], default(i16)
            // Variable length: 1 + 1 + 2 + num_targets*2 + 2
            if (p + 3 > e) return 0;       // Need at least Ridx + num_targets
            uint16_t num_targets;
            memcpy(&num_targets, p + 1, sizeof(num_targets));
            return 1 + 1 + 2 + (size_t)num_targets * 2 + 2;
        }
        case 0x0A: return 1 + 2;           // CALL local_func_idx(u16)
        case 0x0B: return 1 + 1 + 2;       // CALL_INDIRECT Rfunc(u8), type_idx(u16)
        case 0x0D: return 1 + 1 + 2;       // CALL_INDIRECT_PTR Rfunc_ptr(u8), type_idx(u16)
        case 0x0F: return 1;               // END
        case 0x10: return 1 + 2;           // MOV.I8 (rd,rs)
        case 0x11: return 1 + 2;           // MOV.I16 (rd,rs)
        case 0x12: return 1 + 2;           // MOV.I32 (rd,rs)

        case 0x13: return 1 + 2;           // MOV.I64 (rd,rs)

        case 0x90: return 1 + 2;           // TRUNC.I64.I32 (rd,rs)

        case 0x18: return 1 + 1 + 4;       // LD_IMM32 (rd,u32)


        case 0x1A: return 1 + 1 + 4;       // LDC.F32.IMM (rd,imm32)
        case 0x1C: return 1 + 1 + 4;       // LDC.PTR.IMM (rd,imm32)
        case 0x1D: return 1 + 1 + 2;       // LD_GLOBAL_ADDR (rd,u16)
        case 0x1E: return 1 + 1 + 2;       // LD_GLOBAL (rd,u16)
        case 0x1F: return 1 + 2 + 1;       // ST_GLOBAL (u16,rs)
        case 0xA5: return 1 + 1 + 1;       // FPROMOTE (rd,rs)
        case 0xAC: return 1 + 1 + 1;       // CVT.F64.I32 (rd,rs)
        case 0x60: return 1 + 3;           // ADD.F32
        case 0x61: return 1 + 3;           // SUB.F32
        case 0x62: return 1 + 3;           // MUL.F32
        case 0x63: return 1 + 3;           // DIV.F32
        case 0x64: return 1 + 3;           // MIN.F32
        case 0x65: return 1 + 3;           // MAX.F32
        case 0x66: return 1 + 2;           // ABS.F32
        case 0x67: return 1 + 2;           // SQRT.F32
        case 0x6C: return 1 + 3;           // MIN.F64
        case 0x6D: return 1 + 3;           // MAX.F64
        case 0x6E: return 1 + 2;           // ABS.F64
        case 0x6F: return 1 + 2;           // SQRT.F64
        case 0x78: return 1 + 1 + 1 + 2;   // STORE.F32 (rs,ra,off16)
        case 0x79: return 1 + 1 + 1 + 2;   // STORE.F64 (rs,ra,off16)
        case 0x7A: return 1 + 1 + 1 + 2;   // STORE.PTR (rs,ra,off16)
        case 0x86: return 1 + 1 + 1 + 2;   // LOAD.F32 (rd,ra,off16)
        case 0x87: return 1 + 1 + 1 + 2;   // LOAD.F64 (rd,ra,off16)
        case 0x88: return 1 + 1 + 1 + 2;   // LOAD.PTR (rd,ra,off16)
        case 0x89: return 1 + 1 + 1 + 2;   // LOAD.BOOL (rd,ra,off16)
        case 0x92: return 1 + 1 + 1;       // TRUNC.I32.I8 (rd,rs)
        case 0x94: return 1 + 1 + 1;       // TRUNC.I32.I8 (alias)
        case 0x93: return 1 + 1 + 1;       // TRUNC.I32.I16 (rd,rs)
        case 0x95: return 1 + 1 + 1;       // TRUNC.I16.I8 (rd,rs)
        case 0x96: return 1 + 1 + 1;       // ZEXT.I8.I16 (rd,rs)
        case 0x97: return 1 + 1 + 1;       // ZEXT.I8.I32 (rd,rs)
        case 0x98: return 1 + 1 + 1;       // ZEXT.I8.I64 (rd,rs)
        case 0x99: return 1 + 1 + 1;       // ZEXT.I16.I32 (rd,rs)
        case 0x9C: return 1 + 1 + 1;       // SEXT.I8.I16 (rd,rs)
        case 0x9D: return 1 + 1 + 1;       // SEXT.I8.I32 (rd,rs)
        case 0x9E: return 1 + 1 + 1;       // SEXT.I8.I64 (rd,rs)
        case 0x9F: return 1 + 1 + 1;       // SEXT.I16.I32 (rd,rs)
        case 0xA0: return 1 + 1 + 1;       // SEXT.I16.I64 (rd,rs)
        case 0x21: return 1 + 3;           // SUB.I32 (rd,rs1,rs2); not RET
        case 0x30: return 1 + 3;           // ADD.I64 (rd,rs1,rs2)
        case 0x33: return 1 + 3;           // DIVS.I64 (rd,rs1,rs2)
        case 0x34: return 1 + 3;           // REMS.I64 (rd,rs1,rs2)
        case 0x37: return 1 + 3;           // REMU.I64 (rd,rs1,rs2)
        case 0x38: return 1 + 3;           // AND.I64 (rd,rs1,rs2)
        case 0x39: return 1 + 3;           // OR.I64 (rd,rs1,rs2)
        case 0x3A: return 1 + 3;           // XOR.I64 (rd,rs1,rs2)
        case 0x3B: return 1 + 3;           // SHL.I64 (rd,rs1,rs2)
        case 0x3E: return 1 + 2;           // NOT.I64 (rd,rs)
        case 0x40: return 1 + 3;           // ADD.I32.IMM8 (rd,rs,imm8)
        case 0x41: return 1 + 3;           // SUB.I32.IMM8 (rd,rs,imm8)
        case 0x42: return 1 + 3;           // MUL.I32.IMM8 (rd,rs,imm8)
        case 0x43: return 1 + 3;           // DIVS.I32.IMM8 (rd,rs,imm8)
        case 0x44: return 1 + 3;           // DIVU.I32.IMM8 (rd,rs,imm8)
        case 0x45: return 1 + 3;           // REMS.I32.IMM8 (rd,rs,imm8)
        case 0x46: return 1 + 3;           // REMU.I32.IMM8 (rd,rs,imm8)
        case 0x47: return 1 + 3;           // SHRS.I32.IMM8 (rd,rs,imm8)
        case 0x48: return 1 + 3;           // SHRU.I32.IMM8 (rd,rs,imm8)
        case 0x49: return 1 + 3;           // AND.I32.IMM8 (rd,rs,imm8)
        case 0x4A: return 1 + 3;           // OR.I32.IMM8 (rd,rs,imm8)
        case 0x4B: return 1 + 3;           // XOR.I32.IMM8 (rd,rs,imm8)
        case 0x50: return 1 + 3;           // ADD.I64.IMM8 (rd,rs,imm8)
        case 0x51: return 1 + 3;           // SUB.I64.IMM8 (rd,rs,imm8)
        case 0x52: return 1 + 3;           // MUL.I64.IMM8 (rd,rs,imm8)
        case 0x53: return 1 + 3;           // DIVS.I64.IMM8 (rd,rs,imm8)
        case 0x54: return 1 + 3;           // DIVU.I64.IMM8 (rd,rs,imm8)
        case 0x55: return 1 + 3;           // REMS.I64.IMM8 (rd,rs,imm8)
        case 0x56: return 1 + 3;           // REMU.I64.IMM8 (rd,rs,imm8)
        case 0x58: return 1 + 3;           // SHRU.I64.IMM8 (rd,rs,imm8)
        case 0xC0: return 1 + 3;           // CMP group (rd,r1,r2)
        case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5:
        case 0xC6: case 0xC7: case 0xC8: case 0xC9:
            return 1 + 3;
        case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE:
        case 0xCF: case 0xD0: case 0xD1: case 0xD2: case 0xD3:
            return 1 + 3;
        case 0xBD: return 1 + 2;           // INTTOPTR Rd(u8), Rs(u8)
        case 0xBE: case 0xBF: case 0xD4: case 0xD5: case 0xD6:
            return 1 + 4;                  // SELECT.* (rd,cond,true,false)
        case 0x09:
            // CALL_IMPORT is variable-length; for profiling we skip idx(u16) and let the next step resync.
            // If you need exact loop histogram for CALL_IMPORT-heavy loops, extend decoding here.
            return 1 + 2;
        default:
            return 1;
    }
}
#endif

// ===== Main compile function =====

/* Conservative bytecode decoder for the Xtensa vreg-cache eligibility scan.
 * Operand sizes come from the shared authoritative table; 0xFF means unknown
 * and disables the optimization. */

static bool xtensa_vcache_scan_blocks(const uint8_t *code, size_t code_size,
                                       uint8_t *block_map, size_t *blocked_at,
                                       uint8_t *blocked_opcode)
{
    size_t pc = 0, fail_offset = 0;
    uint8_t fail_opcode = 0;
    while (pc < code_size) {
        const size_t source = pc;
        const uint8_t op = code[pc++];
        fail_offset = source;
        fail_opcode = op;
        block_map[source] |= 0x80u; /* instruction boundary */
        if (op == 0x02 || op == 0x03) {
            const size_t need = op == 0x02 ? 2u : 3u;
            if (need > code_size - pc) goto undecodable;
            if (op == 0x03) ++pc; /* condition vreg */
            int16_t rel;
            memcpy(&rel, code + pc, sizeof(rel));
            pc += sizeof(rel);
            const int32_t target = (int32_t)source + (int32_t)rel;
            if (target < 0 || target > (int32_t)code_size) goto undecodable;
            block_map[(size_t)target] |= 0x01u;
            continue;
        }
        if (op == 0x04) { /* BR_TABLE: index, count, targets[], default */
            if (code_size - pc < 3u) goto undecodable;
            ++pc; /* index vreg */
            uint16_t count;
            memcpy(&count, code + pc, sizeof(count));
            pc += sizeof(count);
            const size_t target_count = (size_t)count + 1u;
            if (target_count > (code_size - pc) / 2u) goto undecodable;
            // BR_TABLE offsets are relative to the PC after the complete table,
            // including its default target entry.
            const size_t table_end = pc + target_count * sizeof(int16_t);
            for (size_t i = 0; i < target_count; ++i) {
                int16_t rel;
                memcpy(&rel, code + pc + i * sizeof(int16_t), sizeof(rel));
                const int32_t target = (int32_t)table_end + (int32_t)rel;
                if (target < 0 || target > (int32_t)code_size) goto undecodable;
                block_map[(size_t)target] |= 0x01u;
            }
            pc = table_end;
            continue;
        }
        if (op == 0x09) { /* CALL_IMPORT with optional typed variadic tail */
            if (code_size - pc < 2u) goto undecodable;
            pc += 2;
            if (pc < code_size && code[pc] == 0xAA) {
                if (code_size - pc < 2u) goto undecodable;
                const size_t tail_size = 2u + code[pc + 1];
                if (tail_size > code_size - pc) goto undecodable;
                pc += tail_size;
            }
            continue;
        }
        if (op == 0xFC) {
            if (pc >= code_size) goto undecodable;
            const uint8_t subop = code[pc++];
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
                default: goto undecodable;
            }
            if (operand_bytes > code_size - pc) goto undecodable;
            pc += operand_bytes;
            continue;
        }
        const uint8_t operand_bytes = espb_jit_opcode_operand_size(op);
        if (operand_bytes == 0xFF || operand_bytes > code_size - pc) goto undecodable;
        pc += operand_bytes;
    }
    block_map[code_size] |= 0x80u;
    for (size_t i = 0; i <= code_size; ++i) {
        if ((block_map[i] & 0x01u) && !(block_map[i] & 0x80u)) {
            if (blocked_at) *blocked_at = i;
            if (blocked_opcode) *blocked_opcode = code[i < code_size ? i : 0];
            return false; /* a branch target must be an instruction boundary */
        }
    }
    return true;

undecodable:
    if (blocked_at) *blocked_at = fail_offset;
    if (blocked_opcode) *blocked_opcode = fail_opcode;
    return false;
}



typedef struct {
    uint16_t offset;
    uint16_t target_offset;
    uint8_t read_lo, write_lo;
    uint8_t read_hi, write_hi;
    uint8_t i32_write;
    /* Persistent common decoded record; backend masks/call metadata stay local. */
    EspbJitIRDecodedInsn decoded;
    uint8_t call_index;  /* 0xFF when this instruction is not a call */
    uint8_t barrier;     /* generic emitter uses Value[] and may clobber a8-a15 */
} XtensaNoSpillInsn;

typedef struct {
    uint16_t offset;
    uint8_t save_lo, save_hi;
    uint8_t reload_lo, reload_hi;
    uint8_t arg_count;
    uint8_t has_result;
    uint8_t is_import;
} XtensaNoSpillCallSite;

typedef struct {
    uint16_t header_off;
    uint16_t end_off;
    uint16_t init_off;
    uint16_t cmp_off;
    uint16_t br_if_off;
    uint16_t inc_off;
    uint16_t backedge_off;
    uint16_t exit_stub_off;
    uint8_t counter_reg;
    uint8_t bound_reg;
    int8_t count_adjust;
    uint8_t enabled;
} XtensaNoSpillLoop;

typedef struct {
    uint8_t phys_lo[64];
    uint8_t phys_hi[64];
    uint8_t livein_lo;
    uint8_t livein_hi;
    uint8_t high_clear_mask;
    uint16_t used_phys_mask;
    uint8_t phys_count;
    uint8_t max_pressure;
    uint8_t call_count;
    /* 1 while every decoded opcode's lowering is proven free of CALL8
       emission and free of a12-a15 writes outside the allocation plan. */
    uint8_t call8_free_lowering;
    uint8_t reserve_a8;
    XtensaNoSpillCallSite calls[32];
    uint16_t barrier_count;
    uint16_t barrier_offsets[192];
    uint8_t barrier_save_lo[192];
    uint8_t barrier_save_hi[192];
    uint8_t barrier_reload_lo[192];
    uint8_t barrier_reload_hi[192];
    /* Bytecode-offset bitmap: CMP result is dead after an immediately following BR_IF. */
    uint8_t fused_cmp_bits[256];
    /*
     * Barrier masks are stored per barrier ordinal instead of per
     * instruction: only call/helper/bridge boundaries carry nonzero masks,
     * so five inline per-instruction u64 arrays would waste ~7.5 KiB of the
     * map. ssa_insn_barrier_ordinal maps an SSA instruction index to its
     * compacted ordinal (XTENSA_SSA_BARRIER_NONE when the instruction has
     * no barrier masks); ssa_barrier_masks holds XTENSA_SSA_BARRIER_MASK_STRIDE
     * u64 masks per ordinal (save, reload, i64, save_i64, reload_i64).
     */
    uint8_t ssa_insn_barrier_ordinal[256];
    uint64_t *ssa_barrier_masks;
    uint16_t ssa_barrier_mask_count;
    uint16_t ssa_barrier_mask_capacity;
    XtensaNoSpillLoop loop;
    /*
     * Per-instruction SSA locations:
     * [0..63] vreg lo, [64..127] vreg hi,
     * [128..133] operand0..2 lo/hi, [134..137] result0..1 lo/hi.
     */
    uint8_t *ssa_insn_phys_maps; /* [ssa_insn_count][138] */
    uint16_t *ssa_insn_spill_slots; /* [ssa_insn_count][64], NO_SPILL if resident */
    uint8_t ssa_insn_read_lo[256], ssa_insn_read_hi[256];
    uint8_t ssa_insn_write_lo[256], ssa_insn_write_hi[256];
    uint8_t ssa_insn_operand_count[256], ssa_insn_result_count[256];
    uint8_t ssa_insn_bridge[256]; /* exact Value[] bridge for distinct use/def locations */
    uint8_t ssa_insn_operand_regs[256][3], ssa_insn_result_regs[256][2];
    uint8_t ssa_insn_operand_widths[256][3], ssa_insn_result_widths[256][2];
    /* Explicit SSA spill locations are independent of the legacy vreg view. */
    uint16_t ssa_insn_operand_spills[256][3];
    uint16_t ssa_insn_result_spills[256][2];
    uint16_t ssa_entry_spill_slots[64];
    uint64_t ssa_entry_arg_mask;
    uint64_t ssa_entry_i64_mask;
    uint16_t ssa_spill_count;
    uint16_t ssa_frame_size;
    uint16_t ssa_block_count;
    uint16_t ssa_phi_count;
    uint16_t ssa_insn_offsets[256];
    uint16_t ssa_insn_count;
    uint8_t ssa_current_index;
    uint8_t ssa_current_valid;
    uint8_t ssa_current_spill;
    uint8_t ssa_register_count;
} XtensaNoSpillMap;

#define XTENSA_SSA_INSN_MAP_STRIDE 138u
#define XTENSA_SSA_INSN_OPERAND_OFFSET 128u
#define XTENSA_SSA_INSN_RESULT_OFFSET 134u

#define XTENSA_SSA_BARRIER_NONE 0xFFu
#define XTENSA_SSA_BARRIER_MASK_SAVE 0u
#define XTENSA_SSA_BARRIER_MASK_RELOAD 1u
#define XTENSA_SSA_BARRIER_MASK_I64 2u
#define XTENSA_SSA_BARRIER_MASK_SAVE_I64 3u
#define XTENSA_SSA_BARRIER_MASK_RELOAD_I64 4u
#define XTENSA_SSA_BARRIER_MASK_STRIDE 5u

static inline uint64_t xtensa_ssa_barrier_mask_get(
    const XtensaNoSpillMap *map, uint8_t index, uint8_t which)
{
    if (!map || !map->ssa_barrier_masks ||
        which >= XTENSA_SSA_BARRIER_MASK_STRIDE ||
        index >= map->ssa_insn_count) return 0u;
    const uint8_t ordinal = map->ssa_insn_barrier_ordinal[index];
    if (ordinal == XTENSA_SSA_BARRIER_NONE) return 0u;
    return map->ssa_barrier_masks[
        (size_t)ordinal * XTENSA_SSA_BARRIER_MASK_STRIDE + which];
}

/*
 * Return the five-slot mask block for an instruction, creating its barrier
 * ordinal on first touch. Returns false only on allocation failure; callers
 * inside the allocator treat that like any other analysis failure.
 */
static bool xtensa_ssa_barrier_mask_ensure(
    XtensaNoSpillMap *map, uint8_t index, uint64_t **out)
{
    if (!map || !out ||
        (size_t)index >= sizeof(map->ssa_insn_barrier_ordinal))
        return false;
    uint8_t ordinal = map->ssa_insn_barrier_ordinal[index];
    if (ordinal == XTENSA_SSA_BARRIER_NONE) {
        if (map->ssa_barrier_mask_count >= map->ssa_barrier_mask_capacity) {
            const uint16_t new_cap = (uint16_t)(
                map->ssa_barrier_mask_capacity != 0u ?
                map->ssa_barrier_mask_capacity * 2u : 8u);
            uint64_t *grown = (uint64_t *)heap_caps_realloc(
                map->ssa_barrier_masks,
                (size_t)new_cap * XTENSA_SSA_BARRIER_MASK_STRIDE *
                    sizeof(uint64_t),
                MALLOC_CAP_8BIT);
            if (!grown) return false;
            map->ssa_barrier_masks = grown;
            map->ssa_barrier_mask_capacity = new_cap;
        }
        ordinal = (uint8_t)map->ssa_barrier_mask_count++;
        map->ssa_insn_barrier_ordinal[index] = ordinal;
        memset(&map->ssa_barrier_masks[
                   (size_t)ordinal * XTENSA_SSA_BARRIER_MASK_STRIDE],
               0, XTENSA_SSA_BARRIER_MASK_STRIDE * sizeof(uint64_t));
    }
    *out = &map->ssa_barrier_masks[
        (size_t)ordinal * XTENSA_SSA_BARRIER_MASK_STRIDE];
    return true;
}

static inline uint8_t xtensa_ssa_operand_phys(
    const XtensaNoSpillMap *map, uint8_t operand, bool high, uint8_t vreg)
{
    if (map && map->ssa_current_valid && map->ssa_insn_phys_maps &&
        operand < 3u) {
        const size_t index = map->ssa_current_index;
        if (operand < map->ssa_insn_operand_count[index]) {
            const size_t offset = (size_t)index *
                XTENSA_SSA_INSN_MAP_STRIDE + XTENSA_SSA_INSN_OPERAND_OFFSET +
                (size_t)operand * 2u + (high ? 1u : 0u);
            if (map->ssa_insn_operand_regs[index][operand] != vreg) {
                ESP_LOGE(TAG, "[SSA-PHYS-MISMATCH] kind=operand idx=%u operand=%u asked_vreg=%u map_vreg=%u phys=a%u",
                         (unsigned)index, (unsigned)operand, (unsigned)vreg,
                         (unsigned)map->ssa_insn_operand_regs[index][operand],
                         (unsigned)map->ssa_insn_phys_maps[offset]);
            }
            /* NO_PHYS for a described operand is an intentional spill or an
             * allocator rejection; never substitute another SSA generation. */
            return map->ssa_insn_phys_maps[offset];
        }
    }
    /* Legacy instructions without explicit operand metadata retain their
     * compatibility-vreg view. */
    if (!map || vreg >= 64u) return ESPB_XTENSA_SSA_NO_PHYS;
    return high ? map->phys_hi[vreg] : map->phys_lo[vreg];
}

/*
 * Materialize an explicit SSA operand into emitter scratch registers without
 * consulting the merged bytecode-vreg compatibility view. Helper opcodes and
 * atomics consume Value[] at their ABI boundary, but their inputs may be a
 * newer SSA generation or an independent spill slot.
 */
static bool xtensa_ssa_emit_operand_to_reg(
    XtensaJitContext *ctx, const XtensaNoSpillMap *map,
    uint8_t index, uint8_t operand, uint8_t dst_lo, uint8_t dst_hi)
{
    if (!ctx || !map || !map->ssa_current_valid ||
        !map->ssa_insn_phys_maps || index >= map->ssa_insn_count ||
        operand >= map->ssa_insn_operand_count[index] || dst_lo >= 16u)
        return false;

    const uint8_t width = map->ssa_insn_operand_widths[index][operand];
    const uint16_t spill = map->ssa_insn_operand_spills[index][operand];
    const size_t phys_off = (size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
        XTENSA_SSA_INSN_OPERAND_OFFSET + (size_t)operand * 2u;
    const uint8_t phys_lo = map->ssa_insn_phys_maps[phys_off];
    const uint8_t phys_hi = map->ssa_insn_phys_maps[phys_off + 1u];

    if (width == 64u || ctx->current_bc_off == 0u) {
        JIT_LOGD(TAG, "[SSA-OPERAND-MATERIALIZE] bc=%u index=%u operand=%u width=%u spill=%u phys=%u/%u dst=%u/%u",
                 (unsigned)ctx->current_bc_off, (unsigned)index,
                 (unsigned)operand, (unsigned)width, (unsigned)spill,
                 (unsigned)phys_lo, (unsigned)phys_hi,
                 (unsigned)dst_lo, (unsigned)dst_hi);
    }

    if (spill != ESPB_XTENSA_SSA_NO_SPILL) {
        const uint16_t off = (uint16_t)(64u + spill * 8u);
        emit_l32i(ctx, dst_lo, 1u, off);
        if (width == 64u) {
            if (dst_hi >= 16u) return false;
            emit_l32i(ctx, dst_hi, 1u, (uint16_t)(off + 4u));
        }
        return !ctx->error;
    }

    if (phys_lo >= 16u) return false;
    if (width == 64u && (phys_hi >= 16u || dst_hi >= 16u)) return false;
    /*
     * A 64-bit source pair may overlap its destination (the atomic helper
     * staging maps resident I64 values to a10/a12 while the helper ABI
     * receives them in a12/a13). Copy the high word before the low word
     * whenever the high source is about to be overwritten as the low
     * destination; otherwise the high half would receive the low value.
     */
    const bool hi_first = width == 64u && phys_lo != dst_lo &&
        phys_hi == dst_lo;
    if (hi_first) emit_mov_n(ctx, dst_hi, phys_hi);
    if (phys_lo != dst_lo) emit_mov_n(ctx, dst_lo, phys_lo);
    if (width == 64u && !hi_first && phys_hi != dst_hi)
        emit_mov_n(ctx, dst_hi, phys_hi);
    return !ctx->error;
}

static inline uint8_t xtensa_ssa_result_phys(
    const XtensaNoSpillMap *map, uint8_t result, bool high, uint8_t vreg)
{
    if (map && map->ssa_current_valid && map->ssa_insn_phys_maps &&
        result < 2u) {
        const size_t index = map->ssa_current_index;
        if (result < map->ssa_insn_result_count[index]) {
            const size_t offset = (size_t)index *
                XTENSA_SSA_INSN_MAP_STRIDE + XTENSA_SSA_INSN_RESULT_OFFSET +
                (size_t)result * 2u + (high ? 1u : 0u);
            if (map->ssa_insn_result_regs[index][result] != vreg) {
                ESP_LOGE(TAG, "[SSA-PHYS-MISMATCH] kind=result idx=%u result=%u asked_vreg=%u map_vreg=%u phys=a%u",
                         (unsigned)index, (unsigned)result, (unsigned)vreg,
                         (unsigned)map->ssa_insn_result_regs[index][result],
                         (unsigned)map->ssa_insn_phys_maps[offset]);
            }
            /* A described spilled definition stays NO_PHYS; it cannot inherit
             * the previous generation's bytecode-register assignment. */
            return map->ssa_insn_phys_maps[offset];
        }
    }
    /* Missing result metadata uses the legacy vreg view until that opcode's
     * decoder supplies a complete per-value definition record. */
    if (!map || vreg >= 64u) return ESPB_XTENSA_SSA_NO_PHYS;
    return high ? map->phys_hi[vreg] : map->phys_lo[vreg];
}

/* Diagnostic materialization of a 0xFC helper argument from its exact SSA
   location; mirrors the XTENSA_VCACHE_LOAD fast path with logging. */
/* Materialize a 0xFC helper argument set from exact SSA locations. The
   emission order is conflict-aware: an operand whose SSA physical location
   is another operand's ABI destination register is moved first (or through
   a15 when the sources form a cycle), so no argument reads a value that an
   earlier materialization already overwrote. */
static bool xtensa_ssa_fc_arg_loc(
    const XtensaNoSpillMap* map, uint64_t* used_mask,
    uint8_t vreg, uint8_t* operand, uint16_t* spill, uint8_t* phys)
{
    *operand = 0xFFu;
    if (!map || !map->ssa_current_valid) return false;
    const uint8_t si = map->ssa_current_index;
    const uint8_t count = map->ssa_insn_operand_count[si];
    for (uint8_t oi = 0; oi < count; ++oi) {
        if (oi < 64u && (*used_mask & (UINT64_C(1) << oi)) == 0u &&
            map->ssa_insn_operand_regs[si][oi] == vreg) {
            *operand = oi;
            break;
        }
    }
    if (*operand == 0xFFu) {
        for (uint8_t oi = 0; oi < count; ++oi) {
            if (map->ssa_insn_operand_regs[si][oi] == vreg) {
                *operand = oi;
                break;
            }
        }
    }
    if (*operand == 0xFFu) return false;
    *used_mask |= (UINT64_C(1) << *operand);
    const size_t phys_off = (size_t)si * XTENSA_SSA_INSN_MAP_STRIDE +
        XTENSA_SSA_INSN_OPERAND_OFFSET + (size_t)(*operand) * 2u;
    *spill = map->ssa_insn_operand_spills[si][*operand];
    *phys = map->ssa_insn_phys_maps[phys_off];
    return map->ssa_insn_operand_widths[si][*operand] != 64u;
}

/* Diagnostic: locate the reaching definition of a 0xFC helper argument and
   log its SSA location next to the use location, so a def/use location
   mismatch (the suspected cause of corrupted helper arguments) is visible
   directly in CI logs. */
static void xtensa_ssa_fc_arg_log_def(
    const XtensaNoSpillMap* map, uint8_t vreg, uint8_t operand,
    uint32_t bc, uint8_t use_phys, uint16_t use_spill)
{
    if (!map || !map->ssa_current_valid || !map->ssa_insn_phys_maps) return;
    const uint8_t si = map->ssa_current_index;
    for (uint16_t di = si; di > 0u; ) {
        --di;
        uint8_t rc = map->ssa_insn_result_count[di];
        if (rc > 2u) rc = 2u;
        for (uint8_t ri = 0; ri < rc; ++ri) {
            if (map->ssa_insn_result_regs[di][ri] != vreg) continue;
            const size_t off = (size_t)di * XTENSA_SSA_INSN_MAP_STRIDE +
                XTENSA_SSA_INSN_RESULT_OFFSET + (size_t)ri * 2u;
            JIT_LOGD(TAG, "[SSA-FC-DEF] bc=%u vreg=%u operand=%u use=a%u/%u def_bc=%u def_index=%u def=a%u/%u",
                     (unsigned)bc, (unsigned)vreg, (unsigned)operand,
                     (unsigned)use_phys, (unsigned)use_spill,
                     (unsigned)map->ssa_insn_offsets[di], (unsigned)di,
                     (unsigned)map->ssa_insn_phys_maps[off],
                     (unsigned)map->ssa_insn_phys_maps[off + 1u]);
            return;
        }
    }
    JIT_LOGD(TAG, "[SSA-FC-DEF] bc=%u vreg=%u operand=%u use=a%u/%u def=livein",
             (unsigned)bc, (unsigned)vreg, (unsigned)operand,
             (unsigned)use_phys, (unsigned)use_spill);
}

static void xtensa_ssa_load_fc_args(
    XtensaJitContext* ctx, XtensaNoSpillMap* map,
    uint64_t* used_mask,
    const uint8_t* vregs, const uint8_t* dsts, uint8_t count,
    const char* const* tags)
{
    uint8_t operand[3];
    uint16_t spill[3];
    uint8_t phys[3];
    bool described[3];
    bool done[3];
    if (count > 3u) count = 3u;
    for (uint8_t i = 0; i < count; ++i) {
        done[i] = false;
        described[i] = xtensa_ssa_fc_arg_loc(map, used_mask, vregs[i],
                                             &operand[i], &spill[i], &phys[i]);
        if (described[i])
            xtensa_ssa_fc_arg_log_def(map, vregs[i], operand[i],
                                      (uint32_t)ctx->current_bc_off,
                                      phys[i], spill[i]);
    }
    for (uint8_t placed = 0; placed < count; ) {
        uint8_t chosen = 0xFFu;
        bool via_scratch = false;
        uint8_t scratch_reg = 15u;
        for (uint8_t i = 0; i < count; ++i) {
            if (done[i]) continue;
            if (described[i] && spill[i] == ESPB_XTENSA_SSA_NO_SPILL &&
                phys[i] != dsts[i]) {
                bool unsafe = false;
                for (uint8_t j = 0; j < count; ++j) {
                    if (j == i || done[j] || !described[j] ||
                        spill[j] != ESPB_XTENSA_SSA_NO_SPILL) continue;
                    if (phys[j] == dsts[i]) { unsafe = true; break; }
                }
                if (!unsafe) { chosen = i; break; }
            }
        }
        if (chosen == 0xFFu) {
            uint8_t scratch = 0xFFu;
            static const uint8_t scratch_candidates[4] = { 15u, 14u, 13u, 9u };
            for (uint8_t s = 0; s < 4u && scratch == 0xFFu; ++s) {
                const uint8_t cand = scratch_candidates[s];
                bool busy = false;
                for (uint8_t j = 0; j < count; ++j) {
                    if (done[j] || !described[j] ||
                        spill[j] != ESPB_XTENSA_SSA_NO_SPILL) continue;
                    if (phys[j] == cand) { busy = true; break; }
                }
                if (!busy) scratch = cand;
            }
            for (uint8_t i = 0; i < count; ++i) {
                if (done[i]) continue;
                if (described[i] && spill[i] == ESPB_XTENSA_SSA_NO_SPILL &&
                    phys[i] != dsts[i]) {
                    chosen = i;
                    via_scratch = true;
                    break;
                }
            }
            scratch_reg = scratch;
        }
        if (chosen == 0xFFu) {
            for (uint8_t i = 0; i < count; ++i) {
                if (!done[i]) { chosen = i; break; }
            }
        }
        const uint8_t i = chosen;
        done[i] = true;
        ++placed;
        if (described[i] && spill[i] != ESPB_XTENSA_SSA_NO_SPILL) {
            JIT_LOGD(TAG, "[SSA-FC-ARG] tag=%s bc=%u vreg=%u operand=%u spill=%u dst=a%u",
                     tags[i], (unsigned)ctx->current_bc_off, (unsigned)vregs[i],
                     (unsigned)operand[i], (unsigned)spill[i], (unsigned)dsts[i]);
            emit_l32i(ctx, dsts[i], 1u, (uint16_t)(64u + (uint32_t)spill[i] * 8u));
        } else if (described[i]) {
            JIT_LOGD(TAG, "[SSA-FC-ARG] tag=%s bc=%u vreg=%u operand=%u phys=a%u%s dst=a%u",
                     tags[i], (unsigned)ctx->current_bc_off, (unsigned)vregs[i],
                     (unsigned)operand[i], (unsigned)phys[i],
                     via_scratch ? " scratch" : "", (unsigned)dsts[i]);
            if (via_scratch) {
                emit_mov_n(ctx, scratch_reg, phys[i]);
                if (dsts[i] != scratch_reg) emit_mov_n(ctx, dsts[i], scratch_reg);
            } else if (phys[i] != dsts[i]) {
                emit_mov_n(ctx, dsts[i], phys[i]);
            }
        } else {
            JIT_LOGD(TAG, "[SSA-FC-ARG] tag=%s bc=%u vreg=%u operand=NONE legacy dst=a%u",
                     tags[i], (unsigned)ctx->current_bc_off, (unsigned)vregs[i],
                     (unsigned)dsts[i]);
            emit_l32i(ctx, dsts[i], 6u, (uint16_t)(vregs[i] * 8u));
        }
    }
}

/* Physical location of a bytecode vreg at the current instruction boundary. */
static inline uint8_t xtensa_ssa_vreg_phys(
    const XtensaNoSpillMap *map, bool high, uint8_t vreg)
{
    if (!map || vreg >= 64u) return ESPB_XTENSA_SSA_NO_PHYS;
    if (map->ssa_current_valid && map->ssa_current_spill)
        return ESPB_XTENSA_SSA_NO_PHYS;
    if (map->ssa_current_valid && map->ssa_insn_phys_maps &&
        map->ssa_current_index < map->ssa_insn_count) {
        const size_t offset = (size_t)map->ssa_current_index *
            XTENSA_SSA_INSN_MAP_STRIDE + (high ? 64u : 0u) + vreg;
        return map->ssa_insn_phys_maps[offset];
    }
    return high ? map->phys_hi[vreg] : map->phys_lo[vreg];
}

static inline bool xtensa_nospill_reg_valid(
    const XtensaNoSpillMap *map, uint8_t reg)
{
    const uint8_t count = map && map->ssa_current_valid &&
        map->ssa_register_count ? map->ssa_register_count : 8u;
    return map && reg < count && !map->ssa_current_spill;
}

/*
 * Spill bridges use Value[] only at instruction boundaries. The authoritative
 * copy remains in the native stack frame; resident SSA values are copied from
 * or back to their assigned physical registers.
 */
/*
 * A spilled scalar ALU instruction can still execute fully in registers:
 * triadic I32 ALU (ADD/SUB/MUL/AND/OR/XOR) goes through the exact-operand
 * bridge, NOT.I32 materializes its single operand natively, and every one
 * of them publishes the result straight to its spill slot or destination
 * physical register. Such instructions need no Value[] staging on either
 * side of the opcode case.
 */
static bool xtensa_ssa_native_spill_alu_exec(
    const XtensaNoSpillMap *map, const EspbFunctionBody *body,
    size_t insn_offset, uint8_t op)
{
    if (!map || !body || !body->code ||
        !map->ssa_current_valid || !map->ssa_current_spill ||
        !map->ssa_insn_phys_maps ||
        map->ssa_current_index >= map->ssa_insn_count) return false;
    const bool triadic = op == 0x20u || op == 0x21u || op == 0x22u ||
        op == 0x28u || op == 0x29u || op == 0x2Au ||
        op == 0x2Bu || op == 0x2Cu || op == 0x2Du;
    const bool unary = op == 0x2Eu;
    const bool imm_single = op == 0x40u || op == 0x41u || op == 0x42u ||
        op == 0x47u || op == 0x48u || op == 0x49u || op == 0x4Au ||
        op == 0x4Bu;
    const bool triadic64 = op == 0x38u || op == 0x39u || op == 0x3Au;
    const bool unary64 = op == 0x3Eu;
    const bool carry64 = op == 0x30u || op == 0x31u;
    const bool cmp32 = op >= 0xC0u && op <= 0xC9u;
    const bool div32imm = op >= 0x43u && op <= 0x46u;
    const bool divrem64 = op == 0x32u || op == 0x33u || op == 0x34u ||
        op == 0x35u || op == 0x37u || op == 0x3Bu || op == 0x3Cu ||
        op == 0x3Du;
    const bool imm8_64 = op >= 0x52u && op <= 0x56u;
    const bool select = op == 0xBEu || op == 0xBFu;
    if (select) {
        /* The mixed SELECT lowering copies the selected arm into the
         * result's location with the same branchy, alias-safe shape as
         * the resident fastpath. It reads all three operands from their
         * resident physical registers (spilled operands must keep the
         * Value[] staging, same barrier_save reasoning as div32imm) and
         * publishes the result to its spill slot or physical registers
         * plus the Value[] mirror. 0xD6 keeps the helper path: the
         * decoder records 32-bit arms while the correct result is a full
         * Value slot copy, so the register-only lowering cannot express
         * it without extra metadata. */
        if (insn_offset + 5u > body->code_size) return false;
        const uint8_t index = map->ssa_current_index;
        if (map->ssa_insn_operand_count[index] < 3u ||
            map->ssa_insn_result_count[index] < 1u) return false;
        if (map->ssa_insn_operand_regs[index][0] !=
                body->code[insn_offset + 2u] ||
            map->ssa_insn_operand_regs[index][1] !=
                body->code[insn_offset + 3u] ||
            map->ssa_insn_operand_regs[index][2] !=
                body->code[insn_offset + 4u]) return false;
        if (map->ssa_insn_result_regs[index][0] !=
            body->code[insn_offset + 1u]) return false;
        const uint8_t arm_width = (op == 0xBFu) ? 64u : 32u;
        if (map->ssa_insn_operand_widths[index][0] != 32u ||
            map->ssa_insn_operand_widths[index][1] != arm_width ||
            map->ssa_insn_operand_widths[index][2] != arm_width) return false;
        if (map->ssa_insn_result_widths[index][0] != arm_width) return false;
        const uint8_t *operand_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_OPERAND_OFFSET];
        const uint8_t *result_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_RESULT_OFFSET];
        for (uint8_t oi = 0; oi < 3u; ++oi) {
            if (map->ssa_insn_operand_spills[index][oi] !=
                ESPB_XTENSA_SSA_NO_SPILL) return false;
            if (operand_map[(size_t)oi * 2u] >= 16u) return false;
            if (op == 0xBFu && operand_map[(size_t)oi * 2u + 1u] >= 16u)
                return false;
        }
        if (map->ssa_insn_result_spills[index][0] ==
            ESPB_XTENSA_SSA_NO_SPILL) {
            if (result_map[0] >= 16u) return false;
            if (op == 0xBFu) {
                /* The within-arm copy is sequential (low word first): a
                 * result low register equal to an arm high register would
                 * clobber that source half before it is read. */
                if (result_map[1] >= 16u) return false;
                if (result_map[0] == operand_map[3u] ||
                    result_map[0] == operand_map[5u]) return false;
            }
        }
        return true;
    }
    const bool addsub64imm = op == 0x50u || op == 0x51u;
    if (addsub64imm) {
        /* The inline ADD/SUB.I64.IMM8 lowering computes both halves from
         * the resident operand pair with plain RRR ADD/SUB (any destination
         * register) and the carry/borrow branch, then publishes the result
         * to its spill slot or physical registers plus the Value[] mirror.
         * It clobbers only a2 plus the reserved a8/a9, so it needs no call
         * window and no barrier round trip. The operand pair must be
         * resident (same barrier_save reasoning as div32imm); the result
         * may be resident or spilled, but the sequential low-then-high
         * computation rejects a result low register equal to the operand
         * high register. */
        if (insn_offset + 4u > body->code_size) return false;
        const uint8_t index = map->ssa_current_index;
        if (map->ssa_insn_operand_count[index] < 1u ||
            map->ssa_insn_result_count[index] < 1u) return false;
        if (map->ssa_insn_operand_regs[index][0] !=
            body->code[insn_offset + 2u]) return false;
        if (map->ssa_insn_result_regs[index][0] !=
            body->code[insn_offset + 1u]) return false;
        if (map->ssa_insn_operand_widths[index][0] != 64u ||
            map->ssa_insn_result_widths[index][0] != 64u) return false;
        if (map->ssa_insn_operand_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
        const uint8_t *operand_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_OPERAND_OFFSET];
        if (operand_map[0] >= 16u || operand_map[1] >= 16u) return false;
        if (map->ssa_insn_result_spills[index][0] ==
            ESPB_XTENSA_SSA_NO_SPILL) {
            const uint8_t *result_map =
                &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                         XTENSA_SSA_INSN_RESULT_OFFSET];
            if (result_map[0] >= 16u || result_map[1] >= 16u) return false;
            if (result_map[0] == operand_map[1]) return false;
        }
        return true;
    }
    const bool shru64imm = op == 0x58u;
    if (shru64imm) {
        /* The inline SHRU.I64.IMM8 lowering computes both halves from the
         * resident operand pair with SLLI/SRLI/OR (any registers) and
         * publishes the result to its spill slot or physical registers
         * plus the Value[] mirror. It clobbers only a2, so no call window
         * is entered. The operand pair must be resident (same
         * barrier_save reasoning as div32imm); for sh < 32 the sequential
         * low-then-high computation rejects a result low register equal
         * to the operand high register. */
        if (insn_offset + 4u > body->code_size) return false;
        const uint8_t index = map->ssa_current_index;
        if (map->ssa_insn_operand_count[index] < 1u ||
            map->ssa_insn_result_count[index] < 1u) return false;
        if (map->ssa_insn_operand_regs[index][0] !=
            body->code[insn_offset + 2u]) return false;
        if (map->ssa_insn_result_regs[index][0] !=
            body->code[insn_offset + 1u]) return false;
        if (map->ssa_insn_operand_widths[index][0] != 64u ||
            map->ssa_insn_result_widths[index][0] != 64u) return false;
        if (map->ssa_insn_operand_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
        const uint8_t *operand_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_OPERAND_OFFSET];
        if (operand_map[0] >= 16u || operand_map[1] >= 16u) return false;
        if (map->ssa_insn_result_spills[index][0] ==
            ESPB_XTENSA_SSA_NO_SPILL) {
            const uint8_t *result_map =
                &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                         XTENSA_SSA_INSN_RESULT_OFFSET];
            if (result_map[0] >= 16u || result_map[1] >= 16u) return false;
            const uint8_t sh = body->code[insn_offset + 3u] & 63u;
            if (sh < 32u && result_map[0] == operand_map[1]) return false;
        }
        return true;
    }
    const bool zext32to64 = op == 0x9Bu;
    if (zext32to64) {
        /* The inline ZEXT.I32.I64 lowering moves the resident 32-bit
         * operand low word into the resident result pair and zeroes the
         * high half plus the Value[] mirror. Only a register move and a
         * movi are involved, so no call window is entered and no scratch
         * register is clobbered. The operand must be resident (same
         * barrier_save reasoning as div32imm) and the result must be a
         * complete resident pair: 0x9B is not in the a8/a9 reserve list,
         * so a spilled result would have to compute through scratch
         * registers that a native bridge may have skipped saving. */
        if (insn_offset + 3u > body->code_size) return false;
        const uint8_t index = map->ssa_current_index;
        if (map->ssa_insn_operand_count[index] < 1u ||
            map->ssa_insn_result_count[index] < 1u) return false;
        if (map->ssa_insn_operand_regs[index][0] !=
            body->code[insn_offset + 2u]) return false;
        if (map->ssa_insn_result_regs[index][0] !=
            body->code[insn_offset + 1u]) return false;
        if (map->ssa_insn_operand_widths[index][0] != 32u ||
            map->ssa_insn_result_widths[index][0] != 64u) return false;
        if (map->ssa_insn_operand_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
        if (map->ssa_insn_result_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
        const uint8_t *operand_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_OPERAND_OFFSET];
        const uint8_t *result_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_RESULT_OFFSET];
        if (operand_map[0] >= 16u) return false;
        if (result_map[0] >= 16u || result_map[1] >= 16u) return false;
        return true;
    }
    if (!triadic && !unary && !imm_single && !triadic64 && !unary64 &&
        !carry64 && !cmp32 && !div32imm && !divrem64 && !imm8_64) return false;
    const size_t operand_count = (triadic64 || carry64 || cmp32 || divrem64)
        ? 2u
        : ((unary || imm_single || unary64 || div32imm || imm8_64) ? 1u : 2u);
    const uint8_t need_width =
        (triadic64 || carry64 || unary64 || divrem64 || imm8_64) ? 64u : 32u;
    if (insn_offset + operand_count + 2u > body->code_size) return false;
    const uint8_t index = map->ssa_current_index;
    if (map->ssa_insn_operand_count[index] < operand_count) return false;
    if (map->ssa_insn_operand_regs[index][0] !=
        body->code[insn_offset + 2u]) return false;
    if ((triadic || triadic64 || carry64 || cmp32 || divrem64) &&
        map->ssa_insn_operand_regs[index][1] !=
        body->code[insn_offset + 3u]) return false;
    for (uint8_t oi = 0; oi < operand_count; ++oi) {
        if (map->ssa_insn_operand_widths[index][oi] != need_width) return false;
        if (map->ssa_insn_operand_spills[index][oi] !=
            ESPB_XTENSA_SSA_NO_SPILL) continue;
        if (map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                    XTENSA_SSA_INSN_OPERAND_OFFSET +
                                    (size_t)oi * 2u] >= 16u) return false;
    }
    if (map->ssa_insn_result_count[index] < 1u ||
        map->ssa_insn_result_regs[index][0] != body->code[insn_offset + 1u] ||
        map->ssa_insn_result_widths[index][0] != need_width) return false;
    if (imm_single || cmp32) {
        /* The I32.IMM8 and non-fused compare lowerings only fire with a
         * resident result; a spilled result must keep the Value[] path. */
        if (map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                    XTENSA_SSA_INSN_RESULT_OFFSET] >= 16u)
            return false;
        if (map->ssa_insn_result_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
        /* SUB.I32.IMM8 lowers the immediate as its negation; -128 does not
         * fit the ADDI range, so the instruction must keep the staged
         * Value[] path whose stage-in refreshes the legacy read. */
        if (op == 0x41u &&
            (int8_t)body->code[insn_offset + 3u] == (-128))
            return false;
    }
    if (triadic64 || carry64) {
        /* The I64 register-only lowerings write the full resident result
         * pair directly; a spilled half must keep the Value[] path. They
         * read the operand pairs from their physical registers, so spilled
         * operands have no register-only lowering either. */
        const uint8_t *result_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_RESULT_OFFSET];
        const uint8_t *operand_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_OPERAND_OFFSET];
        if (result_map[0] >= 16u || result_map[1] >= 16u) return false;
        if (map->ssa_insn_result_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
        for (uint8_t oi = 0; oi < operand_count; ++oi) {
            if (map->ssa_insn_operand_spills[index][oi] !=
                ESPB_XTENSA_SSA_NO_SPILL) return false;
            if (operand_map[(size_t)oi * 2u] >= 16u ||
                operand_map[(size_t)oi * 2u + 1u] >= 16u) return false;
        }
        if (carry64 && op == 0x30u) {
            /* The ADD.I64 carry sequence encodes ADD.N and BGEU over the
             * operand and result registers; ADD.N is limited to a8-a15. */
            for (uint8_t half = 0; half < 6u; ++half) {
                const uint8_t reg = (half < 2u) ? result_map[half]
                    : operand_map[half - 2u];
                if (reg < 8u || reg > 15u) return false;
            }
        }
    }
    if (unary64) {
        /* NOT.I64 writes the full resident result pair directly; a spilled
         * result half must keep the Value[] path. With a spill slot the
         * operand pair reloads from the slot per half; without one the
         * low half is checked above, so only the high half needs a check. */
        const uint8_t *result_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_RESULT_OFFSET];
        const uint8_t *operand_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_OPERAND_OFFSET];
        if (result_map[0] >= 16u || result_map[1] >= 16u) return false;
        if (map->ssa_insn_result_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
        if (map->ssa_insn_operand_spills[index][0] ==
            ESPB_XTENSA_SSA_NO_SPILL && operand_map[1] >= 16u) return false;
    }
    if (div32imm) {
        /* The DIV/REM.I32.IMM8 mixed path reads the operand from its
         * resident register and publishes the result straight to its
         * location. A spilled operand must keep the Value[] path:
         * barrier_save skips spilled exact operands on the stage-in
         * assumption, so skipping stage-in would leave a stale Value[]
         * copy for a live-through reload. */
        if (map->ssa_insn_operand_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
    }
    if (divrem64) {
        /* The register-form I64 helpers take both operand pairs in
         * a10-a13 and return the pair in a10:a11. The mixed path copies
         * the operands from their resident registers and publishes the
         * result pair straight to its location. Spilled operands must
         * keep the Value[] staging (same barrier_save reasoning as
         * div32imm). The result may be resident or spilled, but a swapped
         * resident pair cannot be published without a third register.
         * A copy cycle (one operand pair occupying a12/a13 while the
         * other occupies a10/a11) needs a third register as well and
         * keeps the staged path. */
        const uint8_t *operand_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_OPERAND_OFFSET];
        const uint8_t *result_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_RESULT_OFFSET];
        for (uint8_t oi = 0; oi < 2u; ++oi) {
            if (map->ssa_insn_operand_spills[index][oi] !=
                ESPB_XTENSA_SSA_NO_SPILL) return false;
            if (operand_map[(size_t)oi * 2u] >= 16u ||
                operand_map[(size_t)oi * 2u + 1u] >= 16u) return false;
        }
        if (operand_map[0] == 11u && operand_map[1] == 10u) return false;
        if (operand_map[2] == 13u && operand_map[3] == 12u) return false;
        if (result_map[0] == 11u && result_map[1] == 10u) return false;
        const bool op0_uses_cd =
            operand_map[0] == 12u || operand_map[0] == 13u ||
            operand_map[1] == 12u || operand_map[1] == 13u;
        const bool op1_uses_ab =
            operand_map[2] == 10u || operand_map[2] == 11u ||
            operand_map[3] == 10u || operand_map[3] == 11u;
        if (op0_uses_cd && op1_uses_ab) return false;
    }
    if (imm8_64) {
        /* The I64.IMM8 mixed path passes the operand pair in a10:a11 and
         * the raw imm8 in a12; the operand pair must be resident (same
         * barrier_save reasoning as div32imm) and no pair may be swapped,
         * which the two-move copy cannot produce. The result may be
         * resident or spilled; a swapped resident result pair would need
         * a third register. */
        const uint8_t *operand_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_OPERAND_OFFSET];
        const uint8_t *result_map =
            &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
                                     XTENSA_SSA_INSN_RESULT_OFFSET];
        if (map->ssa_insn_operand_spills[index][0] !=
            ESPB_XTENSA_SSA_NO_SPILL) return false;
        if (operand_map[0] >= 16u || operand_map[1] >= 16u) return false;
        if (operand_map[0] == 11u && operand_map[1] == 10u) return false;
        if (result_map[0] == 11u && result_map[1] == 10u) return false;
    }
    /* Every read must be an explicit operand: the bridge stages those from
     * their authoritative locations, and no implicit Value[] read remains
     * that would need the pre-instruction publish. */
    const uint16_t reads =
        (uint16_t)(map->ssa_insn_read_lo[index] | map->ssa_insn_read_hi[index]);
    for (uint8_t r = 0; r < 8u; ++r) {
        const uint16_t bit = (uint16_t)(1u << r);
        if (!(reads & bit)) continue;
        bool explicit_operand = false;
        for (uint8_t oi = 0; oi < map->ssa_insn_operand_count[index]; ++oi)
            if (map->ssa_insn_operand_regs[index][oi] == r) {
                explicit_operand = true;
                break;
            }
        if (!explicit_operand) return false;
    }
    return true;
}

static void xtensa_ssa_spill_stage_in(
    XtensaJitContext *ctx, XtensaNoSpillMap *map, uint8_t index)
{
    if (!ctx || !map || !map->ssa_insn_spill_slots ||
        index >= map->ssa_insn_count || !map->ssa_current_spill) return;
    const uint8_t reads_lo = map->ssa_insn_read_lo[index];
    const uint8_t reads_hi = map->ssa_insn_read_hi[index];
    const uint16_t *slots = &map->ssa_insn_spill_slots[(size_t)index * 64u];
    for (uint8_t r = 0; r < 8u; ++r) {
        const uint8_t bit = (uint8_t)(1u << r);
        if (!((reads_lo | reads_hi) & bit)) continue;
        bool explicit_operand = false;
        for (uint8_t oi = 0; oi < map->ssa_insn_operand_count[index]; ++oi)
            if (map->ssa_insn_operand_regs[index][oi] == r) {
                explicit_operand = true;
                break;
            }
        if (explicit_operand) continue;
        const uint16_t slot = slots[r];
        if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
            const uint16_t off = (uint16_t)(64u + slot * 8u);
            emit_l32i(ctx, 2u, 1u, off);
            emit_s32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
            emit_l32i(ctx, 2u, 1u, (uint16_t)(off + 4u));
            emit_s32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
        } else {
            if ((reads_lo & bit) && map->phys_lo[r] != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, map->phys_lo[r], 6u, (uint16_t)(r * 8u));
            if ((reads_hi & bit) && map->phys_hi[r] != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, map->phys_hi[r], 6u, (uint16_t)(r * 8u + 4u));
        }
    }
    const uint8_t *insn_map =
        &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE];
    const uint8_t *operand_map = insn_map + XTENSA_SSA_INSN_OPERAND_OFFSET;
    for (uint8_t oi = 0; oi < map->ssa_insn_operand_count[index]; ++oi) {
        const uint8_t r = map->ssa_insn_operand_regs[index][oi];
        if (r >= 64u) continue;
        const uint16_t slot = map->ssa_insn_operand_spills[index][oi];
        const uint8_t phys_lo = operand_map[(size_t)oi * 2u];
        const uint8_t phys_hi = operand_map[(size_t)oi * 2u + 1u];
        if (map->ssa_insn_count > 15u && map->ssa_insn_count < 40u &&
            map->ssa_register_count <= 12u) {
            JIT_LOGD(TAG, "[SSA-SPILL-IN-MAP] index=%u offset=%u operand=%u reg=%u width=%u slot=%u phys=%u/%u",
                     (unsigned)index, (unsigned)map->ssa_insn_offsets[index],
                     (unsigned)oi, (unsigned)r,
                     (unsigned)map->ssa_insn_operand_widths[index][oi],
                     (unsigned)slot, (unsigned)phys_lo, (unsigned)phys_hi);
        }
        if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
            const uint16_t off = (uint16_t)(64u + slot * 8u);
            emit_l32i(ctx, 2u, 1u, off);
            emit_s32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
            emit_l32i(ctx, 2u, 1u, (uint16_t)(off + 4u));
            emit_s32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
        } else {
            if (phys_lo != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, phys_lo, 6u, (uint16_t)(r * 8u));
            if (map->ssa_insn_operand_widths[index][oi] == 64u &&
                phys_hi != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, phys_hi, 6u, (uint16_t)(r * 8u + 4u));
        }
    }
}

/*
 * Helpers that write an opcode result through Value[] do not update the
 * native SSA destination themselves. Publish only the explicit result
 * definitions after such a helper call; do not round-trip unrelated live
 * values through the legacy vreg map.
 */
static void xtensa_ssa_result_stage_out(
    XtensaJitContext *ctx, XtensaNoSpillMap *map, uint8_t index)
{
    if (!ctx || !map || !map->ssa_insn_phys_maps ||
        index >= map->ssa_insn_count) return;

    const size_t result_off =
        (size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
        XTENSA_SSA_INSN_RESULT_OFFSET;
    const uint8_t *result_map = &map->ssa_insn_phys_maps[result_off];

    for (uint8_t ri = 0; ri < map->ssa_insn_result_count[index]; ++ri) {
        const uint8_t r = map->ssa_insn_result_regs[index][ri];
        if (r >= 64u) continue;

        const uint8_t width = map->ssa_insn_result_widths[index][ri];
        const uint8_t phys_lo = result_map[(size_t)ri * 2u];
        const uint8_t phys_hi = result_map[(size_t)ri * 2u + 1u];
        const uint16_t slot = map->ssa_insn_result_spills[index][ri];

        emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
        if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
            const uint16_t off = (uint16_t)(64u + slot * 8u);
            emit_s32i(ctx, 2u, 1u, off);
            if (width == 64u) {
                emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                emit_s32i(ctx, 2u, 1u, (uint16_t)(off + 4u));
            } else {
                emit_movi_n(ctx, 2u, 0u);
                emit_s32i(ctx, 2u, 1u, (uint16_t)(off + 4u));
            }
        } else if (phys_lo != ESPB_XTENSA_SSA_NO_PHYS) {
            emit_mov_n(ctx, phys_lo, 2u);
            if (width == 64u) {
                if (phys_hi != ESPB_XTENSA_SSA_NO_PHYS) {
                    emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                    emit_mov_n(ctx, phys_hi, 2u);
                }
            } else if (phys_hi != ESPB_XTENSA_SSA_NO_PHYS) {
                emit_movi_n(ctx, phys_hi, 0u);
            }
        }
    }
}

/*
 * A Value[] helper reads its operands from the legacy vreg array. Before
 * crossing that boundary, publish the exact reaching SSA generation (which
 * may be in a physical register or an SSA spill slot) into the operand vreg.
 */
static void xtensa_ssa_operand_stage_in(
    XtensaJitContext *ctx, XtensaNoSpillMap *map,
    uint8_t index, uint8_t operand_index)
{
    if (!ctx || !map || !map->ssa_insn_phys_maps ||
        index >= map->ssa_insn_count ||
        operand_index >= map->ssa_insn_operand_count[index]) {
        if (ctx) ctx->error = true;
        return;
    }

    const uint8_t reg = map->ssa_insn_operand_regs[index][operand_index];
    const uint8_t width = map->ssa_insn_operand_widths[index][operand_index];
    if (reg >= 64u || (width != 32u && width != 64u)) {
        ctx->error = true;
        return;
    }

    const uint16_t slot = map->ssa_insn_operand_spills[index][operand_index];
    const size_t map_off = (size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
        XTENSA_SSA_INSN_OPERAND_OFFSET + (size_t)operand_index * 2u;
    const uint8_t phys_lo = map->ssa_insn_phys_maps[map_off];
    const uint8_t phys_hi = map->ssa_insn_phys_maps[map_off + 1u];

    if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
        const uint16_t spill_off = (uint16_t)(64u + slot * 8u);
        emit_l32i(ctx, 2u, 1u, spill_off);
    } else if (phys_lo < 16u) {
        if (phys_lo != 2u) emit_mov_n(ctx, 2u, phys_lo);
    } else {
        ctx->error = true;
        return;
    }
    emit_s32i(ctx, 2u, 6u, (uint16_t)(reg * 8u));

    if (width == 64u) {
        if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
            emit_l32i(ctx, 2u, 1u, (uint16_t)(64u + slot * 8u + 4u));
        } else if (phys_hi < 16u) {
            if (phys_hi != 2u) emit_mov_n(ctx, 2u, phys_hi);
        } else {
            ctx->error = true;
            return;
        }
    } else {
        emit_movi_n(ctx, 2u, 0u);
    }
    emit_s32i(ctx, 2u, 6u, (uint16_t)(reg * 8u + 4u));
}

/*
 * Materialize one exact SSA I32 operand for a branch/compare sequence.
 * A spilled value comes from its own frame slot; a resident value comes
 * from the per-instruction physical map, never from the merged vreg map.
 */
static bool xtensa_ssa_emit_i32_operand(
    XtensaJitContext *ctx, XtensaNoSpillMap *map,
    uint8_t index, uint8_t operand_index, uint8_t scratch)
{
    if (!ctx || !map || !map->ssa_insn_phys_maps ||
        index >= map->ssa_insn_count ||
        operand_index >= map->ssa_insn_operand_count[index] ||
        scratch >= 16u) return false;

    const uint16_t slot =
        map->ssa_insn_operand_spills[index][operand_index];
    if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
        emit_l32i(ctx, scratch, 1u, (uint16_t)(64u + slot * 8u));
        return !ctx->error;
    }

    const size_t off = (size_t)index * XTENSA_SSA_INSN_MAP_STRIDE +
        XTENSA_SSA_INSN_OPERAND_OFFSET + (size_t)operand_index * 2u;
    const uint8_t phys = map->ssa_insn_phys_maps[off];
    if (phys >= 16u) return false;
    if (phys != scratch) emit_mov_n(ctx, scratch, phys);
    return !ctx->error;
}

static void xtensa_ssa_spill_stage_out(
    XtensaJitContext *ctx, XtensaNoSpillMap *map, uint8_t index)
{
    if (!ctx || !map || !map->ssa_insn_spill_slots ||
        index >= map->ssa_insn_count || !map->ssa_current_spill) return;
    const uint8_t writes_lo = map->ssa_insn_write_lo[index];
    const uint8_t writes_hi = map->ssa_insn_write_hi[index];
    const uint16_t *slots = &map->ssa_insn_spill_slots[(size_t)index * 64u];
    const uint8_t *insn_map =
        &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE];
    const uint8_t *result_map = insn_map + XTENSA_SSA_INSN_RESULT_OFFSET;
    uint64_t explicit_result_mask = 0u;
    for (uint8_t ri = 0; ri < map->ssa_insn_result_count[index]; ++ri) {
        const uint8_t r = map->ssa_insn_result_regs[index][ri];
        if (r < 64u) explicit_result_mask |= UINT64_C(1) << r;
    }
    for (uint8_t r = 0; r < 8u; ++r) {
        const uint8_t bit = (uint8_t)(1u << r);
        if (!((writes_lo | writes_hi) & bit) ||
            (explicit_result_mask & (UINT64_C(1) << r))) continue;
        const uint16_t slot = slots[r];
        if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
            const uint16_t off = (uint16_t)(64u + slot * 8u);
            emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
            emit_s32i(ctx, 2u, 1u, off);
            emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
            emit_s32i(ctx, 2u, 1u, (uint16_t)(off + 4u));
        } else {
            if ((writes_lo & bit) && map->phys_lo[r] != ESPB_XTENSA_SSA_NO_PHYS) {
                emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
                emit_mov_n(ctx, map->phys_lo[r], 2u);
            }
            if ((writes_hi & bit) && map->phys_hi[r] != ESPB_XTENSA_SSA_NO_PHYS) {
                emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                emit_mov_n(ctx, map->phys_hi[r], 2u);
            }
        }
    }
    for (uint8_t ri = 0; ri < map->ssa_insn_result_count[index]; ++ri) {
        const uint8_t r = map->ssa_insn_result_regs[index][ri];
        if (r >= 64u) continue;
        const uint16_t slot = map->ssa_insn_result_spills[index][ri];
        if (map->ssa_insn_count > 15u && map->ssa_insn_count < 40u &&
            map->ssa_register_count <= 12u) {
            JIT_LOGD(TAG, "[SSA-SPILL-OUT-MAP] index=%u offset=%u result=%u reg=%u width=%u slot=%u phys=%u/%u",
                     (unsigned)index, (unsigned)map->ssa_insn_offsets[index],
                     (unsigned)ri, (unsigned)r,
                     (unsigned)map->ssa_insn_result_widths[index][ri],
                     (unsigned)slot,
                     (unsigned)result_map[(size_t)ri * 2u],
                     (unsigned)result_map[(size_t)ri * 2u + 1u]);
        }
        if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
            const uint16_t off = (uint16_t)(64u + slot * 8u);
            emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
            emit_s32i(ctx, 2u, 1u, off);
            if (map->ssa_insn_result_widths[index][ri] == 64u) {
                emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                emit_s32i(ctx, 2u, 1u, (uint16_t)(off + 4u));
            } else {
                emit_movi_n(ctx, 2u, 0u);
                emit_s32i(ctx, 2u, 1u, (uint16_t)(off + 4u));
            }
        } else {
            const uint8_t phys_lo = result_map[(size_t)ri * 2u];
            const uint8_t phys_hi = result_map[(size_t)ri * 2u + 1u];
            if (phys_lo != ESPB_XTENSA_SSA_NO_PHYS) {
                emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
                emit_mov_n(ctx, phys_lo, 2u);
            }
            if (map->ssa_insn_result_widths[index][ri] == 64u) {
                if (phys_hi != ESPB_XTENSA_SSA_NO_PHYS) {
                    emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                    emit_mov_n(ctx, phys_hi, 2u);
                }
            } else {
                /* A resident I32 definition has a zero upper word, just like
                 * its spilled counterpart. Keep both the physical SSA pair
                 * and the Value[] boundary mirror coherent. */
                emit_movi_n(ctx, 2u, 0u);
                emit_s32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                if (phys_hi != ESPB_XTENSA_SSA_NO_PHYS)
                    emit_mov_n(ctx, phys_hi, 2u);
            }
        }
    }
}

static void xtensa_ssa_barrier_save_to_vregs(
    XtensaJitContext *ctx, XtensaNoSpillMap *map, uint8_t index)
{
    if (!ctx || !map || !map->ssa_insn_spill_slots ||
        !map->ssa_insn_phys_maps || index >= map->ssa_insn_count) return;
    const uint64_t mask =
        xtensa_ssa_barrier_mask_get(map, index, XTENSA_SSA_BARRIER_MASK_SAVE);
    const uint64_t i64_mask = xtensa_ssa_barrier_mask_get(
        map, index, XTENSA_SSA_BARRIER_MASK_SAVE_I64);
    const uint16_t *slots =
        &map->ssa_insn_spill_slots[(size_t)index * 64u];
    const uint8_t *insn_map =
        &map->ssa_insn_phys_maps[(size_t)index * XTENSA_SSA_INSN_MAP_STRIDE];
    const uint8_t *phys = insn_map;
    const uint8_t *operand_map = insn_map + XTENSA_SSA_INSN_OPERAND_OFFSET;
    for (uint8_t r = 0; r < map->ssa_register_count; ++r) {
        const uint64_t bit = UINT64_C(1) << r;
        if (!(mask & bit)) continue;
        const uint16_t slot = slots[r];
        uint8_t phys_lo = phys[r];
        uint8_t phys_hi = phys[64u + r];
        /*
         * Explicit operands can have a location distinct from the vreg
         * compatibility view (notably alias-sensitive ALU/atomic opcodes).
         * Save the exact SSA operand location; use the vreg view only for
         * live-through values that are not explicit operands.
         */
        bool exact_operand = false;
        bool exact_operand_spilled = false;
        for (uint8_t oi = 0; oi < map->ssa_insn_operand_count[index]; ++oi) {
            if (map->ssa_insn_operand_regs[index][oi] != r) continue;
            exact_operand = true;
            phys_lo = operand_map[(size_t)oi * 2u];
            phys_hi = operand_map[(size_t)oi * 2u + 1u];
            exact_operand_spilled =
                map->ssa_insn_operand_spills[index][oi] !=
                    ESPB_XTENSA_SSA_NO_SPILL;
            break;
        }
        /*
         * An exact operand spill was already loaded into Value[] by
         * xtensa_ssa_spill_stage_in(). Never overwrite it from the merged
         * compatibility slot, which may describe another SSA generation.
         */
        if (exact_operand_spilled) continue;
        /*
         * A resident explicit operand must be materialized from its own SSA
         * physical location. The merged per-vreg spill slot can belong to an
         * older definition of the same bytecode register (e.g. CALL result
         * r0 followed by another CALL using r0 as argument zero).
         */
        if (exact_operand) {
            if (phys_lo != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, phys_lo, 6u, (uint16_t)(r * 8u));
            if ((i64_mask & bit) &&
                phys_hi != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, phys_hi, 6u,
                          (uint16_t)(r * 8u + 4u));
            continue;
        }
        if (slot != ESPB_XTENSA_SSA_NO_SPILL &&
            phys_lo == ESPB_XTENSA_SSA_NO_PHYS &&
            phys_hi == ESPB_XTENSA_SSA_NO_PHYS) {
            /*
             * A spilled SSA generation already has its own authoritative
             * frame slot. Do not collapse it into the single Value[] slot
             * for this bytecode vreg: another generation of the same vreg
             * can be live across this CALL at the same time. Explicit
             * operands were staged above; non-operand live-through spills
             * stay in their individual SSA spill slots.
             */
            continue;
        } else {
            /*
             * A helper result can already live in Value[] while the current
             * instruction map tentatively assigns a native location for a
             * later use. Only save halves that were resident before this
             * barrier; otherwise a stale GPR would overwrite the newer
             * Value[] copy (for example DIV.I64 followed by another helper).
             */
            /*
             * A previous helper may have left this value in Value[] without
             * reloading it into a physical register. Treat the reload target
             * map as the residency boundary: if no physical location existed
             * from that point up to this instruction, do not save a tentative
             * current mapping over the authoritative Value[] copy.
             */
            bool resident = true;
            uint16_t resident_start = 0u;
            if (index > 0u) {
                for (uint16_t j = index; j > 0u; ) {
                    --j;
                    const uint8_t j_ordinal =
                        map->ssa_insn_barrier_ordinal[j];
                    if (j_ordinal == XTENSA_SSA_BARRIER_NONE)
                        continue;
                    if (!(map->ssa_barrier_masks[
                              (size_t)j_ordinal *
                              XTENSA_SSA_BARRIER_MASK_STRIDE +
                              XTENSA_SSA_BARRIER_MASK_RELOAD] & bit))
                        continue;
                    resident_start = (uint16_t)(j + 1u);
                    resident = false;
                    if (resident_start == index) {
                        resident = (phys_lo != ESPB_XTENSA_SSA_NO_PHYS ||
                                    phys_hi != ESPB_XTENSA_SSA_NO_PHYS);
                    } else {
                        for (uint16_t k = resident_start; k < index; ++k) {
                            const uint8_t *candidate =
                                &map->ssa_insn_phys_maps[
                                    (size_t)k * XTENSA_SSA_INSN_MAP_STRIDE];
                            if (candidate[r] != ESPB_XTENSA_SSA_NO_PHYS ||
                                candidate[64u + r] != ESPB_XTENSA_SSA_NO_PHYS) {
                                resident = true;
                                break;
                            }
                        }
                    }
                    break;
                }
            }
            if (!resident) continue;
            if (phys_lo == ESPB_XTENSA_SSA_NO_PHYS ||
                phys_hi == ESPB_XTENSA_SSA_NO_PHYS) {
                for (uint16_t k = index; k > resident_start; ) {
                    --k;
                    const uint8_t *candidate =
                        &map->ssa_insn_phys_maps[
                            (size_t)k * XTENSA_SSA_INSN_MAP_STRIDE];
                    if (phys_lo == ESPB_XTENSA_SSA_NO_PHYS)
                        phys_lo = candidate[r];
                    if (phys_hi == ESPB_XTENSA_SSA_NO_PHYS)
                        phys_hi = candidate[64u + r];
                    if (phys_lo != ESPB_XTENSA_SSA_NO_PHYS &&
                        phys_hi != ESPB_XTENSA_SSA_NO_PHYS)
                        break;
                }
            }
            if (phys_lo != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, phys_lo, 6u, (uint16_t)(r * 8u));
            if ((i64_mask & bit) &&
                phys_hi != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, phys_hi, 6u,
                          (uint16_t)(r * 8u + 4u));
            JIT_LOGD(TAG, "[SSA-BAR-SAVE] idx=%u vreg=%u exact=%u phys=a%u/%u slot=%u",
                     (unsigned)index, (unsigned)r, (unsigned)exact_operand,
                     (unsigned)phys_lo, (unsigned)phys_hi, (unsigned)slot);
        }
    }
}

static void xtensa_ssa_barrier_reload_from_vregs(
    XtensaJitContext *ctx, XtensaNoSpillMap *map,
    uint8_t barrier_index, uint8_t reload_index)
{
    if (!ctx || !map || !map->ssa_insn_spill_slots ||
        !map->ssa_insn_phys_maps || barrier_index >= map->ssa_insn_count ||
        reload_index >= map->ssa_insn_count) return;
    /*
     * The barrier instruction consumes the pre-instruction physical map,
     * but helper results and live-through values must be restored into the
     * post-instruction map. SSA allocation is allowed to change locations
     * between adjacent instructions, so using barrier_index for both sides
     * silently restores values into stale registers.
     */
    const uint64_t mask = xtensa_ssa_barrier_mask_get(
        map, barrier_index, XTENSA_SSA_BARRIER_MASK_RELOAD);
    const uint64_t i64_mask = xtensa_ssa_barrier_mask_get(
        map, barrier_index, XTENSA_SSA_BARRIER_MASK_RELOAD_I64);
    const uint16_t *slots =
        &map->ssa_insn_spill_slots[(size_t)reload_index * 64u];
    const uint16_t *barrier_slots =
        &map->ssa_insn_spill_slots[(size_t)barrier_index * 64u];
    const uint8_t *phys =
        &map->ssa_insn_phys_maps[(size_t)reload_index * XTENSA_SSA_INSN_MAP_STRIDE];
    for (uint8_t r = 0; r < map->ssa_register_count; ++r) {
        const uint64_t bit = UINT64_C(1) << r;
        if (!(mask & bit)) continue;
        /*
         * The exact next instruction operand is the authoritative SSA use.
         * Its spill slot can differ from the compatibility per-vreg slot
         * when a helper defines a new generation in the same bytecode reg.
         * Publish the helper result to that exact next-use slot first.
         */
        uint16_t slot = ESPB_XTENSA_SSA_NO_SPILL;
        uint8_t phys_lo = phys[r];
        uint8_t phys_hi = phys[64u + r];

        /*
         * A helper/CALL result is a new SSA generation even when it reuses
         * the same bytecode vreg as an older operand. If that definition was
         * spilled, publish the returned Value[] payload to the result's own
         * slot before considering the next instruction's compatibility view.
         * The next instruction may not consume this vreg immediately, so its
         * merged per-vreg slot is not necessarily the result's spill slot.
         */
        bool exact_result = false;
        for (uint8_t ri = 0; ri < map->ssa_insn_result_count[barrier_index]; ++ri) {
            if (map->ssa_insn_result_regs[barrier_index][ri] != r) continue;
            exact_result = true;
            const uint16_t result_slot =
                map->ssa_insn_result_spills[barrier_index][ri];
            if (result_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                /* The helper returned this exact SSA definition in Value[]. */
                const uint16_t off = (uint16_t)(64u + result_slot * 8u);
                emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
                emit_s32i(ctx, 2u, 1u, off);
                if (map->ssa_insn_result_widths[barrier_index][ri] == 64u) {
                    emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                    emit_s32i(ctx, 2u, 1u, (uint16_t)(off + 4u));
                }
            } else {
                /*
                 * Use the result's SSA location, not the per-vreg map at the
                 * next bytecode instruction. That compatibility view may name
                 * an older generation when the result is not used immediately.
                 */
                const size_t result_off =
                    (size_t)barrier_index * XTENSA_SSA_INSN_MAP_STRIDE +
                    XTENSA_SSA_INSN_RESULT_OFFSET + (size_t)ri * 2u;
                const uint8_t result_lo = map->ssa_insn_phys_maps[result_off];
                const uint8_t result_hi = map->ssa_insn_phys_maps[result_off + 1u];
                if (result_lo != ESPB_XTENSA_SSA_NO_PHYS) {
                    emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u));
                    emit_mov_n(ctx, result_lo, 2u);
                }
                if (map->ssa_insn_result_widths[barrier_index][ri] == 64u &&
                    result_hi != ESPB_XTENSA_SSA_NO_PHYS) {
                    emit_l32i(ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                    emit_mov_n(ctx, result_hi, 2u);
                }
            }
            break;
        }
        if (exact_result) continue;

        bool exact_next_operand = false;
        if (slot == ESPB_XTENSA_SSA_NO_SPILL) {
            for (uint8_t oi = 0; oi < map->ssa_insn_operand_count[reload_index]; ++oi) {
                if (map->ssa_insn_operand_regs[reload_index][oi] != r) continue;
                exact_next_operand = true;
                const size_t operand_off =
                    (size_t)reload_index * XTENSA_SSA_INSN_MAP_STRIDE +
                    XTENSA_SSA_INSN_OPERAND_OFFSET + (size_t)oi * 2u;
                phys_lo = map->ssa_insn_phys_maps[operand_off];
                phys_hi = map->ssa_insn_phys_maps[operand_off + 1u];
                slot = map->ssa_insn_operand_spills[reload_index][oi];
                break;
            }
        }
        /*
         * If the next instruction has an explicit SSA operand, its physical
         * or spill location is authoritative even when its spill slot is
         * NO_SPILL. Never fall back to the one-location-per-vreg view: that
         * slot can belong to a different live generation of the same vreg.
         */
        if (!exact_next_operand) {
            /*
             * The next per-vreg view can contain a spill slot for one
             * generation while another generation of the same vreg remains
             * resident in a physical GPR. Restore that resident generation
             * first; its sibling spill slot is already intact and must not
             * suppress the physical reload.
             */
            if (phys_lo != ESPB_XTENSA_SSA_NO_PHYS ||
                phys_hi != ESPB_XTENSA_SSA_NO_PHYS) {
                slot = ESPB_XTENSA_SSA_NO_SPILL;
            } else {
                slot = slots[r];
                if (slot == ESPB_XTENSA_SSA_NO_SPILL)
                    slot = barrier_slots[r];
            }
        }
        if (slot != ESPB_XTENSA_SSA_NO_SPILL) {
            /*
             * The value is already resident in its exact SSA spill slot.
             * Copying Value[] back here is lossy: the per-vreg compatibility
             * slot may describe a different live SSA generation that shares
             * this bytecode register. Only CALL/helper results are published
             * from Value[] above; live-through spills remain untouched.
             */
            continue;
        } else {
            /*
             * Dead barrier results are present in the opcode result mask but
             * need no post-barrier location. Live values always have either
             * a resident GPR or a spill slot in the next instruction map.
             */
            if (phys_lo == ESPB_XTENSA_SSA_NO_PHYS &&
                phys_hi == ESPB_XTENSA_SSA_NO_PHYS) {
                /*
                 * A live-through helper value can keep its pre-call physical
                 * home even when the next instruction's map names no
                 * location: the helper call clobbers caller a0-a3 and
                 * a8-a15, and the barrier save already mirrored the resident
                 * value into Value[]. Restore that home when the next map
                 * leaves the register unassigned.
                 */
                const uint8_t *barrier_map =
                    &map->ssa_insn_phys_maps[(size_t)barrier_index *
                        XTENSA_SSA_INSN_MAP_STRIDE];
                const uint8_t home_lo = barrier_map[r];
                const uint8_t home_hi = barrier_map[64u + r];
                if (home_lo == ESPB_XTENSA_SSA_NO_PHYS) continue;
                bool home_taken = false;
                for (uint8_t v2 = 0; v2 < map->ssa_register_count; ++v2) {
                    if (v2 == r) continue;
                    if (phys[v2] == home_lo ||
                        phys[64u + v2] == home_lo ||
                        (home_hi != ESPB_XTENSA_SSA_NO_PHYS &&
                         (phys[v2] == home_hi ||
                          phys[64u + v2] == home_hi))) {
                        home_taken = true;
                        break;
                    }
                }
                if (home_taken) continue;
                /*
                 * A non-result live-through vreg whose home register is the
                 * barrier instruction's result register must not be restored:
                 * the barrier save holds the pre-instruction value, while the
                 * result register now carries the instruction's fresh output.
                 */
                const uint8_t *barrier_result_map =
                    &map->ssa_insn_phys_maps[(size_t)barrier_index *
                        XTENSA_SSA_INSN_MAP_STRIDE +
                        XTENSA_SSA_INSN_RESULT_OFFSET];
                for (uint8_t ri = 0;
                     ri < map->ssa_insn_result_count[barrier_index]; ++ri) {
                    const uint8_t res_lo =
                        barrier_result_map[(size_t)ri * 2u];
                    const uint8_t res_hi =
                        barrier_result_map[(size_t)ri * 2u + 1u];
                    if (res_lo == home_lo ||
                        (home_hi != ESPB_XTENSA_SSA_NO_PHYS &&
                         res_hi == home_hi)) {
                        JIT_LOGD(TAG, "[SSA-BAR-RELOAD-HOME-SKIP] bar=%u next=%u vreg=%u home=a%u/%u result_reg=a%u/%u",
                                 (unsigned)barrier_index, (unsigned)reload_index,
                                 (unsigned)r, (unsigned)home_lo,
                                 (unsigned)home_hi, (unsigned)res_lo,
                                 (unsigned)res_hi);
                        home_taken = true;
                        break;
                    }
                }
                if (home_taken) continue;
                JIT_LOGD(TAG, "[SSA-BAR-RELOAD-HOME] bar=%u next=%u vreg=%u home=a%u/%u",
                         (unsigned)barrier_index, (unsigned)reload_index,
                         (unsigned)r, (unsigned)home_lo, (unsigned)home_hi);
                emit_l32i(ctx, home_lo, 6u, (uint16_t)(r * 8u));
                if ((i64_mask & bit) &&
                    home_hi != ESPB_XTENSA_SSA_NO_PHYS)
                    emit_l32i(ctx, home_hi, 6u,
                              (uint16_t)(r * 8u + 4u));
                continue;
            }
            if (phys_lo == ESPB_XTENSA_SSA_NO_PHYS) {
                ESP_LOGE(TAG, "[SSA-BARRIER-RELOAD-REJECT] missing low barrier=%u reload=%u reg=%u slot=%u",
                         (unsigned)barrier_index, (unsigned)reload_index,
                         (unsigned)r, (unsigned)slot);
                ctx->error = true;
                return;
            }
            JIT_LOGD(TAG, "[SSA-BAR-RELOAD] bar=%u next=%u vreg=%u exact_op=%u exact_res=%u phys=a%u/%u slot=%u",
                     (unsigned)barrier_index, (unsigned)reload_index,
                     (unsigned)r, (unsigned)exact_next_operand,
                     (unsigned)exact_result,
                     (unsigned)phys_lo, (unsigned)phys_hi, (unsigned)slot);
            emit_l32i(ctx, phys_lo, 6u, (uint16_t)(r * 8u));
            if (i64_mask & bit) {
                if (phys_hi == ESPB_XTENSA_SSA_NO_PHYS) {
                    ESP_LOGE(TAG, "[SSA-BARRIER-RELOAD-REJECT] missing i64 high barrier=%u reload=%u reg=%u slot=%u",
                             (unsigned)barrier_index, (unsigned)reload_index,
                             (unsigned)r, (unsigned)slot);
                    ctx->error = true;
                    return;
                }
                emit_l32i(ctx, phys_hi, 6u,
                          (uint16_t)(r * 8u + 4u));
            }
        }
    }
}

/*
 * Native execution at a spill instruction clobbers nothing outside its
 * explicit operand and result locations, so the Value[] save/reload pair
 * around it reduces to location bookkeeping: results were published by the
 * lowering itself, and every other reload-mask register is resident before
 * the instruction, so each one is moved directly from its pre-instruction
 * physical location to the location the post-instruction map names. The
 * bridge-skippable analysis guarantees the move set is hazard-free (no
 * destination is another move's source) and that no pre-home aliases a
 * result register, so plain moves in register order are sufficient and no
 * scratch register is touched.
 */
static void xtensa_ssa_barrier_move_direct(
    XtensaJitContext *ctx, XtensaNoSpillMap *map,
    uint8_t barrier_index, uint8_t reload_index)
{
    if (!ctx || !map || !map->ssa_insn_spill_slots ||
        !map->ssa_insn_phys_maps || barrier_index >= map->ssa_insn_count ||
        reload_index >= map->ssa_insn_count) return;
    const uint64_t mask = xtensa_ssa_barrier_mask_get(
        map, barrier_index, XTENSA_SSA_BARRIER_MASK_RELOAD);
    const uint64_t i64_mask = xtensa_ssa_barrier_mask_get(
        map, barrier_index, XTENSA_SSA_BARRIER_MASK_RELOAD_I64);
    const uint8_t *pre_map =
        &map->ssa_insn_phys_maps[(size_t)barrier_index *
            XTENSA_SSA_INSN_MAP_STRIDE];
    const uint8_t *post_map =
        &map->ssa_insn_phys_maps[(size_t)reload_index *
            XTENSA_SSA_INSN_MAP_STRIDE];
    const uint16_t *pre_slots =
        &map->ssa_insn_spill_slots[(size_t)barrier_index * 64u];
    const uint16_t *post_slots =
        &map->ssa_insn_spill_slots[(size_t)reload_index * 64u];
    for (uint8_t r = 0; r < map->ssa_register_count; ++r) {
        const uint64_t bit = UINT64_C(1) << r;
        if (!(mask & bit)) continue;
        bool exact_result = false;
        for (uint8_t ri = 0;
             ri < map->ssa_insn_result_count[barrier_index]; ++ri) {
            if (map->ssa_insn_result_regs[barrier_index][ri] != r) continue;
            exact_result = true;
            break;
        }
        if (exact_result) continue;
        const bool wide = (i64_mask & bit) != 0u;
        const uint8_t pre_lo = pre_map[r];
        const uint8_t pre_hi = pre_map[64u + r];
        if (pre_lo == ESPB_XTENSA_SSA_NO_PHYS) continue;
        uint8_t post_lo = post_map[r];
        uint8_t post_hi = post_map[64u + r];
        uint16_t post_slot = ESPB_XTENSA_SSA_NO_SPILL;
        bool exact_next_operand = false;
        for (uint8_t oi = 0;
             oi < map->ssa_insn_operand_count[reload_index]; ++oi) {
            if (map->ssa_insn_operand_regs[reload_index][oi] != r) continue;
            exact_next_operand = true;
            const size_t operand_off =
                (size_t)reload_index * XTENSA_SSA_INSN_MAP_STRIDE +
                XTENSA_SSA_INSN_OPERAND_OFFSET + (size_t)oi * 2u;
            post_lo = map->ssa_insn_phys_maps[operand_off];
            post_hi = map->ssa_insn_phys_maps[operand_off + 1u];
            post_slot = map->ssa_insn_operand_spills[reload_index][oi];
            break;
        }
        if (!exact_next_operand && post_lo == ESPB_XTENSA_SSA_NO_PHYS &&
            post_hi == ESPB_XTENSA_SSA_NO_PHYS) {
            post_slot = post_slots[r];
            if (post_slot == ESPB_XTENSA_SSA_NO_SPILL)
                post_slot = pre_slots[r];
        }
        if (post_slot != ESPB_XTENSA_SSA_NO_SPILL) {
            const uint16_t off = (uint16_t)(64u + post_slot * 8u);
            emit_s32i(ctx, pre_lo, 1u, off);
            if (wide && pre_hi != ESPB_XTENSA_SSA_NO_PHYS)
                emit_s32i(ctx, pre_hi, 1u, (uint16_t)(off + 4u));
            continue;
        }
        if (post_lo != ESPB_XTENSA_SSA_NO_PHYS && post_lo != pre_lo)
            emit_mov_n(ctx, post_lo, pre_lo);
        if (wide && post_hi != ESPB_XTENSA_SSA_NO_PHYS &&
            pre_hi != ESPB_XTENSA_SSA_NO_PHYS && post_hi != pre_hi)
            emit_mov_n(ctx, post_hi, pre_hi);
    }
}

static void xtensa_free_nospill_map(XtensaNoSpillMap *map)
{
    if (!map) return;
    JIT_LOGD(TAG, "[SSA-MAP-FREE] map=%p phys=%p spills=%p insns=%u phys_dram=%u phys_ext=%u spills_dram=%u spills_ext=%u",
             (void *)map, (void *)map->ssa_insn_phys_maps,
             (void *)map->ssa_insn_spill_slots, (unsigned)map->ssa_insn_count,
             (unsigned)(map->ssa_insn_phys_maps &&
                 (esp_ptr_in_dram(map->ssa_insn_phys_maps) ||
                  esp_ptr_external_ram(map->ssa_insn_phys_maps))),
             (unsigned)(map->ssa_insn_phys_maps &&
                 esp_ptr_external_ram(map->ssa_insn_phys_maps)),
             (unsigned)(map->ssa_insn_spill_slots &&
                 (esp_ptr_in_dram(map->ssa_insn_spill_slots) ||
                  esp_ptr_external_ram(map->ssa_insn_spill_slots))),
             (unsigned)(map->ssa_insn_spill_slots &&
                 esp_ptr_external_ram(map->ssa_insn_spill_slots)));
    heap_caps_free(map->ssa_insn_phys_maps);
    heap_caps_free(map->ssa_insn_spill_slots);
    heap_caps_free(map->ssa_barrier_masks);
    heap_caps_free(map);
}

/* Large bytecode/liveness scratch is heap-backed to keep the ESP32 task stack bounded. */
typedef struct {
    XtensaNoSpillInsn insns[256];
    uint8_t boundary[(2049u + 7u) / 8u];
    uint8_t in_lo[256], in_hi[256];
    uint8_t reachable[(256u + 7u) / 8u];
    uint16_t cfg_queue[256];
    /* Reuse forward definite-init arrays for backward liveness after their last use. */
    uint8_t low_live_out[256];
    uint8_t call_hi_live_out[256];
} XtensaNoSpillScratch;

typedef struct {
    uint16_t start;
    uint16_t end;
    uint8_t vreg;
    uint8_t high;
    uint8_t crosses_call;
    uint8_t crosses_branch;
} XtensaNoSpillInterval;

/*
 * Helper calls in the 0xFC family (HEAP_REALLOC, HEAP_CALLOC, ...) publish
 * their returned Value[] payload only into the compatibility slot. When the
 * SSA allocator placed that result generation in a spill slot, the next
 * instruction's spill bridge reloads the compatibility view from the stale
 * spill area and the fresh helper result is lost. Publish the returned
 * payload into the result's own SSA spill slot right after the
 * compatibility publish so the spill bridge restores the fresh generation.
 */
static void xtensa_ssa_publish_call_result_spill(
    XtensaJitContext *ctx, XtensaNoSpillMap *map, uint8_t rd, uint8_t res_reg)
{
    if (!ctx || ctx->error || !map || !map->ssa_current_valid ||
        map->ssa_current_index >= map->ssa_insn_count) return;
    const uint8_t ci = map->ssa_current_index;
    for (uint8_t ri = 0; ri < map->ssa_insn_result_count[ci]; ++ri) {
        if (map->ssa_insn_result_regs[ci][ri] != rd) continue;
        const uint16_t slot = map->ssa_insn_result_spills[ci][ri];
        if (slot == ESPB_XTENSA_SSA_NO_SPILL) {
            if (!map->ssa_insn_phys_maps) return;
            const size_t off = (size_t)ci * XTENSA_SSA_INSN_MAP_STRIDE +
                XTENSA_SSA_INSN_RESULT_OFFSET + (size_t)ri * 2u;
            const uint8_t phys_lo = map->ssa_insn_phys_maps[off];
            const uint8_t phys_hi = map->ssa_insn_phys_maps[off + 1u];
            if (phys_lo != ESPB_XTENSA_SSA_NO_PHYS && phys_lo != res_reg)
                emit_mov_n(ctx, phys_lo, res_reg);
            if (map->ssa_insn_result_widths[ci][ri] == 64u &&
                phys_hi != ESPB_XTENSA_SSA_NO_PHYS && phys_hi != res_reg)
                emit_movi(ctx, phys_hi, 0);
            return;
        }
        const uint16_t off = (uint16_t)(64u + (uint32_t)slot * 8u);
        emit_s32i(ctx, res_reg, 1u, off);
        if (map->ssa_insn_result_widths[ci][ri] == 64u)
            emit_s32i(ctx, 0u, 1u, (uint16_t)(off + 4u));
        return;
    }
}

static void xtensa_try_detect_hardware_loop(const EspbFunctionBody* body,
                                             uint16_t count,
                                             const XtensaNoSpillInsn* insns,
                                             const uint8_t* low_live_in,
                                             const uint8_t* low_live_out,
                                             const uint8_t* high_out,
                                             XtensaNoSpillMap* out)
{
    if (!body || !body->code || !insns || !out ||
        count < 8u || count > 64u || body->code_size > 256u)
        return;

    int16_t back_idx = -1;
    uint8_t backedge_count = 0;
    for (uint16_t i = 0; i < count; ++i) {
        if (insns[i].decoded.branch_kind == 1u && insns[i].decoded.target_index >= 0 &&
            insns[i].decoded.target_index < (int16_t)i) {
            back_idx = (int16_t)i;
            ++backedge_count;
        }
    }
    if (backedge_count != 1u || back_idx < 0 || (uint16_t)(back_idx + 2) >= count)
        return;

    const uint16_t back = (uint16_t)back_idx;
    const uint16_t header = (uint16_t)insns[back].decoded.target_index;
    const uint16_t stub = (uint16_t)(back + 1u);
    const uint16_t exit_idx = (uint16_t)(stub + 1u);
    if (header >= back || insns[stub].decoded.branch_kind != 1u ||
        insns[stub].decoded.target_index != (int16_t)exit_idx ||
        insns[stub].target_offset != insns[exit_idx].offset)
        return;

    /*
     * Hardware LOOP state is not preserved across C helpers/local CALLs.
     * Keep counted-loop lowering on the normal branch path whenever the loop
     * body crosses a helper or call boundary; otherwise the LOOP setup can
     * misidentify a reused LDC.I32 as its counter initialization.
     */
    for (uint16_t i = header; i <= back; ++i) {
        if (insns[i].call_index != 0xFFu || insns[i].barrier)
            return;
    }

    int16_t exit_branch_idx = -1;
    for (uint16_t i = (uint16_t)(header + 1u); i < back; ++i) {
        if (insns[i].decoded.branch_kind == 2u && insns[i].decoded.target_index == (int16_t)stub) {
            if (exit_branch_idx >= 0) return;
            exit_branch_idx = (int16_t)i;
        }
    }
    if (exit_branch_idx <= 0) return;

    const uint16_t br = (uint16_t)exit_branch_idx;
    const uint16_t cmp = (uint16_t)(br - 1u);
    const uint16_t cmp_off = insns[cmp].offset;
    const uint16_t br_off = insns[br].offset;
    if (body->code[cmp_off] != 0xC0u || body->code[br_off] != 0x03u ||
        br_off != (uint16_t)(cmp_off + 4u))
        return;

    const uint8_t cmp_rd = body->code[cmp_off + 1u];
    const uint8_t cmp_r1 = body->code[cmp_off + 2u];
    const uint8_t cmp_r2 = body->code[cmp_off + 3u];
    if (cmp_rd >= 8u || body->code[br_off + 1u] != cmp_rd ||
        ((low_live_out[br] | high_out[br]) & (uint8_t)(1u << cmp_rd)))
        return;

    for (uint16_t i = 0; i < count; ++i) {
        if (insns[i].decoded.target_index == (int16_t)cmp ||
            insns[i].decoded.target_index == (int16_t)br ||
            (insns[i].decoded.target_index == (int16_t)stub && i != br))
            return;
    }

    int16_t inc_idx = -1;
    uint8_t counter_reg = 0xFFu;
    for (uint16_t i = (uint16_t)(br + 1u); i < back; ++i) {
        const uint16_t off = insns[i].offset;
        if (body->code[off] != 0x40u) continue;
        const uint8_t rd = body->code[off + 1u];
        const uint8_t rs = body->code[off + 2u];
        const int8_t imm = (int8_t)body->code[off + 3u];
        if (rd == rs && imm == 1) {
            if (inc_idx >= 0) return;
            inc_idx = (int16_t)i;
            counter_reg = rd;
        }
    }
    if (inc_idx < 0 || counter_reg >= 8u) return;

    uint8_t bound_reg;
    if (cmp_r1 == counter_reg && cmp_r2 < 8u && cmp_r2 != counter_reg) {
        bound_reg = cmp_r2;
    } else if (cmp_r2 == counter_reg && cmp_r1 < 8u && cmp_r1 != counter_reg) {
        bound_reg = cmp_r1;
    } else {
        return;
    }

    const uint8_t counter_bit = (uint8_t)(1u << counter_reg);
    const uint8_t bound_bit = (uint8_t)(1u << bound_reg);
    int16_t init_idx = -1;
    int32_t start_value = 0;
    for (uint16_t i = 0; i < header; ++i) {
        if (insns[i].write_lo & counter_bit) {
            const uint16_t off = insns[i].offset;
            if (body->code[off] == 0x18u && body->code[off + 1u] == counter_reg) {
                init_idx = (int16_t)i;
                memcpy(&start_value, body->code + off + 2u, sizeof(start_value));
            } else {
                init_idx = -1;
            }
        }
    }
    if (init_idx < 0 || start_value < 1 || start_value > 128)
        return;
    for (uint16_t i = (uint16_t)(init_idx + 1); i < header; ++i) {
        if ((insns[i].read_lo | insns[i].read_hi |
             insns[i].write_lo | insns[i].write_hi) & counter_bit)
            return;
    }

    for (uint16_t i = header; i <= back; ++i) {
        if (insns[i].barrier || insns[i].call_index != 0xFFu) return;
        if (insns[i].write_lo & counter_bit) {
            if (i != (uint16_t)inc_idx) return;
        }
        if ((insns[i].read_lo & counter_bit) && i != cmp && i != (uint16_t)inc_idx)
            return;
        if (insns[i].read_hi & counter_bit) return;
        if ((insns[i].write_hi & counter_bit) && i != (uint16_t)inc_idx)
            return;
        if (insns[i].decoded.branch_kind == 1u || insns[i].decoded.branch_kind == 2u) {
            if (i != back && i != br) return;
        }
    }
    if (low_live_in[exit_idx] & counter_bit) return;
    for (uint16_t i = exit_idx; i < count; ++i) {
        if (insns[i].read_hi & counter_bit) return;
    }

    int16_t guard_cmp_idx = -1;
    int16_t guard_br_idx = -1;
    for (uint16_t g = 0; g + 1u < (uint16_t)init_idx; ++g) {
        const uint16_t off = insns[g].offset;
        if (body->code[off] != 0xC2u || insns[g + 1u].decoded.branch_kind != 2u)
            continue;
        const uint8_t guard_rd = body->code[off + 1u];
        const uint8_t guard_r1 = body->code[off + 2u];
        const uint8_t guard_r2 = body->code[off + 3u];
        const uint16_t guard_br_off = insns[g + 1u].offset;
        if (guard_r1 != bound_reg || guard_r2 >= 8u ||
            body->code[guard_br_off] != 0x03u ||
            body->code[guard_br_off + 1u] != guard_rd ||
            insns[g + 1u].decoded.target_index < 0 ||
            insns[g + 1u].decoded.target_index >= (int16_t)header)
            continue;

        int32_t guard_constant = 0;
        bool constant_loaded = false;
        const uint8_t guard_const_bit = (uint8_t)(1u << guard_r2);
        for (uint16_t k = 0; k < g; ++k) {
            if (insns[k].write_lo & guard_const_bit) {
                const uint16_t k_off = insns[k].offset;
                if (body->code[k_off] == 0x18u && body->code[k_off + 1u] == guard_r2) {
                    memcpy(&guard_constant, body->code + k_off + 2u, sizeof(guard_constant));
                    constant_loaded = (guard_constant == start_value);
                } else {
                    constant_loaded = false;
                }
            }
        }
        if (constant_loaded) {
            guard_cmp_idx = (int16_t)g;
            guard_br_idx = (int16_t)(g + 1u);
            break;
        }
    }
    if (guard_cmp_idx < 0 || guard_br_idx < 0) return;
    for (uint16_t i = (uint16_t)guard_cmp_idx; i <= back; ++i) {
        if (insns[i].write_lo & bound_bit) return;
    }

    int16_t preheader_idx = -1;
    uint8_t header_pred_count = 0;
    for (uint16_t i = 0; i < count; ++i) {
        if (insns[i].decoded.target_index == (int16_t)header) {
            if (i == back) continue;
            if (i < header && insns[i].decoded.branch_kind == 1u && i > (uint16_t)init_idx) {
                preheader_idx = (int16_t)i;
                ++header_pred_count;
            } else {
                return;
            }
        }
    }
    if (header_pred_count != 1u || preheader_idx < 0 ||
        preheader_idx <= guard_br_idx)
        return;

    for (uint16_t i = 0; i < count; ++i) {
        const int16_t target = insns[i].decoded.target_index;
        if (target >= (int16_t)(guard_br_idx + 1) && target <= preheader_idx)
            return;
    }

    /*
     * The current hardware-LOOP rewrite replaces the explicit compare/branch
     * and increment with LCOUNT updates. Keep it away from loops carrying
     * 64-bit values until the Xtensa loop lowering has been validated against
     * pair-valued live ranges and the scratch-register contract of I64 ops.
     * Ordinary branch lowering remains available for these loops.
     */
    for (uint16_t i = header; i <= back; ++i) {
        const EspbJitIRDecodedInsn *decoded = &insns[i].decoded;
        for (uint8_t op = 0; op < decoded->operand_count; ++op) {
            if (decoded->operand_width[op] == 64u) {
                ESP_LOGI(TAG, "[XTENSA-HWLOOP-REJECT] I64 operand in loop header=%u insn=%u",
                         (unsigned)header, (unsigned)i);
                return;
            }
        }
        for (uint8_t def = 0; def < decoded->result_count; ++def) {
            if (decoded->result_width[def] == 64u) {
                ESP_LOGI(TAG, "[XTENSA-HWLOOP-REJECT] I64 result in loop header=%u insn=%u",
                         (unsigned)header, (unsigned)i);
                return;
            }
        }
    }

    const int32_t count_adjust = 1 - start_value;
    if (count_adjust < -128 || count_adjust > 127) return;
    const uint16_t header_off = insns[header].offset;
    const uint16_t end_off = insns[exit_idx].offset;
    if (end_off <= header_off || (uint16_t)(end_off - header_off) > 64u)
        return;

    out->loop.header_off = header_off;
    out->loop.end_off = end_off;
    out->loop.init_off = insns[(uint16_t)init_idx].offset;
    out->loop.cmp_off = cmp_off;
    out->loop.br_if_off = br_off;
    out->loop.inc_off = insns[(uint16_t)inc_idx].offset;
    out->loop.backedge_off = insns[back].offset;
    out->loop.exit_stub_off = insns[stub].offset;
    out->loop.counter_reg = counter_reg;
    out->loop.bound_reg = bound_reg;
    out->loop.count_adjust = (int8_t)count_adjust;
    out->loop.enabled = 1u;
}

/*
 * Bounded Xtensa SSA allocation path. It produces per-instruction physical
 * maps consumed directly by the native emitter; unsupported shapes retain
 * the conservative legacy fallback. Scratch is heap-backed and freed after
 * each function's compilation.
 */
typedef struct {
    EspbJitIRBuildWorkspace ws;
    EspbJitIRBlock blocks[64];
    uint8_t reachable_insns[32], leaders[32], phi_queued[64], processed[64];
    uint16_t queue[256], insn_to_block[256], rpo_index[64], idom[64];
    uint64_t def_mask[64], phi_mask[64];
    uint16_t phi_worklist[64];
    uint16_t phi_regs[256], current[64];
    uint16_t *out_values;
    uint32_t frontier_offsets[65], frontier_cursor[64];
    uint16_t frontier_blocks[256], frontier_marks[64];
    uint64_t use_masks[64], live_in_masks[64];
    EspbJitIRInsn ir_insns[256];
    EspbJitIRInsnSemantics semantics[256];
    EspbJitIRPhi phis[256];
    EspbJitIRPhiInput phi_inputs[512];
    EspbJitIRValue values[256];
    uint8_t register_types[64], register_widths[64];
    uint32_t block_positions[64];
    EspbJitIRLiveInterval intervals[256];
    uint16_t order[256], active[256], spill_slots[256];
    uint8_t physical_map[256], physical_hi[256];
    uint8_t crosses_call[256], crosses_branch[256], value_reg[256];
    uint8_t reg_phys_lo[64], reg_phys_hi[64];
    /* One physical pair per bytecode vreg, colored from exact SSA interference. */
    EspbJitIRLiveInterval family_intervals[8];
    uint16_t family_order[8];
    uint8_t reg_family[8], value_family[256], family_conflicts[8];
    uint8_t family_crosses_call[8], family_crosses_branch[8];
    uint8_t family_phys_lo[8], family_phys_hi[8];
    /* Keep this bounded scratch layout covered by the dual-target CI build. */
} XtensaSsaAnalysisScratch;
_Static_assert(sizeof(XtensaSsaAnalysisScratch) <= 24u * 1024u,
               "bounded Xtensa SSA allocation scratch exceeds 24 KiB");

static bool xtensa_ssa_block_dominates(
    uint16_t dominator, uint16_t block, const uint16_t *idom,
    uint16_t block_count)
{
    if (dominator == ESPB_JIT_IR_NO_BLOCK) return true;
    if (dominator >= block_count || block >= block_count || !idom)
        return false;
    for (uint16_t step = 0; step < block_count; ++step) {
        if (block == dominator) return true;
        const uint16_t parent = idom[block];
        if (parent == block || parent == ESPB_JIT_IR_NO_BLOCK ||
            parent >= block_count) break;
        block = parent;
    }
    return false;
}

/*
 * Per-value emission path: build an exact SSA location map for every
 * instruction, then provide the opcode emitter with a per-instruction
 * bytecode-register view. PHI-connected values are allocated as one no-copy
 * physical-register/spill group using CFG interference; explicit operands,
 * results and helper boundaries retain their own exact locations. Instructions
 * that need simultaneous source/result views use the SSA Value[] bridge.
 */
static bool xtensa_try_ssa_allocate_per_insn_map(
    uint32_t func_idx, const XtensaNoSpillScratch *legacy,
    uint16_t instruction_count,
    uint8_t register_count, const EspbJitIR *ir,
    XtensaSsaAnalysisScratch *scratch, XtensaNoSpillMap *map,
    uint16_t *out_failure_detail)
{
    if (out_failure_detail) *out_failure_detail = 0u;
    if (!legacy || !ir || !scratch || !map || instruction_count == 0u ||
        instruction_count > 256u || register_count == 0u || register_count > 64u ||
        ir->block_count == 0u || ir->block_count > 64u) {
        if (out_failure_detail) *out_failure_detail = 0x1000u;
        return false;
    }
    memset(map->ssa_insn_barrier_ordinal, XTENSA_SSA_BARRIER_NONE,
           sizeof(map->ssa_insn_barrier_ordinal));
    map->ssa_barrier_mask_count = 0u;

    for (uint16_t i = 0; i < instruction_count; ++i) {
        const uint8_t branch = legacy->insns[i].decoded.branch_kind;
        if (scratch->insn_to_block[i] == ESPB_JIT_IR_NO_BLOCK) {
            const uint8_t opcode = legacy->insns[i].decoded.opcode;
            /* Return terminators are ABI observations, not SSA block bodies. */
            if (opcode == 0x0Fu) continue;
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x1100u | i);
            return false;
        }
        if (branch == 3u && legacy->insns[i].decoded.opcode != 0x0Fu) {
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x1200u | i);
            return false;
        }
    }
    uint32_t position_count = 0u;
    if (!espb_jit_ir_build_rpo_subslot_intervals(
            ir, scratch->rpo_index, 64u, scratch->block_positions, 64u,
            scratch->intervals, 256u, &position_count)) {
        if (out_failure_detail) *out_failure_detail = 0x2000u;
        return false;
    }
    (void)position_count;

    /*
     * Every entry argument is simultaneously resident at the native entry
     * boundary: the prologue materializes the complete argument set before
     * the first bytecode executes. Subslot intervals normally begin at each
     * argument's first use, which can incorrectly let two disjoint-use
     * arguments share one GPR and makes the entry map impossible to encode.
     * Extend argument live ranges back to entry so allocation reserves
     * distinct physical locations (or distinct spill slots) for that set.
     */
    for (uint16_t v = 0; v < ir->value_count; ++v) {
        if (ir->values[v].flags & ESPB_JIT_IR_VALUE_ARGUMENT)
            scratch->intervals[v].first = 0u;
    }

    /*
     * Keep only simple natural loops on the native path for now. The current
     * bytecode emitter can preserve the single compact loop-carried PHI used
     * by iterative kernels, but complex loop bodies (multiple backedges or
     * more than three blocks in a natural loop) need edge-specific PHI moves.
     * Route only those complex CFGs to the compatibility allocator; this keeps
     * small native-register loops such as Fibonacci eligible.
     */
    uint8_t backedge_count = 0u;
    uint16_t first_backedge_from = ESPB_JIT_IR_NO_BLOCK;
    uint16_t first_backedge_to = ESPB_JIT_IR_NO_BLOCK;
    uint16_t max_natural_loop_blocks = 0u;
    for (uint16_t b = 0; b < ir->block_count; ++b) {
        const uint16_t succ[2] = {
            ir->blocks[b].succ0, ir->blocks[b].succ1
        };
        for (uint8_t e = 0; e < 2u; ++e) {
            const uint16_t header = succ[e];
            if (header == ESPB_JIT_IR_NO_BLOCK || header >= ir->block_count)
                continue;
            if (scratch->rpo_index[header] > scratch->rpo_index[b] ||
                !xtensa_ssa_block_dominates(header, b, scratch->idom,
                                            ir->block_count))
                continue;

            ++backedge_count;
            if (first_backedge_from == ESPB_JIT_IR_NO_BLOCK) {
                first_backedge_from = b;
                first_backedge_to = header;
            }
            uint8_t in_loop[64] = {0};
            uint16_t loop_queue[64];
            uint16_t head = 0u, tail = 0u, loop_blocks = 1u;
            in_loop[header] = 1u;
            if (b != header) {
                in_loop[b] = 1u;
                loop_queue[tail++] = b;
                ++loop_blocks;
            }
            while (head < tail) {
                const uint16_t node = loop_queue[head++];
                for (uint16_t pred = 0; pred < ir->block_count; ++pred) {
                    if (in_loop[pred] ||
                        !xtensa_ssa_block_dominates(
                            header, pred, scratch->idom, ir->block_count))
                        continue;
                    if (ir->blocks[pred].succ0 != node &&
                        ir->blocks[pred].succ1 != node)
                        continue;
                    in_loop[pred] = 1u;
                    if (loop_blocks < UINT16_MAX) ++loop_blocks;
                    if (pred != header && tail < ir->block_count)
                        loop_queue[tail++] = pred;
                }
            }
            if (loop_blocks > max_natural_loop_blocks)
                max_natural_loop_blocks = loop_blocks;
        }
    }
    if (backedge_count > 1u || max_natural_loop_blocks > 3u) {
        if (out_failure_detail)
            *out_failure_detail =
                (uint16_t)(0x1400u | (first_backedge_from & 0xFFu));
        ESP_LOGI(TAG, "[SSA-PER-VALUE-REJECT] Xtensa complex loop requires edge-specific PHI lowering from=%u to=%u backedges=%u loop_blocks=%u",
                 (unsigned)first_backedge_from,
                 (unsigned)first_backedge_to, (unsigned)backedge_count,
                 (unsigned)max_natural_loop_blocks);
        return false;
    }

    /*
     * The RPO subslot intervals account for ordinary and PHI edge uses.
     * Extend loop-invariant values across every backedge without allocating
     * another liveness bitmap: values defined before the loop header and
     * used inside the loop must survive until the backedge. PHI results are
     * redefined at the header and are deliberately not extended here.
     */
    memset(scratch->value_family, 0, ir->value_count);
    for (uint16_t p = 0; p < ir->phi_count; ++p) {
        const uint16_t result = ir->phis[p].result;
        if (result >= ir->value_count) {
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x1300u | p);
            return false;
        }
        scratch->value_family[result] = 0xFFu;
    }
    for (uint16_t b = 0; b < ir->block_count; ++b) {
        const uint16_t succ[2] = {ir->blocks[b].succ0, ir->blocks[b].succ1};
        for (uint8_t e = 0; e < 2u; ++e) {
            const uint16_t header = succ[e];
            if (header == ESPB_JIT_IR_NO_BLOCK) continue;
            if (header >= ir->block_count) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x1310u | b);
                return false;
            }
            if (scratch->rpo_index[header] > scratch->rpo_index[b]) continue;

            const uint32_t header_pos = scratch->block_positions[header] * 2u;
            const uint32_t edge_pos =
                (scratch->block_positions[b] +
                 (uint32_t)ir->blocks[b].insn_count + 1u) * 2u;
            for (uint16_t v = 0; v < ir->value_count; ++v) {
                if (scratch->value_family[v] == 0xFFu) continue;
                const EspbJitIRValue *value = &ir->values[v];
                if (!(value->flags & ESPB_JIT_IR_VALUE_ARGUMENT) &&
                    value->def_block == header)
                    continue;
                if (!xtensa_ssa_block_dominates(
                        value->def_block, header, scratch->idom,
                        ir->block_count))
                    continue;
                EspbJitIRLiveInterval *interval = &scratch->intervals[v];
                if (interval->first > header_pos ||
                    interval->last <= header_pos ||
                    interval->last >= edge_pos)
                    continue;
                interval->last = edge_pos;
            }
        }
    }

    /* Recompute branch/call crossings against the loop-extended intervals. */
    for (uint16_t i = 0; i < instruction_count; ++i) {
        const uint16_t block = scratch->insn_to_block[i];
        if (block == ESPB_JIT_IR_NO_BLOCK || block >= ir->block_count) continue;
        const EspbJitIRBlock *bb = &ir->blocks[block];
        const uint32_t pos =
            (scratch->block_positions[block] + 1u +
             (uint32_t)(i - bb->first_insn)) * 2u;
        const XtensaNoSpillInsn *legacy_insn = &legacy->insns[i];
        const uint8_t opcode = legacy_insn->decoded.opcode;
        const bool branch = legacy_insn->decoded.branch_kind != 0u;
        /*
         * Determine call clobbers from the decoded opcode itself. The call-site
         * table is finalized after this interval pass, so consulting it here
         * can miss CALL/CALL_IMPORT and leave live-through values in a10-a15.
         */
        const bool call_or_barrier =
            opcode == 0x09u || opcode == 0x0Au || legacy_insn->barrier;
        if (!branch && !call_or_barrier) continue;
        for (uint16_t v = 0; v < ir->value_count; ++v) {
            /*
             * A value whose first use is at the barrier can still be live
             * through it. Exclude only a value defined by this instruction
             * (notably a CALL result); include pre-existing values with
             * first == pos so they are assigned a call-preserved GPR or spill.
             */
            const bool live_through =
                scratch->intervals[v].first <= pos &&
                scratch->intervals[v].last > pos &&
                ir->values[v].def_insn != i;
            if (live_through) {
                if (branch) scratch->crosses_branch[v] = 1u;
                if (call_or_barrier) scratch->crosses_call[v] = 1u;
            }
        }
    }

    /*
     * Preserve ABI/high-clear pair requirements without widening every SSA
     * version in a bytecode-register family just because one version carries
     * I64. Value widths are already represented on their exact SSA identities
     * by the IR builder; the legacy mask is only for entry/high-clear needs.
     */
    uint64_t force_pair_mask =
        (uint64_t)map->livein_hi | (uint64_t)map->high_clear_mask;
    for (uint16_t i = 0; i < instruction_count; ++i) {
        const EspbJitIRDecodedInsn *d = &legacy->insns[i].decoded;
        const EspbJitIRInsn *in = &ir->insns[i];
        if (d->opcode == 0x0Fu) force_pair_mask |= UINT64_C(1);
        for (uint8_t op = 0; op < d->operand_count; ++op) {
            if (d->operand_reg[op] == 0u && d->operand_width[op] == 64u &&
                (d->opcode == 0x0Fu || d->opcode == 0x02u ||
                 d->opcode == 0x03u))
                force_pair_mask |= UINT64_C(1);
            /* The decoded width is authoritative for this exact SSA use.
             * Keep it attached to the reaching value, never widen every
             * definition sharing the same bytecode vreg: mixed I32/I64
             * versions are common around helper returns and must stay split. */
            if (d->operand_width[op] == 64u && op < in->operand_count &&
                in->operand[op] < ir->value_count)
                scratch->intervals[in->operand[op]].width = 64u;
        }
        for (uint8_t def = 0; def < d->result_count; ++def) {
            const uint16_t value = def == 0u ? in->result :
                ((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) ?
                    in->result2 : ESPB_JIT_IR_NO_VALUE);
            if (d->result_width[def] == 64u && value < ir->value_count)
                scratch->intervals[value].width = 64u;
        }
    }

    for (uint16_t v = 0; v < ir->value_count; ++v) {
        const uint8_t reg = scratch->value_reg[v];
        if (reg >= register_count) {
            const EspbJitIRValue *value = &ir->values[v];
            if (value->def_insn < instruction_count) {
                const EspbJitIRDecodedInsn *def =
                    &legacy->insns[value->def_insn].decoded;
                ESP_LOGI(TAG, "[SSA-VALUE-REG-REJECT] value=%u reg=%u reg_count=%u flags=0x%02x def_block=%u def_insn=%u opcode=0x%02x results=%u r0=%u r1=%u",
                         (unsigned)v, (unsigned)reg,
                         (unsigned)register_count, (unsigned)value->flags,
                         (unsigned)value->def_block, (unsigned)value->def_insn,
                         (unsigned)def->opcode, (unsigned)def->result_count,
                         (unsigned)def->result_reg[0], (unsigned)def->result_reg[1]);
            } else {
                ESP_LOGI(TAG, "[SSA-VALUE-REG-REJECT] value=%u reg=%u reg_count=%u flags=0x%02x def_block=%u def_insn=%u",
                         (unsigned)v, (unsigned)reg,
                         (unsigned)register_count, (unsigned)value->flags,
                         (unsigned)value->def_block, (unsigned)value->def_insn);
            }
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x3000u | v);
            return false;
        }
        if (reg < 64u && (force_pair_mask & (UINT64_C(1) << reg)))
            scratch->intervals[v].width = 64u;
    }

    uint8_t pool[13], pool_count = 0u;
    uint32_t call_preserved = 0u, branch_scratch = 0u;
    const bool has_calls = map->call_count != 0u || map->barrier_count != 0u;
    if (!espb_xtensa_ssa_build_pool(
            has_calls, true, map->reserve_a8 != 0u, true,
            pool, 13u, &pool_count, &call_preserved, &branch_scratch)) {
        if (out_failure_detail) *out_failure_detail = 0x4000u;
        return false;
    }

    uint16_t spill_count = 0u;
    uint32_t used_preserved = 0u;
    bool allocated_with_group_graph = false;
    if (ir->phi_count == 0u) {
        if (!espb_xtensa_ssa_allocate_values(
                scratch->intervals, ir->value_count,
                scratch->crosses_call, scratch->crosses_branch,
                pool, pool_count, call_preserved, branch_scratch,
                scratch->order, 256u, scratch->active, 256u,
                scratch->physical_map, scratch->physical_hi, 256u,
                scratch->spill_slots, 256u, &spill_count, &used_preserved)) {
            if (out_failure_detail) *out_failure_detail = 0x4100u;
            return false;
        }
        if (ir->value_count >= 80u) {
            uint32_t max_pos = 0u;
            uint16_t width64_values = 0u;
            for (uint16_t v = 0; v < ir->value_count; ++v) {
                if (scratch->intervals[v].last > max_pos)
                    max_pos = scratch->intervals[v].last;
                if (scratch->intervals[v].width == 64u)
                    ++width64_values;
            }
            uint16_t peak_live = 0u;
            uint16_t peak_live64 = 0u;
            for (uint32_t pos = 0; pos <= max_pos; ++pos) {
                uint16_t live = 0u;
                uint16_t live64 = 0u;
                for (uint16_t v = 0; v < ir->value_count; ++v) {
                    const EspbJitIRLiveInterval *interval = &scratch->intervals[v];
                    if (interval->first <= pos && interval->last >= pos) {
                        ++live;
                        if (interval->width == 64u) ++live64;
                    }
                }
                if (live > peak_live) peak_live = live;
                if (live64 > peak_live64) peak_live64 = live64;
            }
            ESP_LOGI(TAG, "[SSA-PRESSURE] func=%u insns=%u values=%u width64=%u peak_live=%u peak_i64=%u spills=%u pool=%u",
                     (unsigned)func_idx, (unsigned)ir->insn_count,
                     (unsigned)ir->value_count, (unsigned)width64_values,
                     (unsigned)peak_live, (unsigned)peak_live64,
                     (unsigned)spill_count, (unsigned)pool_count);
        }
    } else {
        /*
         * Allocate PHI-connected values as one live-range group instead of
         * allocating each SSA version independently and trying to repair the
         * physical assignments afterward. The union interval reserves one
         * GPR pair for the whole no-copy PHI component; unrelated versions
         * remain independently allocatable.
         */
        for (uint16_t v = 0; v < ir->value_count; ++v)
            scratch->value_family[v] = (uint8_t)v;
        for (uint16_t p = 0; p < ir->phi_count; ++p) {
            const EspbJitIRPhi *phi = &ir->phis[p];
            if (phi->result >= ir->value_count) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x4300u | p);
                return false;
            }
            const uint8_t result_root = scratch->value_family[phi->result];
            const uint8_t result_width = scratch->intervals[phi->result].width;
            for (uint16_t k = 0; k < phi->input_count; ++k) {
                const uint16_t input = ir->phi_inputs[phi->first_input + k].value;
                if (input >= ir->value_count ||
                    scratch->intervals[input].width != result_width) {
                    if (out_failure_detail) *out_failure_detail = (uint16_t)(0x4310u | p);
                    return false;
                }
                const uint8_t input_root = scratch->value_family[input];
                if (input_root != result_root) {
                    for (uint16_t v = 0; v < ir->value_count; ++v)
                        if (scratch->value_family[v] == input_root)
                            scratch->value_family[v] = result_root;
                }
            }
        }

        uint8_t root_to_group[256];
        memset(root_to_group, 0xFF, sizeof(root_to_group));
        uint16_t group_count = 0u;
        for (uint16_t v = 0; v < ir->value_count; ++v) {
            const uint8_t root = scratch->value_family[v];
            if (root_to_group[root] == 0xFFu)
                root_to_group[root] = (uint8_t)group_count++;
            scratch->value_family[v] = root_to_group[root];
        }
        if (group_count == 0u || group_count > 256u) {
            if (out_failure_detail) *out_failure_detail = 0x4320u;
            return false;
        }

        const size_t interval_bytes =
            (size_t)group_count * sizeof(EspbJitIRLiveInterval);
        const size_t flag_bytes = (size_t)group_count * 4u;
        const size_t spill_offset = interval_bytes + flag_bytes;
        const size_t conflict_stride = (group_count + 7u) / 8u;
        const size_t conflict_offset =
            spill_offset + (size_t)group_count * sizeof(uint16_t);
        const size_t group_bytes =
            conflict_offset + (size_t)group_count * conflict_stride;
        uint8_t *group_mem = (uint8_t *)heap_caps_calloc(
            1u, group_bytes, MALLOC_CAP_8BIT);
        if (!group_mem) {
            if (out_failure_detail) *out_failure_detail = 0x4330u;
            return false;
        }
        EspbJitIRLiveInterval *group_intervals =
            (EspbJitIRLiveInterval *)group_mem;
        uint8_t *group_crosses_call =
            (uint8_t *)(group_intervals + group_count);
        uint8_t *group_crosses_branch = group_crosses_call + group_count;
        uint8_t *group_physical_lo = group_crosses_branch + group_count;
        uint8_t *group_physical_hi = group_physical_lo + group_count;
        uint16_t *group_spill_slots =
            (uint16_t *)(group_physical_hi + group_count);
        uint8_t *group_conflicts =
            (uint8_t *)(group_spill_slots + group_count);

        for (uint16_t g = 0; g < group_count; ++g)
            group_intervals[g].width = 0u;
        bool groups_valid = true;
        for (uint16_t v = 0; v < ir->value_count; ++v) {
            const uint8_t g = scratch->value_family[v];
            const EspbJitIRLiveInterval *interval = &scratch->intervals[v];
            EspbJitIRLiveInterval *group = &group_intervals[g];
            if (group->width == 0u) group->width = interval->width;
            else if (group->width != interval->width) {
                groups_valid = false;
                break;
            }
            group_crosses_call[g] |= scratch->crosses_call[v];
            group_crosses_branch[g] |= scratch->crosses_branch[v];
            group_spill_slots[g] = ESPB_XTENSA_SSA_NO_SPILL;
        }
        if (groups_valid) {
            for (uint16_t g = 0; g < group_count; ++g) {
                if (group_intervals[g].width == 0u) {
                    groups_valid = false;
                    break;
                }
            }
        }
        if (!groups_valid) {
            heap_caps_free(group_mem);
            if (out_failure_detail) *out_failure_detail = 0x4341u;
            return false;
        }

        /*
         * Build interference from CFG liveness, not linearized RPO interval
         * overlap. Values on mutually exclusive branch paths can therefore
         * share a PHI family register without being rejected by a false edge.
         */
        const size_t value_words = ((size_t)ir->value_count + 63u) / 64u;
        const size_t live_plane_words = (size_t)ir->block_count * value_words;
        const size_t live_scratch_words =
            espb_jit_ir_liveness_scratch_words(ir->block_count, ir->value_count);
        const size_t live_total_words =
            live_scratch_words + live_plane_words * 2u + value_words;
        uint64_t *live_mem = (uint64_t *)heap_caps_calloc(
            live_total_words, sizeof(uint64_t), MALLOC_CAP_8BIT);
        if (!live_mem) {
            heap_caps_free(group_mem);
            if (out_failure_detail) *out_failure_detail = 0x4343u;
            return false;
        }
        uint64_t *live_scratch = live_mem;
        uint64_t *live_in = live_scratch + live_scratch_words;
        uint64_t *live_out = live_in + live_plane_words;
        uint64_t *live_temp = live_out + live_plane_words;
        const bool graph_ready = espb_jit_ir_build_group_interference(
            ir, scratch->value_family, group_count,
            group_conflicts, (uint16_t)conflict_stride,
            live_scratch, live_scratch_words,
            live_in, live_out, live_plane_words,
            live_temp, value_words);
        heap_caps_free(live_mem);
        if (!graph_ready) {
            heap_caps_free(group_mem);
            if (out_failure_detail) *out_failure_detail = 0x4344u;
            return false;
        }

        uint16_t group_spill_count = 0u;
        const bool allocated = espb_xtensa_ssa_allocate_groups(
            group_intervals, group_crosses_call, group_crosses_branch, group_count,
            group_conflicts, (uint16_t)conflict_stride,
            pool, pool_count, call_preserved, branch_scratch,
            scratch->order, 256u,
            group_physical_lo, group_physical_hi, group_count,
            group_spill_slots, group_count, &group_spill_count,
            &used_preserved);
        spill_count = group_spill_count;
        if (!allocated) {
            ESP_LOGI(TAG, "[SSA-GROUP-REJECT] values=%u groups=%u pool=%u reason=cfg-graph-color",
                     (unsigned)ir->value_count, (unsigned)group_count,
                     (unsigned)pool_count);
            heap_caps_free(group_mem);
            if (out_failure_detail) *out_failure_detail = 0x4342u;
            return false;
        }
        allocated_with_group_graph = true;
        for (uint16_t v = 0; v < ir->value_count; ++v) {
            const uint8_t g = scratch->value_family[v];
            scratch->physical_map[v] = group_physical_lo[g];
            scratch->physical_hi[v] = group_physical_hi[g];
            scratch->spill_slots[v] = group_spill_slots[g];
        }
        heap_caps_free(group_mem);
    }

    /*
     * Local CALL/helper boundaries are synchronized by the per-instruction
     * Value[] bridge below. Its 64-bit masks cover high vregs, and the bridge
     * materializes spilled SSA values from their assigned spill slots before
     * the helper reads Value[]. Keep imports excluded at the caller's ABI gate;
     * do not reject local calls merely because a live high vreg is spilled.
     */

    bool allocation_valid = true;
    if (allocated_with_group_graph) {
        for (uint16_t v = 0; v < ir->value_count; ++v) {
            const uint8_t lo = scratch->physical_map[v];
            const uint8_t hi = scratch->physical_hi[v];
            const bool width64 = scratch->intervals[v].width == 64u;
            const bool spilled = scratch->spill_slots[v] != ESPB_XTENSA_SSA_NO_SPILL;
            if ((spilled && (lo != ESPB_XTENSA_SSA_NO_PHYS ||
                             hi != ESPB_XTENSA_SSA_NO_PHYS)) ||
                (!spilled && (lo == ESPB_XTENSA_SSA_NO_PHYS ||
                              (width64 && (hi == ESPB_XTENSA_SSA_NO_PHYS || hi == lo)) ||
                              (!width64 && hi != ESPB_XTENSA_SSA_NO_PHYS)))) {
                allocation_valid = false;
                break;
            }
        }
    } else {
        allocation_valid = espb_jit_ir_validate_allocation(
            scratch->intervals, ir->value_count,
            scratch->physical_map, scratch->physical_hi,
            scratch->spill_slots,
            ESPB_XTENSA_SSA_NO_PHYS, ESPB_XTENSA_SSA_NO_SPILL);
    }
    if (!allocation_valid) {
        for (uint16_t a = 0; a < ir->value_count; ++a) {
            if (scratch->physical_map[a] == ESPB_XTENSA_SSA_NO_PHYS) continue;
            for (uint16_t b = (uint16_t)(a + 1u); b < ir->value_count; ++b) {
                if (scratch->physical_map[a] == ESPB_XTENSA_SSA_NO_PHYS) continue;
                const bool overlap =
                    scratch->intervals[a].first <= scratch->intervals[b].last &&
                    scratch->intervals[b].first <= scratch->intervals[a].last;
                const bool physical_conflict =
                    scratch->physical_map[a] == scratch->physical_map[b] ||
                    scratch->physical_map[a] == scratch->physical_hi[b] ||
                    scratch->physical_hi[a] == scratch->physical_map[b] ||
                    (scratch->physical_hi[a] != ESPB_XTENSA_SSA_NO_PHYS &&
                     scratch->physical_hi[a] == scratch->physical_hi[b]);
                if (overlap && physical_conflict) {
                    ESP_LOGI(TAG, "[SSA-ALLOC-CONFLICT] a=%u b=%u reg=%u/%u interval=%u-%u/%u-%u",
                             (unsigned)a, (unsigned)b,
                             (unsigned)scratch->physical_map[a],
                             (unsigned)scratch->physical_map[b],
                             (unsigned)scratch->intervals[a].first,
                             (unsigned)scratch->intervals[a].last,
                             (unsigned)scratch->intervals[b].first,
                             (unsigned)scratch->intervals[b].last);
                }
            }
        }
        if (out_failure_detail) *out_failure_detail = 0x4101u;
        return false;
    }
    (void)used_preserved;

    /*
     * Coalesce a dying source with its same-vreg result when the subslot
     * intervals do not overlap. This is required by the legacy opcode
     * interface, which exposes one physical location for a register that is
     * both read and written by the same instruction (notably call results).
     */
    for (uint16_t i = 0; i < instruction_count; ++i) {
        if (scratch->insn_to_block[i] == ESPB_JIT_IR_NO_BLOCK) continue;
        const EspbJitIRDecodedInsn *d = &legacy->insns[i].decoded;
        const EspbJitIRInsn *in = &ir->insns[i];
        for (uint8_t def = 0; def < d->result_count; ++def) {
            const uint8_t dst_reg = d->result_reg[def];
            const uint16_t dst_value = def == 0u ? in->result :
                ((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) ?
                    in->result2 : ESPB_JIT_IR_NO_VALUE);
            if (dst_reg >= register_count || dst_value >= ir->value_count)
                continue;
            for (uint8_t op = 0; op < d->operand_count; ++op) {
                if (d->operand_reg[op] != dst_reg) continue;
                const uint16_t src_value = in->operand[op];
                if (src_value >= ir->value_count || src_value == dst_value)
                    continue;
                if (scratch->intervals[src_value].last >=
                        scratch->intervals[dst_value].first ||
                    scratch->intervals[src_value].width !=
                        scratch->intervals[dst_value].width)
                    continue;
                const uint8_t old_lo = scratch->physical_map[dst_value];
                const uint8_t old_hi = scratch->physical_hi[dst_value];
                const uint8_t src_lo = scratch->physical_map[src_value];
                const uint8_t src_hi = scratch->physical_hi[src_value];
                if (src_lo == ESPB_XTENSA_SSA_NO_PHYS ||
                    ((src_hi == ESPB_XTENSA_SSA_NO_PHYS) !=
                     (old_hi == ESPB_XTENSA_SSA_NO_PHYS)))
                    continue;
                scratch->physical_map[dst_value] = src_lo;
                scratch->physical_hi[dst_value] = src_hi;
                if (!espb_jit_ir_validate_allocation(
                        scratch->intervals, ir->value_count,
                        scratch->physical_map, scratch->physical_hi,
                        scratch->spill_slots,
                        ESPB_XTENSA_SSA_NO_PHYS, ESPB_XTENSA_SSA_NO_SPILL)) {
                    scratch->physical_map[dst_value] = old_lo;
                    scratch->physical_hi[dst_value] = old_hi;
                }
            }
        }
    }

    uint8_t *insn_maps = (uint8_t *)heap_caps_malloc(
        (size_t)instruction_count * XTENSA_SSA_INSN_MAP_STRIDE,
        MALLOC_CAP_8BIT);
    uint16_t *insn_spills = (uint16_t *)heap_caps_malloc(
        (size_t)instruction_count * 64u * sizeof(uint16_t), MALLOC_CAP_8BIT);
    if (!insn_maps || !insn_spills) {
        heap_caps_free(insn_maps);
        heap_caps_free(insn_spills);
        if (out_failure_detail) *out_failure_detail = 0x4200u;
        return false;
    }
    memset(insn_maps, ESPB_XTENSA_SSA_NO_PHYS,
           (size_t)instruction_count * XTENSA_SSA_INSN_MAP_STRIDE);
    for (size_t si = 0; si < (size_t)instruction_count * 64u; ++si)
        insn_spills[si] = ESPB_XTENSA_SSA_NO_SPILL;

    uint8_t entry_lo[64], entry_hi[64];
    memset(entry_lo, ESPB_XTENSA_SSA_NO_PHYS, sizeof(entry_lo));
    memset(entry_hi, ESPB_XTENSA_SSA_NO_PHYS, sizeof(entry_hi));
    for (uint8_t r = 0; r < 64u; ++r)
        map->ssa_entry_spill_slots[r] = ESPB_XTENSA_SSA_NO_SPILL;
    bool valid = true;
    bool livein_phys[16] = {false};
    map->ssa_entry_arg_mask = 0u;
    map->ssa_entry_i64_mask = 0u;
    for (uint16_t v = 0; v < ir->value_count && valid; ++v) {
        if (!(ir->values[v].flags & ESPB_JIT_IR_VALUE_ARGUMENT)) continue;
        /*
         * The allocator may give an unused entry value a zero-length
         * interval and reuse its physical register. It must not participate
         * in entry materialization: there is no read to satisfy.
         */
        if (scratch->intervals[v].first == scratch->intervals[v].last)
            continue;
        const uint8_t r = scratch->value_reg[v];
        if (r >= register_count || r >= 64u) {
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x5000u | (r & 0x3Fu));
            valid = false;
            break;
        }
        if (scratch->physical_map[v] == ESPB_XTENSA_SSA_NO_PHYS &&
            scratch->spill_slots[v] == ESPB_XTENSA_SSA_NO_SPILL)
            continue; /* Dead entry value: no materialization is required. */
        const uint64_t bit = UINT64_C(1) << r;
        map->ssa_entry_arg_mask |= bit;
        if (scratch->intervals[v].width == 64u)
            map->ssa_entry_i64_mask |= bit;
        const uint8_t phys = scratch->physical_map[v];
        const uint8_t high = scratch->physical_hi[v];
        const uint16_t spill = scratch->spill_slots[v];

        /*
         * Several entry SSA values can represent the same virtual register
         * at different widths. They share one incoming v_regs slot and must
         * be merged into one entry mapping instead of being counted as two
         * independent physical live-ins.
         */
        if (entry_lo[r] != ESPB_XTENSA_SSA_NO_PHYS ||
            map->ssa_entry_spill_slots[r] != ESPB_XTENSA_SSA_NO_SPILL) {
            if (entry_lo[r] == phys &&
                map->ssa_entry_spill_slots[r] == spill &&
                (entry_hi[r] == ESPB_XTENSA_SSA_NO_PHYS ||
                 high == ESPB_XTENSA_SSA_NO_PHYS || entry_hi[r] == high)) {
                if (high != ESPB_XTENSA_SSA_NO_PHYS) entry_hi[r] = high;
                continue;
            }
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x5400u | (r & 0x3Fu));
            valid = false;
            break;
        }

        entry_lo[r] = phys;
        entry_hi[r] = high;
        if (phys == ESPB_XTENSA_SSA_NO_PHYS) {
            if (spill == ESPB_XTENSA_SSA_NO_SPILL) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x5010u | (r & 0x3Fu));
                valid = false;
                break;
            }
            map->ssa_entry_spill_slots[r] = spill;
            continue;
        }
        if (phys < 3u || phys > 15u || livein_phys[phys]) {
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x5200u | (r & 0x3Fu));
            valid = false;
            break;
        }
        livein_phys[phys] = true;
        if (scratch->intervals[v].width == 64u) {
            if (high < 3u || high > 15u || livein_phys[high]) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x5300u | (r & 0x3Fu));
                valid = false;
                break;
            }
            livein_phys[high] = true;
        }
    }

    for (uint16_t i = 0; i < instruction_count && valid; ++i) {
        const EspbJitIRDecodedInsn *d = &legacy->insns[i].decoded;
        uint8_t *insn_map =
            &insn_maps[(size_t)i * XTENSA_SSA_INSN_MAP_STRIDE];
        uint8_t *lo_map = insn_map;
        uint8_t *hi_map = lo_map + 64u;
        uint8_t *operand_map = insn_map + XTENSA_SSA_INSN_OPERAND_OFFSET;
        uint8_t *result_map = insn_map + XTENSA_SSA_INSN_RESULT_OFFSET;
        uint16_t *reg_spills = &insn_spills[(size_t)i * 64u];
        map->ssa_insn_read_lo[i] = legacy->insns[i].read_lo;
        map->ssa_insn_read_hi[i] = legacy->insns[i].read_hi;
        map->ssa_insn_write_lo[i] = legacy->insns[i].write_lo;
        map->ssa_insn_write_hi[i] = legacy->insns[i].write_hi;
        map->ssa_insn_operand_count[i] = d->operand_count;
        map->ssa_insn_result_count[i] = d->result_count;
        map->ssa_insn_bridge[i] = 0u;
        bool instruction_location_bridge = false;
        for (uint8_t oi = 0; oi < 3u; ++oi)
            map->ssa_insn_operand_spills[i][oi] = ESPB_XTENSA_SSA_NO_SPILL;
        for (uint8_t ri = 0; ri < 2u; ++ri)
            map->ssa_insn_result_spills[i][ri] = ESPB_XTENSA_SSA_NO_SPILL;
        for (uint8_t oi = 0; oi < d->operand_count && oi < 3u; ++oi) {
            map->ssa_insn_operand_regs[i][oi] = d->operand_reg[oi];
            map->ssa_insn_operand_widths[i][oi] = d->operand_width[oi];
        }
        for (uint8_t ri = 0; ri < d->result_count && ri < 2u; ++ri) {
            map->ssa_insn_result_regs[i][ri] = d->result_reg[ri];
            map->ssa_insn_result_widths[i][ri] = d->result_width[ri];
        }
        if (d->opcode == 0x0Fu) {
            /* Resolve END from the last dominating SSA definition of v0. */
            if (d->operand_count > 1u) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x62F0u | i);
                valid = false;
                break;
            }
            const uint8_t return_reg = (d->operand_count != 0u)
                ? d->operand_reg[0] : 0u;
            uint16_t return_block =
                scratch->insn_to_block[i] != ESPB_JIT_IR_NO_BLOCK
                    ? scratch->insn_to_block[i]
                    : ((i != 0u) ? scratch->insn_to_block[i - 1u]
                                : ESPB_JIT_IR_NO_BLOCK);
            if (return_block == ESPB_JIT_IR_NO_BLOCK && ir->block_count == 1u)
                return_block = 0u;
            if (return_block == ESPB_JIT_IR_NO_BLOCK) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6300u | i);
                valid = false;
                break;
            }
            uint16_t return_value = ESPB_JIT_IR_NO_VALUE;
            /*
             * The SSA builder has already renamed END's explicit return
             * operand to the exact reaching definition (including a PHI at a
             * join). Use that identity directly instead of reconstructing it
             * from bytecode-register definitions and dominators.
             */
            const EspbJitIRInsn *end_ir = &ir->insns[i];
            if (end_ir->operand_count == 1u &&
                end_ir->operand[0] < ir->value_count) {
                return_value = end_ir->operand[0];
            }
            /*
             * Some legacy END encodings omit an explicit operand. Resolve
             * those from the return block's PHI first, then its dominator
             * chain as a conservative fallback.
             */
            const EspbJitIRBlock *return_bb = &ir->blocks[return_block];
            for (uint16_t p = 0;
                 p < return_bb->phi_count &&
                 return_value == ESPB_JIT_IR_NO_VALUE; ++p) {
                const uint16_t phi_value =
                    ir->phis[return_bb->first_phi + p].result;
                if (phi_value < ir->value_count &&
                    scratch->value_reg[phi_value] == return_reg) {
                    return_value = phi_value;
                    break;
                }
            }
            for (uint16_t v = 0;
                 v < ir->value_count &&
                 return_value == ESPB_JIT_IR_NO_VALUE; ++v) {
                if (scratch->value_reg[v] != return_reg) continue;
                const uint16_t def_block = ir->values[v].def_block;
                if (!xtensa_ssa_block_dominates(
                        def_block, return_block, scratch->idom,
                        ir->block_count))
                    continue;
                if (return_value == ESPB_JIT_IR_NO_VALUE) {
                    return_value = v;
                    continue;
                }
                const uint16_t current_block = ir->values[return_value].def_block;
                const uint16_t def = ir->values[v].def_insn;
                const uint16_t current_def = ir->values[return_value].def_insn;
                if (def_block == current_block) {
                    if (def != ESPB_JIT_IR_NO_VALUE &&
                        (current_def == ESPB_JIT_IR_NO_VALUE || def > current_def))
                        return_value = v;
                } else if (xtensa_ssa_block_dominates(
                               current_block, def_block, scratch->idom,
                               ir->block_count)) {
                    /* The candidate is defined deeper on the dominator chain. */
                    return_value = v;
                } else if (!xtensa_ssa_block_dominates(
                               def_block, current_block, scratch->idom,
                               ir->block_count)) {
                    if (out_failure_detail)
                        *out_failure_detail = (uint16_t)(0x6340u | i);
                    valid = false;
                    break;
                }
            }
            if (!valid) break;
            if (return_reg >= register_count ||
                return_value == ESPB_JIT_IR_NO_VALUE) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6300u | i);
                valid = false;
                break;
            }
            const uint8_t lo = scratch->physical_map[return_value];
            const uint8_t hi = scratch->physical_hi[return_value];
            const uint16_t spill = scratch->spill_slots[return_value];
            if ((lo == ESPB_XTENSA_SSA_NO_PHYS &&
                 spill == ESPB_XTENSA_SSA_NO_SPILL) ||
                (d->operand_count != 0u && d->operand_width[0] == 64u &&
                 hi == ESPB_XTENSA_SSA_NO_PHYS &&
                 spill == ESPB_XTENSA_SSA_NO_SPILL) ||
                (lo != ESPB_XTENSA_SSA_NO_PHYS && lo >= 16u) ||
                (hi != ESPB_XTENSA_SSA_NO_PHYS && hi >= 16u)) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6310u | i);
                valid = false;
                break;
            }
            if (spill != ESPB_XTENSA_SSA_NO_SPILL) {
                if (reg_spills[return_reg] != ESPB_XTENSA_SSA_NO_SPILL &&
                    reg_spills[return_reg] != spill) {
                    if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6318u | i);
                    valid = false;
                    break;
                }
                reg_spills[return_reg] = spill;
            } else {
                lo_map[return_reg] = lo;
                hi_map[return_reg] = hi;
            }
            const XtensaNoSpillInsn *legacy_insn = &legacy->insns[i];
            const uint8_t bit = (uint8_t)(1u << return_reg);
            if (return_reg < 8u &&
                ((legacy_insn->read_hi | legacy_insn->write_hi) & bit) &&
                hi == ESPB_XTENSA_SSA_NO_PHYS) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6320u | i);
                valid = false;
                break;
            }
            /*
             * The END emitter consumes the ordered operand mapping, not the
             * per-vreg compatibility view. Publish the resolved return value
             * into the operand section so the exact reaching SSA definition
             * is materialized at the ABI boundary.
             */
            operand_map[0] = lo;
            operand_map[1] = hi;
            map->ssa_insn_operand_spills[i][0] = spill;
            map->ssa_insn_offsets[i] = legacy->insns[i].offset;
            continue;
        }
        if (scratch->insn_to_block[i] == ESPB_JIT_IR_NO_BLOCK) {
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6400u | i);
            valid = false;
            break;
        }
        const EspbJitIRInsn *in = &ir->insns[i];
        if (d->operand_count != in->operand_count ||
            d->result_count > 2u || d->operand_count > 3u) {
            if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6000u | i);
            valid = false;
            break;
        }
        for (uint8_t op = 0; op < d->operand_count; ++op) {
            const uint8_t reg = d->operand_reg[op];
            const uint16_t value = in->operand[op];
            if (reg >= register_count || value >= ir->value_count) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6100u | i);
                valid = false;
                break;
            }
            const uint8_t lo = scratch->physical_map[value];
            const uint8_t hi = scratch->physical_hi[value];
            const uint16_t spill = scratch->spill_slots[value];
            if ((lo == ESPB_XTENSA_SSA_NO_PHYS &&
                 spill == ESPB_XTENSA_SSA_NO_SPILL) ||
                (d->operand_width[op] == 64u &&
                 hi == ESPB_XTENSA_SSA_NO_PHYS &&
                 spill == ESPB_XTENSA_SSA_NO_SPILL) ||
                (lo != ESPB_XTENSA_SSA_NO_PHYS && lo >= 16u) ||
                (hi != ESPB_XTENSA_SSA_NO_PHYS && hi >= 16u)) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6110u | i);
                valid = false;
                break;
            }
            operand_map[(size_t)op * 2u] = lo;
            operand_map[(size_t)op * 2u + 1u] = hi;
            map->ssa_insn_operand_spills[i][op] = spill;
            if ((lo_map[reg] != ESPB_XTENSA_SSA_NO_PHYS &&
                 lo_map[reg] != lo) ||
                (hi_map[reg] != ESPB_XTENSA_SSA_NO_PHYS &&
                 hi_map[reg] != hi)) {
                /* Explicit operand maps are authoritative. If the same
                 * bytecode register is encountered at another location, the
                 * exact bridge will stage it through Value[]; duplicate
                 * operands for one vreg must still denote the same SSA value. */
                for (uint8_t prior = 0; prior < op; ++prior) {
                    if (d->operand_reg[prior] == reg && in->operand[prior] != value) {
                        if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6120u | i);
                        valid = false;
                        break;
                    }
                }
                if (!valid) break;
                instruction_location_bridge = true;
            } else {
                lo_map[reg] = lo;
                hi_map[reg] = hi;
            }
        }
        for (uint8_t def = 0; def < d->result_count && valid; ++def) {
            const uint8_t reg = d->result_reg[def];
            const uint16_t value = def == 0u ? in->result :
                ((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) ?
                    in->result2 : ESPB_JIT_IR_NO_VALUE);
            if (reg >= register_count || value >= ir->value_count) {
                ESP_LOGI(TAG, "[SSA-RESULT-VALUE-REJECT] func=%u insn=%u opcode=0x%02x def=%u reg=%u value=%u ir_values=%u result_count=%u result2_flag=%u block=%u",
                         (unsigned)func_idx, (unsigned)i, (unsigned)d->opcode,
                         (unsigned)def, (unsigned)reg, (unsigned)value,
                         (unsigned)ir->value_count, (unsigned)d->result_count,
                         (unsigned)((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) != 0u),
                         (unsigned)scratch->insn_to_block[i]);
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6200u | i);
                valid = false;
                break;
            }
            const uint8_t lo = scratch->physical_map[value];
            const uint8_t hi = scratch->physical_hi[value];
            const uint16_t spill = scratch->spill_slots[value];
            if ((lo == ESPB_XTENSA_SSA_NO_PHYS &&
                 spill == ESPB_XTENSA_SSA_NO_SPILL) ||
                (d->result_width[def] == 64u &&
                 hi == ESPB_XTENSA_SSA_NO_PHYS &&
                 spill == ESPB_XTENSA_SSA_NO_SPILL) ||
                (lo != ESPB_XTENSA_SSA_NO_PHYS && lo >= 16u) ||
                (hi != ESPB_XTENSA_SSA_NO_PHYS && hi >= 16u)) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6210u | i);
                valid = false;
                break;
            }
            result_map[(size_t)def * 2u] = lo;
            result_map[(size_t)def * 2u + 1u] = hi;
            map->ssa_insn_result_spills[i][def] = spill;
            if ((lo_map[reg] != ESPB_XTENSA_SSA_NO_PHYS &&
                 lo_map[reg] != lo) ||
                (hi_map[reg] != ESPB_XTENSA_SSA_NO_PHYS &&
                 hi_map[reg] != hi)) {
                /* A use and a new definition can legitimately occupy
                 * different physical locations. Keep their exact maps and
                 * force the Value[] bridge for this instruction. */ 
                instruction_location_bridge = true;
            } else {
                lo_map[reg] = lo;
                hi_map[reg] = hi;
            }
        }
        /*
         * The compatibility emitter exposes one Value[] location per vreg.
         * If this instruction reads and redefines the same vreg through
         * different SSA locations, the spill bridge cannot represent both
         * simultaneously; reject this optional map instead of miscompiling.
         */
        for (uint8_t r = 0; r < register_count; ++r) {
            if (reg_spills[r] != ESPB_XTENSA_SSA_NO_SPILL &&
                (lo_map[r] != ESPB_XTENSA_SSA_NO_PHYS ||
                 hi_map[r] != ESPB_XTENSA_SSA_NO_PHYS)) {
                bool explicit_reg = false;
                for (uint8_t oi = 0; oi < d->operand_count; ++oi)
                    if (d->operand_reg[oi] == r) explicit_reg = true;
                for (uint8_t ri = 0; ri < d->result_count; ++ri)
                    if (d->result_reg[ri] == r) explicit_reg = true;
                if (explicit_reg) {
                    instruction_location_bridge = true;
                    continue;
                }
                ESP_LOGI(TAG, "[SSA-SPILL-PHYS-CONFLICT] func=%u insn=%u offset=%u opcode=0x%02x reg=%u spill=%u phys=%u/%u operands=%u results=%u",
                         (unsigned)func_idx, (unsigned)i,
                         (unsigned)legacy->insns[i].offset,
                         (unsigned)d->opcode, (unsigned)r,
                         (unsigned)reg_spills[r], (unsigned)lo_map[r],
                         (unsigned)hi_map[r], (unsigned)d->operand_count,
                         (unsigned)d->result_count);
                for (uint8_t oi = 0; oi < d->operand_count; ++oi) {
                    const uint16_t ov = in->operand[oi];
                    ESP_LOGI(TAG, "[SSA-SPILL-PHYS-OPERAND] op=%u reg=%u value=%u spill=%u phys=%u/%u",
                             (unsigned)oi, (unsigned)d->operand_reg[oi],
                             (unsigned)ov,
                             (unsigned)(ov < ir->value_count ? scratch->spill_slots[ov] : ESPB_XTENSA_SSA_NO_SPILL),
                             (unsigned)(ov < ir->value_count ? scratch->physical_map[ov] : ESPB_XTENSA_SSA_NO_PHYS),
                             (unsigned)(ov < ir->value_count ? scratch->physical_hi[ov] : ESPB_XTENSA_SSA_NO_PHYS));
                }
                for (uint8_t di = 0; di < d->result_count; ++di) {
                    const uint16_t rv = di == 0u ? in->result :
                        ((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) ? in->result2 : ESPB_JIT_IR_NO_VALUE);
                    ESP_LOGI(TAG, "[SSA-SPILL-PHYS-RESULT] def=%u reg=%u value=%u spill=%u phys=%u/%u",
                             (unsigned)di, (unsigned)d->result_reg[di],
                             (unsigned)rv,
                             (unsigned)(rv < ir->value_count ? scratch->spill_slots[rv] : ESPB_XTENSA_SSA_NO_SPILL),
                             (unsigned)(rv < ir->value_count ? scratch->physical_map[rv] : ESPB_XTENSA_SSA_NO_PHYS),
                             (unsigned)(rv < ir->value_count ? scratch->physical_hi[rv] : ESPB_XTENSA_SSA_NO_PHYS));
                }
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6240u | (i & 0x3Fu));
                valid = false;
                break;
            }
        }
        if (!valid) break;
        bool instruction_has_spill = instruction_location_bridge;
        map->ssa_insn_bridge[i] = instruction_location_bridge ? 1u : 0u;
        for (uint8_t r = 0; r < register_count; ++r)
            if (reg_spills[r] != ESPB_XTENSA_SSA_NO_SPILL)
                instruction_has_spill = true;
        for (uint8_t op = 0; op < d->operand_count; ++op) {
            if (map->ssa_insn_operand_spills[i][op] != ESPB_XTENSA_SSA_NO_SPILL) {
                instruction_has_spill = true;
                instruction_location_bridge = true;
            }
        }
        for (uint8_t def = 0; def < d->result_count; ++def) {
            if (map->ssa_insn_result_spills[i][def] != ESPB_XTENSA_SSA_NO_SPILL) {
                instruction_has_spill = true;
                instruction_location_bridge = true;
            }
        }
        if (instruction_location_bridge)
            map->ssa_insn_bridge[i] = 1u;
        if (instruction_has_spill && !instruction_location_bridge) {
            for (uint8_t op = 0; op < d->operand_count && valid; ++op) {
                const uint8_t reg = d->operand_reg[op];
                if (map->ssa_insn_operand_spills[i][op] == ESPB_XTENSA_SSA_NO_SPILL &&
                    (lo_map[reg] != operand_map[(size_t)op * 2u] ||
                     hi_map[reg] != operand_map[(size_t)op * 2u + 1u]))
                    valid = false;
            }
            for (uint8_t def = 0; def < d->result_count && valid; ++def) {
                const uint8_t reg = d->result_reg[def];
                if (map->ssa_insn_result_spills[i][def] == ESPB_XTENSA_SSA_NO_SPILL &&
                    (lo_map[reg] != result_map[(size_t)def * 2u] ||
                     hi_map[reg] != result_map[(size_t)def * 2u + 1u]))
                    valid = false;
            }
            if (!valid) {
                ESP_LOGI(TAG, "[SSA-SPILL-VIEW-CONFLICT] func=%u insn=%u offset=%u opcode=0x%02x",
                         (unsigned)func_idx, (unsigned)i,
                         (unsigned)legacy->insns[i].offset, (unsigned)d->opcode);
                for (uint8_t oi = 0; oi < d->operand_count; ++oi) {
                    const uint8_t reg = d->operand_reg[oi];
                    ESP_LOGI(TAG, "[SSA-SPILL-VIEW-OPERAND] op=%u reg=%u view=%u/%u expected=%u/%u spill=%u",
                             (unsigned)oi, (unsigned)reg,
                             (unsigned)lo_map[reg], (unsigned)hi_map[reg],
                             (unsigned)operand_map[(size_t)oi * 2u],
                             (unsigned)operand_map[(size_t)oi * 2u + 1u],
                             (unsigned)reg_spills[reg]);
                }
                for (uint8_t di = 0; di < d->result_count; ++di) {
                    const uint8_t reg = d->result_reg[di];
                    ESP_LOGI(TAG, "[SSA-SPILL-VIEW-RESULT] def=%u reg=%u view=%u/%u expected=%u/%u spill=%u",
                             (unsigned)di, (unsigned)reg,
                             (unsigned)lo_map[reg], (unsigned)hi_map[reg],
                             (unsigned)result_map[(size_t)di * 2u],
                             (unsigned)result_map[(size_t)di * 2u + 1u],
                             (unsigned)reg_spills[reg]);
                }
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x6250u | (i & 0x3Fu));
                break;
            }
        }
        /*
         * Calls and helper barriers synchronize every live-through vreg via
         * Value[]. Their masks may include values that are not direct operands
         * of the barrier instruction, so materialize the current SSA value for
         * each such vreg in this instruction's physical view.
         */
        const XtensaNoSpillInsn *legacy_insn = &legacy->insns[i];
        uint8_t boundary_save_lo = 0u, boundary_save_hi = 0u;
        uint8_t boundary_reload_lo = 0u, boundary_reload_hi = 0u;
        bool has_call_boundary = false;
        for (uint8_t cidx = 0; cidx < map->call_count; ++cidx) {
            if (map->calls[cidx].offset != legacy->insns[i].offset) continue;
            has_call_boundary = true;
            boundary_save_lo |= map->calls[cidx].save_lo;
            boundary_save_hi |= map->calls[cidx].save_hi;
            boundary_reload_lo |= map->calls[cidx].reload_lo;
            boundary_reload_hi |= map->calls[cidx].reload_hi;
        }
        bool has_helper_boundary = false;
        for (uint16_t bi = 0; bi < map->barrier_count; ++bi) {
            if (map->barrier_offsets[bi] != legacy->insns[i].offset) continue;
            has_helper_boundary = true;
            boundary_save_lo |= map->barrier_save_lo[bi];
            boundary_save_hi |= map->barrier_save_hi[bi];
            boundary_reload_lo |= map->barrier_reload_lo[bi];
            boundary_reload_hi |= map->barrier_reload_hi[bi];
        }

        uint64_t boundary_save_mask =
            (uint64_t)boundary_save_lo | (uint64_t)boundary_save_hi;
        uint64_t boundary_reload_mask =
            (uint64_t)boundary_reload_lo | (uint64_t)boundary_reload_hi;
        /*
         * Legacy high-word liveness is not a reliable type signal: a 32-bit
         * Value can still carry metadata in the upper slot at a helper
         * boundary. Derive pair requirements only from exact SSA widths
         * below (live-through values, call arguments, and explicit operands
         * / results), not from the legacy read_hi/write_hi masks.
         */
        uint64_t boundary_i64_mask = 0u;
        uint64_t boundary_save_i64_mask = 0u;
        uint64_t boundary_reload_i64_mask = 0u;
        if (has_call_boundary || has_helper_boundary) {
            boundary_save_mask |= (uint64_t)legacy_insn->read_lo |
                                  (uint64_t)legacy_insn->read_hi;
            boundary_reload_mask |= (uint64_t)legacy_insn->write_lo |
                                    (uint64_t)legacy_insn->write_hi;
        }
        /*
         * CALL helpers read their arguments from Value[] rather than decoded
         * SSA operands. Materialize every argument, including the high word
         * of 32-bit Values, because the Value tag/union is an 8-byte object.
         * The bytecode verifier bounds this ABI to at most 16 arguments.
         */
        for (uint8_t cidx = 0; cidx < map->call_count; ++cidx) {
            const XtensaNoSpillCallSite *call = &map->calls[cidx];
            if (call->offset != legacy_insn->offset ||
                (legacy_insn->decoded.opcode != 0x09u &&
                 legacy_insn->decoded.opcode != 0x0Au))
                continue;
            if (call->arg_count > register_count || call->arg_count > 16u) {
                if (out_failure_detail)
                    *out_failure_detail = (uint16_t)(0x7240u | i);
                valid = false;
                break;
            }
            for (uint8_t a = 0; a < call->arg_count; ++a) {
                const uint64_t bit = UINT64_C(1) << a;
                boundary_save_mask |= bit;
            }
        }
        if (!valid) break;

        const uint16_t boundary_block = scratch->insn_to_block[i];
        if ((has_call_boundary || has_helper_boundary) &&
            boundary_block != ESPB_JIT_IR_NO_BLOCK &&
            boundary_block < ir->block_count) {
            const EspbJitIRBlock *bb = &ir->blocks[boundary_block];
            const uint32_t pos =
                (scratch->block_positions[boundary_block] + 1u +
                 (uint32_t)(i - bb->first_insn)) * 2u;
            /*
             * CALL argument widths come from the callee signature, already
             * decoded into this CALL's ordered operand metadata. Do not infer
             * them from the reaching SSA value: a bytecode register can hold
             * an older I64 version while the CALL consumes its I32 low word.
             * Using that older definition widens the argument boundary and
             * can make the post-call result reload copy a stale upper word.
             */
            for (uint8_t cidx = 0; cidx < map->call_count && valid; ++cidx) {
                const XtensaNoSpillCallSite *call = &map->calls[cidx];
                if (call->offset != legacy_insn->offset ||
                    (legacy_insn->decoded.opcode != 0x09u &&
                     legacy_insn->decoded.opcode != 0x0Au))
                    continue;
                if (call->arg_count != legacy_insn->decoded.operand_count) {
                    if (out_failure_detail)
                        *out_failure_detail = (uint16_t)(0x7240u | i);
                    valid = false;
                    break;
                }
                for (uint8_t a = 0; a < call->arg_count; ++a) {
                    const uint8_t reg = legacy_insn->decoded.operand_reg[a];
                    if (reg >= register_count || reg >= 64u) {
                        if (out_failure_detail)
                            *out_failure_detail = (uint16_t)(0x7240u | i);
                        valid = false;
                        break;
                    }
                    const uint64_t bit = UINT64_C(1) << reg;
                    boundary_save_mask |= bit;
                    if (legacy_insn->decoded.operand_width[a] == 64u) {
                        boundary_i64_mask |= bit;
                        boundary_save_i64_mask |= bit;
                    }
                }
            }
            if (!valid) break;

            for (uint16_t v = 0; v < ir->value_count && valid; ++v) {
                if (scratch->intervals[v].first <= pos &&
                    scratch->intervals[v].last > pos &&
                    ir->values[v].def_insn != i) {
                    const uint8_t reg = scratch->value_reg[v];
                    if (reg >= register_count || reg >= 64u) {
                        if (out_failure_detail)
                            *out_failure_detail = (uint16_t)(0x7200u | i);
                        valid = false;
                        break;
                    }
                    const uint64_t bit = UINT64_C(1) << reg;
                    boundary_save_mask |= bit;
                    boundary_reload_mask |= bit;
                    if (ir->values[v].flags & ESPB_JIT_IR_VALUE_WIDTH64) {
                        boundary_i64_mask |= bit;
                        boundary_save_i64_mask |= bit;
                        boundary_reload_i64_mask |= bit;
                    }
                }
            }
            /*
             * Helper opcodes update their destination through Value[] and
             * may not create a normal SSA interval for that side effect.
             * For live-through registers retained by the legacy barrier
             * liveness mask, recover the reaching width from the most recent
             * decoded definition in this block.
             *
             * Do this for helper-call barriers too: has_call_boundary also
             * covers these internal helpers, not only bytecode CALLs. A helper
             * can leave an unrelated I64 value live across it (for example,
             * DIVS.I64.IMM8 followed by REMS.I64.IMM8). If its high half is
             * omitted from reload_i64_mask, the next native operation consumes
             * a stale physical register even though Value[] is correct.
             *
             * Do not apply reaching-definition inference to bytecode CALL or
             * CALL_IMPORT: their post-call destination width is authoritative
             * in the decoded callee signature, and an older wider definition
             * must not widen a new, narrower return value.
             */
            const uint8_t boundary_opcode = legacy_insn->decoded.opcode;
            const bool signature_typed_call =
                boundary_opcode == 0x09u || boundary_opcode == 0x0Au;
            if (!signature_typed_call) {
                for (uint8_t reg = 0; reg < register_count && valid; ++reg) {
                    const uint64_t bit = UINT64_C(1) << reg;
                    if (!(boundary_reload_mask & bit) ||
                        (boundary_i64_mask & bit))
                        continue;
                    /*
                     * The current helper's explicit result width is
                     * authoritative too. Reaching-definition inference is
                     * only for values that pass through the barrier unchanged;
                     * otherwise an older I64 in the same bytecode register
                     * could incorrectly widen a new I32 helper result.
                     */
                    bool current_result = false;
                    for (uint8_t ri = 0;
                         ri < legacy_insn->decoded.result_count; ++ri) {
                        if (legacy_insn->decoded.result_reg[ri] == reg) {
                            current_result = true;
                            break;
                        }
                    }
                    if (current_result) continue;
                    bool found_definition = false;
                for (uint16_t j = i; j > bb->first_insn; ) {
                    --j;
                    const XtensaNoSpillInsn *prior = &legacy->insns[j];
                    const EspbJitIRDecodedInsn *prior_decoded = &prior->decoded;
                    for (uint8_t ri = 0; ri < prior_decoded->result_count; ++ri) {
                        if (prior_decoded->result_reg[ri] != reg) continue;
                        found_definition = true;
                        uint8_t prior_width = prior_decoded->result_width[ri];
                        if (prior_width == 0u && prior_decoded->opcode == 0x13u)
                            prior_width = 64u;
                        else if (prior_width == 0u &&
                                 prior_decoded->opcode >= 0x10u &&
                                 prior_decoded->opcode <= 0x12u)
                            prior_width = 32u;
                        if (prior_width == 64u) {
                            boundary_i64_mask |= bit;
                            boundary_reload_i64_mask |= bit;
                            ESP_LOGI(TAG, "[SSA-BOUNDARY-WIDTH-FALLBACK] insn=%u reg=%u def=%u width=64",
                                     (unsigned)i, (unsigned)reg, (unsigned)j);
                        }
                        break;
                    }
                    if (found_definition) break;
                    }
                }
            }
            for (uint8_t oi = 0; oi < d->operand_count && valid; ++oi) {
                const uint8_t reg = d->operand_reg[oi];
                if (reg >= register_count || reg >= 64u) {
                    if (out_failure_detail)
                        *out_failure_detail = (uint16_t)(0x7220u | i);
                    valid = false;
                    break;
                }
                const uint64_t bit = UINT64_C(1) << reg;
                boundary_save_mask |= bit;
                if (d->operand_width[oi] == 64u) {
                    boundary_i64_mask |= bit;
                    boundary_save_i64_mask |= bit;
                }
            }
            for (uint8_t ri = 0; ri < d->result_count && valid; ++ri) {
                const uint8_t reg = d->result_reg[ri];
                if (reg >= register_count || reg >= 64u) {
                    if (out_failure_detail)
                        *out_failure_detail = (uint16_t)(0x7230u | i);
                    valid = false;
                    break;
                }
                const uint64_t bit = UINT64_C(1) << reg;
                boundary_reload_mask |= bit;
                if (d->result_width[ri] == 64u) {
                    boundary_i64_mask |= bit;
                    boundary_reload_i64_mask |= bit;
                }
            }
            /*
             * A distinct SSA generation can remain live in a physical register
             * while this instruction consumes/defines another generation of
             * the same bytecode vreg. The barrier map has only one slot per
             * vreg, so detect that overlap and route this instruction through
             * the exact operand/result Value[] bridge.
             */
            for (uint8_t oi = 0; oi < d->operand_count; ++oi) {
                const uint8_t reg = d->operand_reg[oi];
                const uint16_t explicit_value = in->operand[oi];
                if (explicit_value >= ir->value_count) continue;
                for (uint16_t v = 0; v < ir->value_count; ++v) {
                    if (v == explicit_value || scratch->value_reg[v] != reg ||
                        scratch->intervals[v].first >= pos ||
                        scratch->intervals[v].last <= pos)
                        continue;
                    if (scratch->intervals[v].width !=
                            scratch->intervals[explicit_value].width ||
                        scratch->physical_map[v] !=
                            scratch->physical_map[explicit_value] ||
                        scratch->physical_hi[v] !=
                            scratch->physical_hi[explicit_value] ||
                        scratch->spill_slots[v] !=
                            scratch->spill_slots[explicit_value])
                        instruction_location_bridge = true;
                }
            }
            for (uint8_t ri = 0; ri < d->result_count; ++ri) {
                const uint8_t reg = d->result_reg[ri];
                const uint16_t explicit_value = ri == 0u ? in->result :
                    ((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2)
                        ? in->result2 : ESPB_JIT_IR_NO_VALUE);
                if (explicit_value >= ir->value_count) continue;
                for (uint16_t v = 0; v < ir->value_count; ++v) {
                    if (v == explicit_value || scratch->value_reg[v] != reg ||
                        scratch->intervals[v].first >= pos ||
                        scratch->intervals[v].last <= pos)
                        continue;
                    if (scratch->intervals[v].width !=
                            scratch->intervals[explicit_value].width ||
                        scratch->physical_map[v] !=
                            scratch->physical_map[explicit_value] ||
                        scratch->physical_hi[v] !=
                            scratch->physical_hi[explicit_value] ||
                        scratch->spill_slots[v] !=
                            scratch->spill_slots[explicit_value])
                        instruction_location_bridge = true;
                }
            }
            /*
             * CALL helpers consume arguments from Value[] and publish their
             * result there. Force the exact boundary bridge even when the
             * operand/result SSA locations happen to match the bytecode map;
             * otherwise a CALL result can remain only in Value[] while the
             * following native instruction reads its assigned physical GPR.
             */
            if (has_call_boundary)
                instruction_location_bridge = true;
            if (instruction_location_bridge)
                map->ssa_insn_bridge[i] = 1u;
            /*
             * Exact operands/results are staged independently. Live-through
             * generations stay in call-preserved physical GPRs and must not
             * overwrite an explicit argument or result in the barrier's
             * single per-vreg Value[] slot.
             */
            /*
             * CALL's ABI arguments and result share Value[] vreg slots (the
             * return is written to v0). Keep the call's original save/reload
             * masks intact: clearing the explicit result bit can also erase
             * the same vreg's input argument before dispatch.
             */
            if (instruction_location_bridge && !has_call_boundary) {
                for (uint8_t oi = 0; oi < d->operand_count; ++oi) {
                    const uint64_t bit = UINT64_C(1) << d->operand_reg[oi];
                    boundary_save_mask &= ~bit;
                    boundary_reload_mask &= ~bit;
                    boundary_i64_mask &= ~bit;
                    boundary_save_i64_mask &= ~bit;
                    boundary_reload_i64_mask &= ~bit;
                }
                for (uint8_t ri = 0; ri < d->result_count; ++ri) {
                    const uint64_t bit = UINT64_C(1) << d->result_reg[ri];
                    boundary_save_mask &= ~bit;
                    boundary_reload_mask &= ~bit;
                    boundary_i64_mask &= ~bit;
                    boundary_save_i64_mask &= ~bit;
                    boundary_reload_i64_mask &= ~bit;
                }
            }
        }

        /*
         * A spill/alias bridge executes the compatibility opcode lowering,
         * whose fixed scratch GPRs are a8-a15. Preserve every unrelated SSA
         * value that remains live across this instruction in those registers;
         * staging only the explicit operands/results is not sufficient.
         */
        bool needs_ssa_spill_bridge = map->ssa_insn_bridge[i] != 0u;
        for (uint8_t oi = 0; oi < in->operand_count; ++oi) {
            const uint16_t value = in->operand[oi];
            if (value < ir->value_count &&
                scratch->spill_slots[value] != ESPB_XTENSA_SSA_NO_SPILL)
                needs_ssa_spill_bridge = true;
        }
        for (uint8_t ri = 0; ri < d->result_count; ++ri) {
            const uint16_t value = ri == 0u ? in->result :
                ((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2)
                    ? in->result2 : ESPB_JIT_IR_NO_VALUE);
            if (value < ir->value_count &&
                scratch->spill_slots[value] != ESPB_XTENSA_SSA_NO_SPILL)
                needs_ssa_spill_bridge = true;
        }
        if (needs_ssa_spill_bridge) {
            const uint16_t bridge_block = scratch->insn_to_block[i];
            if (bridge_block != ESPB_JIT_IR_NO_BLOCK &&
                bridge_block < ir->block_count) {
                const EspbJitIRBlock *bridge_bb = &ir->blocks[bridge_block];
                const uint32_t bridge_pos =
                    scratch->block_positions[bridge_block] + 1u +
                    (uint32_t)(i - bridge_bb->first_insn);
                uint64_t bridge_mask = 0u;
                uint64_t bridge_i64_mask = 0u;
                for (uint16_t v = 0; v < ir->value_count; ++v) {
                    if (scratch->intervals[v].first >= bridge_pos ||
                        scratch->intervals[v].last <= bridge_pos)
                        continue;
                    const uint8_t reg = scratch->value_reg[v];
                    if (reg >= register_count || reg >= 64u) continue;
                    bool explicit_result = false;
                    for (uint8_t ri = 0; ri < d->result_count; ++ri) {
                        if (d->result_reg[ri] == reg) {
                            explicit_result = true;
                            break;
                        }
                    }
                    if (explicit_result) continue;
                    bool conflicting_operand = false;
                    for (uint8_t oi = 0; oi < d->operand_count; ++oi) {
                        if (d->operand_reg[oi] == reg && in->operand[oi] != v) {
                            conflicting_operand = true;
                            break;
                        }
                    }
                    if (conflicting_operand) continue;
                    const uint8_t phys_lo = scratch->physical_map[v];
                    const uint8_t phys_hi = scratch->physical_hi[v];
                    const bool scratch_live =
                        (phys_lo >= 8u && phys_lo <= 15u) ||
                        (phys_hi >= 8u && phys_hi <= 15u);
                    if (!scratch_live) continue;
                    const uint64_t bit = UINT64_C(1) << reg;
                    bridge_mask |= bit;
                    if (scratch->intervals[v].width == 64u)
                        bridge_i64_mask |= bit;
                }
                uint64_t *barrier_masks = NULL;
                if (!xtensa_ssa_barrier_mask_ensure(map, (uint8_t)i,
                                                    &barrier_masks)) {
                    valid = false;
                } else {
                    barrier_masks[XTENSA_SSA_BARRIER_MASK_SAVE] |= bridge_mask;
                    barrier_masks[XTENSA_SSA_BARRIER_MASK_RELOAD] |= bridge_mask;
                    barrier_masks[XTENSA_SSA_BARRIER_MASK_I64] |= bridge_i64_mask;
                    barrier_masks[XTENSA_SSA_BARRIER_MASK_SAVE_I64] |= bridge_i64_mask;
                    barrier_masks[XTENSA_SSA_BARRIER_MASK_RELOAD_I64] |= bridge_i64_mask;
                }
            }
        }
        if (!valid) break;

        if (has_helper_boundary || has_call_boundary) {
            /*
             * Helper/call liveness and the spill-bridge scratch set are
             * independent obligations. Keep their union: replacing these
             * masks here drops unrelated SSA values resident in a8-a15 when
             * a spill bridge coincides with a helper boundary.
             */
            uint64_t *barrier_masks = NULL;
            if (!xtensa_ssa_barrier_mask_ensure(map, (uint8_t)i,
                                                &barrier_masks)) {
                valid = false;
            } else {
                barrier_masks[XTENSA_SSA_BARRIER_MASK_SAVE] |= boundary_save_mask;
                barrier_masks[XTENSA_SSA_BARRIER_MASK_RELOAD] |= boundary_reload_mask;
                barrier_masks[XTENSA_SSA_BARRIER_MASK_I64] |= boundary_i64_mask;
                barrier_masks[XTENSA_SSA_BARRIER_MASK_SAVE_I64] |= boundary_save_i64_mask;
                barrier_masks[XTENSA_SSA_BARRIER_MASK_RELOAD_I64] |= boundary_reload_i64_mask;
            }
        }

        const uint64_t boundary_mask =
            boundary_save_mask | boundary_reload_mask;
        for (uint8_t r = 0; r < register_count && valid; ++r) {
            const uint64_t bit = UINT64_C(1) << r;
            if (!(boundary_mask & bit)) continue;
            bool needs_hi = (boundary_i64_mask & bit) != 0u;
            /*
             * Re-resolve every boundary vreg from its exact reaching SSA
             * definition. lo_map/reg_spills are only the legacy one-location
             * compatibility view and can still name an older generation
             * after an instruction read one SSA value and defined another in
             * the same bytecode vreg. Skipping resolution when that stale
             * view happens to be resident silently saves the wrong value
             * across CALL/helper barriers.
             */
            {
                if (boundary_block == ESPB_JIT_IR_NO_BLOCK ||
                    boundary_block >= ir->block_count) {
                    if (out_failure_detail)
                        *out_failure_detail = (uint16_t)(0x7200u | i);
                    valid = false;
                    break;
                }
                uint16_t current_value = ESPB_JIT_IR_NO_VALUE;
                uint16_t best_block = ESPB_JIT_IR_NO_BLOCK;
                uint32_t best_order = 0u;
                bool ambiguous = false;
                const bool reload_only =
                    (boundary_reload_mask & bit) != 0u &&
                    (boundary_save_mask & bit) == 0u;
                /*
                 * For an explicit operand, the SSA IR already identifies the
                 * exact reaching definition. Prefer it over reconstructing a
                 * vreg-wide reaching value: mixed I32/I64 generations can
                 * coexist around a helper and the newest definition may not
                 * be the value consumed by this instruction.
                 */
                if (boundary_save_mask & bit) {
                    for (uint8_t oi = 0; oi < d->operand_count; ++oi) {
                        if (d->operand_reg[oi] != r) continue;
                        const uint16_t operand = in->operand[oi];
                        if (operand < ir->value_count) current_value = operand;
                        break;
                    }
                }
                if (current_value == ESPB_JIT_IR_NO_VALUE && reload_only) {
                    for (uint8_t ri = 0; ri < d->result_count; ++ri) {
                        if (d->result_reg[ri] != r) continue;
                        const uint16_t result = ri == 0u ? in->result :
                            ((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2)
                                ? in->result2 : ESPB_JIT_IR_NO_VALUE);
                        if (result < ir->value_count) current_value = result;
                        break;
                    }
                }
                if (current_value == ESPB_JIT_IR_NO_VALUE) {
                for (uint16_t v = 0; v < ir->value_count; ++v) {
                    if (scratch->value_reg[v] != r) continue;
                    const EspbJitIRValue *value = &ir->values[v];
                    const uint16_t def_block = value->def_block;
                    if (value->flags & ESPB_JIT_IR_VALUE_ARGUMENT) {
                        if (current_value == ESPB_JIT_IR_NO_VALUE) {
                            current_value = v;
                            best_block = ESPB_JIT_IR_NO_BLOCK;
                            best_order = 0u;
                        }
                        continue;
                    }
                    if (def_block >= ir->block_count ||
                        !xtensa_ssa_block_dominates(
                            def_block, boundary_block, scratch->idom,
                            ir->block_count))
                        continue;
                    /*
                     * A reload-only boundary register is produced by the
                     * instruction immediately before the helper returns.
                     * Its SSA definition therefore belongs to this same
                     * bytecode instruction and must be selected for the
                     * post-helper Value[] reload. Save/live-through registers
                     * still require the reaching value from before the
                     * instruction.
                     */
                    if (def_block == boundary_block &&
                        value->def_insn != ESPB_JIT_IR_NO_VALUE &&
                        (value->def_insn > i ||
                         (value->def_insn == i && !reload_only)))
                        continue;
                    const uint32_t order =
                        value->def_insn == ESPB_JIT_IR_NO_VALUE
                            ? 0u : (uint32_t)value->def_insn + 1u;
                    if (current_value == ESPB_JIT_IR_NO_VALUE ||
                        best_block == ESPB_JIT_IR_NO_BLOCK) {
                        current_value = v;
                        best_block = def_block;
                        best_order = order;
                    } else if (def_block == best_block) {
                        if (order > best_order) {
                            current_value = v;
                            best_order = order;
                        }
                    } else if (xtensa_ssa_block_dominates(
                                   best_block, def_block, scratch->idom,
                                   ir->block_count)) {
                        current_value = v;
                        best_block = def_block;
                        best_order = order;
                    } else if (!xtensa_ssa_block_dominates(
                                   def_block, best_block, scratch->idom,
                                   ir->block_count)) {
                        ambiguous = true;
                        break;
                    }
                }
                }
                if (current_value == ESPB_JIT_IR_NO_VALUE || ambiguous) {
                    ESP_LOGI(TAG, "[SSA-BOUNDARY-VALUE-REJECT] insn=%u reg=%u block=%u current=%u ambiguous=%u save=0x%016llx reload=0x%016llx",
                             (unsigned)i, (unsigned)r, (unsigned)boundary_block,
                             (unsigned)current_value, (unsigned)ambiguous,
                             (unsigned long long)boundary_save_mask,
                             (unsigned long long)boundary_reload_mask);
                    for (uint16_t cv = 0; cv < ir->value_count; ++cv) {
                        if (scratch->value_reg[cv] != r) continue;
                        const EspbJitIRValue *candidate = &ir->values[cv];
                        ESP_LOGI(TAG, "[SSA-BOUNDARY-CANDIDATE] insn=%u reg=%u value=%u def_block=%u def_insn=%u flags=0x%04x interval=%u..%u phys=%u/%u spill=%u",
                                 (unsigned)i, (unsigned)r, (unsigned)cv,
                                 (unsigned)candidate->def_block,
                                 (unsigned)candidate->def_insn,
                                 (unsigned)candidate->flags,
                                 (unsigned)scratch->intervals[cv].first,
                                 (unsigned)scratch->intervals[cv].last,
                                 (unsigned)scratch->physical_map[cv],
                                 (unsigned)scratch->physical_hi[cv],
                                 (unsigned)scratch->spill_slots[cv]);
                    }
                    if (out_failure_detail)
                        *out_failure_detail = (uint16_t)(0x7210u | i);
                    valid = false;
                    break;
                }
                needs_hi = scratch->intervals[current_value].width == 64u;
                const uint8_t lo = scratch->physical_map[current_value];
                const uint8_t hi = scratch->physical_hi[current_value];
                const uint16_t spill = scratch->spill_slots[current_value];
                if (lo == ESPB_XTENSA_SSA_NO_PHYS) {
                    if (spill == ESPB_XTENSA_SSA_NO_SPILL) {
                        ESP_LOGI(TAG, "[SSA-BOUNDARY-SPILL-REJECT] insn=%u reg=%u value=%u spill=%u",
                                 (unsigned)i, (unsigned)r, (unsigned)current_value,
                                 (unsigned)spill);
                        if (out_failure_detail)
                            *out_failure_detail = (uint16_t)(0x7210u | i);
                        valid = false;
                        break;
                    }
                    /* Exact reaching value is spilled; ignore an older vreg view. */
                    reg_spills[r] = spill;
                    lo_map[r] = ESPB_XTENSA_SSA_NO_PHYS;
                    hi_map[r] = ESPB_XTENSA_SSA_NO_PHYS;
                    continue;
                }
                if (needs_hi && hi == ESPB_XTENSA_SSA_NO_PHYS) {
                    ESP_LOGI(TAG, "[SSA-BOUNDARY-LOCATION-REJECT] insn=%u reg=%u value=%u need_hi=%u phys=%u/%u spill=%u",
                             (unsigned)i, (unsigned)r, (unsigned)current_value,
                             (unsigned)needs_hi, (unsigned)lo, (unsigned)hi,
                             (unsigned)spill);
                    if (out_failure_detail)
                        *out_failure_detail = (uint16_t)(0x7210u | i);
                    valid = false;
                    break;
                }
                /* Publish this instruction's exact reaching SSA location. */
                reg_spills[r] = ESPB_XTENSA_SSA_NO_SPILL;
                lo_map[r] = lo;
                hi_map[r] = hi;
            }
        }

        /*
         * Cross-check the decoded SSA operands/results against the legacy
         * backend's complete read/write masks. Any implicit register use not
         * represented by the SSA record rejects this optional fast path.
         */
        const XtensaNoSpillInsn *legacy_check_insn = &legacy->insns[i];
        uint64_t decoded_i64_mask = 0u;
        for (uint8_t oi = 0; oi < d->operand_count; ++oi) {
            /*
             * MOV.I8/I16/I32 copies a narrow Value. The legacy high-word
             * read mask can include its upper bookkeeping word, not a
             * numeric I64 operand, so do not force a native pair here.
             */
            if (d->opcode >= 0x10u && d->opcode <= 0x12u) continue;
            if (d->operand_width[oi] == 64u)
                decoded_i64_mask |= UINT64_C(1) << d->operand_reg[oi];
        }
        for (uint8_t ri = 0; ri < d->result_count; ++ri) {
            if (d->result_width[ri] == 64u)
                decoded_i64_mask |= UINT64_C(1) << d->result_reg[ri];
        }
        for (uint8_t r = 0; r < register_count && valid; ++r) {
            if (r >= 8u) continue; /* Legacy implicit masks cover vregs 0..7 only. */
            bool explicit_ssa_reg = false;
            for (uint8_t oi = 0; oi < d->operand_count; ++oi)
                if (d->operand_reg[oi] == r) explicit_ssa_reg = true;
            for (uint8_t ri = 0; ri < d->result_count; ++ri)
                if (d->result_reg[ri] == r) explicit_ssa_reg = true;
            /* Explicit SSA locations/spills are authoritative. The legacy
             * masks below are checked only for implicit vreg accesses. */
            if (explicit_ssa_reg) continue;
            const uint8_t bit = (uint8_t)(1u << r);
            if (((legacy_check_insn->read_lo | legacy_check_insn->write_lo) & bit) &&
                lo_map[r] == ESPB_XTENSA_SSA_NO_PHYS &&
                reg_spills[r] == ESPB_XTENSA_SSA_NO_SPILL) {
                ESP_LOGI(TAG, "[SSA-IMPLICIT-LOCATION-REJECT] insn=%u offset=%u reg=%u opcode=0x%02x read_lo=0x%02x read_hi=0x%02x write_lo=0x%02x write_hi=0x%02x operands=%u results=%u",
                         (unsigned)i, (unsigned)legacy_check_insn->offset,
                         (unsigned)r, (unsigned)d->opcode,
                         (unsigned)legacy_check_insn->read_lo,
                         (unsigned)legacy_check_insn->read_hi,
                         (unsigned)legacy_check_insn->write_lo,
                         (unsigned)legacy_check_insn->write_hi,
                         (unsigned)d->operand_count, (unsigned)d->result_count);
                for (uint8_t oi = 0; oi < d->operand_count; ++oi)
                    ESP_LOGI(TAG, "[SSA-IMPLICIT-LOCATION-OPERAND] op=%u reg=%u width=%u value=%u",
                             (unsigned)oi, (unsigned)d->operand_reg[oi],
                             (unsigned)d->operand_width[oi],
                             (unsigned)in->operand[oi]);
                for (uint8_t ri = 0; ri < d->result_count; ++ri)
                    ESP_LOGI(TAG, "[SSA-IMPLICIT-LOCATION-RESULT] def=%u reg=%u width=%u",
                             (unsigned)ri, (unsigned)d->result_reg[ri],
                             (unsigned)d->result_width[ri]);
                if (out_failure_detail)
                    *out_failure_detail = (uint16_t)(0x7100u | (i & 0xFFu));
                valid = false;
            }
            /*
             * Legacy high-word masks also describe Value[] bookkeeping for
             * 32-bit values. Require a native high GPR only when the decoded
             * SSA semantics say this instruction really consumes or defines
             * a 64-bit value; otherwise the mask is not a numeric pair use.
             */
            if (((legacy_check_insn->read_hi | legacy_check_insn->write_hi) & bit) &&
                (decoded_i64_mask & (UINT64_C(1) << r)) &&
                hi_map[r] == ESPB_XTENSA_SSA_NO_PHYS &&
                reg_spills[r] == ESPB_XTENSA_SSA_NO_SPILL) {
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x7000u | i);
                valid = false;
            }
            if (legacy_check_insn->write_lo & bit) {
                bool has_result = false;
                for (uint8_t def = 0; def < d->result_count; ++def)
                    if (d->result_reg[def] == r) has_result = true;
                if (!has_result) {
                    if (out_failure_detail)
                        *out_failure_detail = (uint16_t)(0x7300u | i);
                    valid = false;
                }
            }
        }
        if (valid) map->ssa_insn_offsets[i] = legacy->insns[i].offset;
    }

    if (!valid) {
        if (out_failure_detail && *out_failure_detail == 0u)
            *out_failure_detail = 0x7FFFu;
        heap_caps_free(insn_maps);
        heap_caps_free(insn_spills);
        return false;
    }

    uint16_t used_mask = 0u;
    for (uint16_t v = 0; v < ir->value_count; ++v) {
        const uint8_t lo = scratch->physical_map[v];
        const uint8_t hi = scratch->physical_hi[v];
        if (lo == ESPB_XTENSA_SSA_NO_PHYS) {
            if (scratch->spill_slots[v] == ESPB_XTENSA_SSA_NO_SPILL) {
                bool has_use = false;
                for (uint16_t ii = 0; ii < ir->insn_count && !has_use; ++ii) {
                    for (uint8_t op = 0; op < ir->insns[ii].operand_count; ++op)
                        if (ir->insns[ii].operand[op] == v) { has_use = true; break; }
                }
                for (uint16_t pi = 0; pi < ir->phi_input_count && !has_use; ++pi)
                    if (ir->phi_inputs[pi].value == v) has_use = true;
                if ((ir->values[v].flags & ESPB_JIT_IR_VALUE_ARGUMENT) && !has_use)
                    continue; /* Synthetic, unused entry definition. */
                if (out_failure_detail) *out_failure_detail = (uint16_t)(0x8000u | v);
                heap_caps_free(insn_maps);
                heap_caps_free(insn_spills);
                return false;
            }
            continue;
        }
        used_mask |= (uint16_t)(1u << lo);
        if (hi != ESPB_XTENSA_SSA_NO_PHYS)
            used_mask |= (uint16_t)(1u << hi);
    }
    memcpy(map->phys_lo, entry_lo, sizeof(map->phys_lo));
    memcpy(map->phys_hi, entry_hi, sizeof(map->phys_hi));
    map->used_phys_mask = used_mask;
    map->phys_count = 0u;
    for (uint8_t p = 3u; p <= 15u; ++p)
        if (used_mask & (uint16_t)(1u << p)) ++map->phys_count;
    map->ssa_insn_phys_maps = insn_maps;
    map->ssa_insn_spill_slots = insn_spills;
    map->ssa_spill_count = spill_count;
    /* Layout: fixed ABI/context slots [0..63], SSA spills [64..64+spill_count*8),
       CALL_IMPORT vararg scratch (32 bytes), then the CALL8 32-byte window-save area. */
    map->ssa_frame_size = (uint16_t)((64u + (uint32_t)spill_count * 8u + 32u + 32u + 15u) & ~15u);
    map->ssa_insn_count = (uint16_t)instruction_count;
    map->ssa_register_count = register_count;
    return true;
}

/*
 * Incremental production bridge: SSA values drive the Xtensa physical map
 * when every version of a bytecode register can be coalesced to one GPR pair.
 * PHI nodes are accepted only when the allocator coalesces the PHI result and
 * every incoming version to the same GPR pair, so no edge copy is required.
 * Mixed-width PHIs require a proven high-word clear on every narrow definition.
 * Functions needing spills or edge copies still use the legacy fallback.
 */
static bool xtensa_try_ssa_allocate_map(
    uint32_t func_idx, const XtensaNoSpillScratch *legacy,
    uint16_t instruction_count, uint8_t max_reg,
    XtensaNoSpillMap *legacy_map)
{
    if (!legacy || !legacy_map) return false;
    /*
     * Mixed local CALL/helper functions are admitted below only when the
     * per-instruction allocator can prove the straight-line boundary map.
     * Imports remain excluded because their ABI differs.
     */
    if (instruction_count == 0u || instruction_count > 256u || max_reg > 63u) {
        ESP_LOGI(TAG, "[SSA-REJECT] Xtensa size gate insns=%u max_reg=%u calls=%u barriers=%u",
                 (unsigned)instruction_count, (unsigned)max_reg,
                 (unsigned)legacy_map->call_count, (unsigned)legacy_map->barrier_count);
        return false;
    }
    const uint8_t register_count = (uint8_t)(max_reg + 1u);
    const size_t out_value_count = (size_t)(instruction_count > 64u ? instruction_count : 64u) * register_count;
    XtensaSsaAnalysisScratch *scratch =
        (XtensaSsaAnalysisScratch *)heap_caps_calloc(
            1u, sizeof(*scratch) + out_value_count * sizeof(uint16_t),
            MALLOC_CAP_8BIT);
    if (!scratch) return false;
    scratch->out_values = (uint16_t *)((uint8_t *)scratch + sizeof(*scratch));
    for (uint8_t r = 0; r < register_count; ++r) {
        scratch->register_types[r] = 1u;
        scratch->register_widths[r] = 32u;
    }
    /*
     * Infer logical register width from decoded operand/result semantics.
     * read_hi/write_hi are backend masks used for emission and are not a
     * complete type description for every opcode (notably mixed-width forms).
     */
    for (uint16_t i = 0; i < instruction_count; ++i) {
        const EspbJitIRDecodedInsn *d = &legacy->insns[i].decoded;
        for (uint8_t op = 0; op < d->operand_count && op < 3u; ++op) {
            const uint8_t reg = d->operand_reg[op];
            /*
             * END/return bytecodes expose the ABI's two return words through
             * v0 even when the actual bytecode result is I32. This is only a
             * boundary observation; it must not widen the logical SSA value.
             * The shared width validator already permits this exact case.
             */
            const bool abi_i32_return_observation =
                (reg == 0u && d->operand_width[op] == 64u &&
                 (d->opcode == 0x0Fu || d->opcode == 0x02u ||
                  d->opcode == 0x03u));
            if (reg < register_count && d->operand_width[op] == 64u &&
                !abi_i32_return_observation)
                scratch->register_widths[reg] = 64u;
        }
        for (uint8_t def = 0; def < d->result_count && def < 2u; ++def) {
            const uint8_t reg = d->result_reg[def];
            if (reg < register_count && d->result_width[def] == 64u)
                scratch->register_widths[reg] = 64u;
        }
    }

    scratch->ws = (EspbJitIRBuildWorkspace){
        .blocks = scratch->blocks, .block_capacity = 64u,
        .instruction_capacity = 256u,
        .reachable_insns_byte_capacity = 32u, .leaders_byte_capacity = 32u,
        .queue_capacity = 256u,
        .register_capacity = 64u, .out_value_capacity = (uint32_t)out_value_count,
        .frontier_offset_capacity = 65u,
        .frontier_edge_capacity = 256u,
        .frontier_cursor_capacity = 64u,
        .frontier_mark_capacity = 64u,
        .reachable_insns = scratch->reachable_insns,
        .leaders = scratch->leaders, .phi_queued = scratch->phi_queued,
        .processed = scratch->processed, .queue = scratch->queue,
        .insn_to_block = scratch->insn_to_block,
        .rpo_index = scratch->rpo_index, .idom = scratch->idom,
        .def_mask = scratch->def_mask, .phi_mask = scratch->phi_mask,
        .phi_worklist = scratch->phi_worklist, .phi_regs = scratch->phi_regs,
        .current = scratch->current, .out_values = scratch->out_values,
        .frontier_offsets = scratch->frontier_offsets,
        .frontier_cursor = scratch->frontier_cursor,
        .frontier_blocks = scratch->frontier_blocks,
        .frontier_marks = scratch->frontier_marks,
        .use_masks = scratch->use_masks, .live_in_masks = scratch->live_in_masks,
        .insns = scratch->ir_insns, .semantics = scratch->semantics,
        .phis = scratch->phis, .phi_capacity = 256u,
        .phi_inputs = scratch->phi_inputs, .phi_input_capacity = 512u,
        .values = scratch->values, .value_capacity = 256u
    };

    uint16_t block_count = 0u, value_count = 0u;
    EspbJitIR ir;
    memset(&ir, 0, sizeof(ir));
    for (uint16_t i = 0; i < instruction_count; ++i) {
        const EspbJitIRDecodedInsn *d = &legacy->insns[i].decoded;
        if (d->operand_count > 3u || d->result_count > 2u) {
            ESP_LOGI(TAG, "[SSA-IR-INPUT] Xtensa insn=%u opcode=%u operands=%u results=%u",
                     (unsigned)i, (unsigned)d->opcode,
                     (unsigned)d->operand_count, (unsigned)d->result_count);
        } else {
            for (uint8_t op = 0; op < d->operand_count; ++op)
                if (d->operand_reg[op] >= register_count ||
                    (d->operand_width[op] != 32u && d->operand_width[op] != 64u))
                    ESP_LOGI(TAG, "[SSA-IR-INPUT] Xtensa insn=%u opcode=%u operand=%u reg=%u width=%u regs=%u",
                             (unsigned)i, (unsigned)d->opcode, (unsigned)op,
                             (unsigned)d->operand_reg[op],
                             (unsigned)d->operand_width[op], (unsigned)register_count);
            for (uint8_t def = 0; def < d->result_count; ++def) {
                if (d->result_reg[def] >= register_count ||
                    (d->result_width[def] != 32u && d->result_width[def] != 64u))
                    ESP_LOGI(TAG, "[SSA-IR-INPUT] Xtensa insn=%u opcode=%u result=%u reg=%u width=%u regs=%u",
                             (unsigned)i, (unsigned)d->opcode, (unsigned)def,
                             (unsigned)d->result_reg[def],
                             (unsigned)d->result_width[def], (unsigned)register_count);
                if (def != 0u && d->result_reg[def] == d->result_reg[0])
                    ESP_LOGI(TAG, "[SSA-IR-INPUT] Xtensa duplicate-result insn=%u opcode=%u reg=%u results=%u",
                             (unsigned)i, (unsigned)d->opcode,
                             (unsigned)d->result_reg[0], (unsigned)d->result_count);
            }
        }
    }
    uint64_t argument_mask =
        (uint64_t)legacy_map->livein_lo | (uint64_t)legacy_map->livein_hi;
    bool ready = false;
    for (uint8_t attempt = 0; attempt <= register_count; ++attempt) {
        scratch->ws.failure_stage = 0u;
        scratch->ws.failure_detail = 0u;
        ready = espb_jit_ir_build_ssa_strided_ex(
            legacy->insns, sizeof(legacy->insns[0]),
            offsetof(XtensaNoSpillInsn, decoded), instruction_count,
            register_count, argument_mask,
            scratch->register_types, scratch->register_widths, true, &scratch->ws,
            &block_count, &value_count, &ir);
        if (ready) break;
        const uint16_t detail = scratch->ws.failure_detail;
        const bool missing_operand =
            (detail & 0xFF00u) == 0x0900u;
        const bool missing_phi_input = (detail & 0x8000u) != 0u;
        if (scratch->ws.failure_stage != 9u ||
            (!missing_operand && !missing_phi_input))
            break;
        const uint8_t missing_reg = (uint8_t)(detail & 0x3Fu);
        if (missing_reg >= register_count) break;
        const uint64_t bit = UINT64_C(1) << missing_reg;
        if (argument_mask & bit) break;
        argument_mask |= bit; /* High vreg is read before any local definition. */
    }
    if (ready) {
        legacy_map->ssa_block_count = block_count;
        legacy_map->ssa_phi_count = ir.phi_count;
    }
    if (!ready && scratch->ws.failure_stage == 2u &&
        (scratch->ws.failure_detail & 0xF000u) == 0x1000u) {
        const uint16_t bad_insn =
            (uint16_t)((scratch->ws.failure_detail >> 5) & 0x7Fu);
        const uint8_t bad_operand =
            (uint8_t)((scratch->ws.failure_detail >> 3) & 0x3u);
        const uint8_t bad_reg =
            (uint8_t)(scratch->ws.failure_detail & 0x7u);
        if (bad_insn < instruction_count && bad_operand < 3u) {
            const EspbJitIRDecodedInsn *bad = &legacy->insns[bad_insn].decoded;
            ESP_LOGI(TAG, "[SSA-WIDTH-REJECT] Xtensa insn=%u opcode=0x%02x operand=%u reg=%u operand_width=%u register_width=%u results=%u",
                     (unsigned)bad_insn, (unsigned)bad->opcode,
                     (unsigned)bad_operand, (unsigned)bad_reg,
                     (unsigned)bad->operand_width[bad_operand],
                     (unsigned)scratch->register_widths[bad_reg],
                     (unsigned)bad->result_count);
        }
    }
    if (!ready && scratch->ws.failure_stage == 2u &&
        (scratch->ws.failure_detail & 0xF000u) == 0x2000u) {
        const uint16_t bad_insn =
            (uint16_t)((scratch->ws.failure_detail >> 1) & 0x7Fu);
        const uint8_t bad_result =
            (uint8_t)(scratch->ws.failure_detail & 0x1u);
        if (bad_insn < instruction_count && bad_result < 2u) {
            const EspbJitIRDecodedInsn *bad = &legacy->insns[bad_insn].decoded;
            if (bad_result < bad->result_count) {
                const uint8_t reg = bad->result_reg[bad_result];
                ESP_LOGI(TAG, "[SSA-RESULT-WIDTH-REJECT] Xtensa insn=%u opcode=0x%02x result=%u reg=%u result_width=%u register_width=%u results=%u",
                         (unsigned)bad_insn, (unsigned)bad->opcode,
                         (unsigned)bad_result, (unsigned)reg,
                         (unsigned)bad->result_width[bad_result],
                         (unsigned)(reg < register_count ?
                             scratch->register_widths[reg] : 0u),
                         (unsigned)bad->result_count);
            }
        }
    }
    if (!ready) {
        ESP_LOGI(TAG, "[SSA-BUILD-REJECT] Xtensa func=%u insns=%u regs=%u ws_stage=%u ws_detail=0x%04x",
                 (unsigned)func_idx, (unsigned)instruction_count,
                 (unsigned)register_count, (unsigned)scratch->ws.failure_stage,
                 (unsigned)scratch->ws.failure_detail);
    }
    uint8_t reject_stage = ready ? 1u : 0u;
    uint32_t position_count = 0u;
    if (ready) {
        ready = espb_jit_ir_build_rpo_live_intervals(
            &ir, scratch->rpo_index, 64u, scratch->block_positions, 64u,
            scratch->intervals, 256u, &position_count);
        if (!ready) {
            ESP_LOGI(TAG, "[SSA-INTERVAL-FAIL] Xtensa blocks=%u values=%u",
                     (unsigned)block_count, (unsigned)value_count);
            for (uint16_t b = 0; b < block_count; ++b) {
                const EspbJitIRBlock *block = &scratch->blocks[b];
                ESP_LOGI(TAG, "[SSA-INTERVAL-BLOCK] b=%u rpo=%u first=%u count=%u phis=%u+%u",
                         (unsigned)b, (unsigned)scratch->rpo_index[b],
                         (unsigned)block->first_insn, (unsigned)block->insn_count,
                         (unsigned)block->first_phi, (unsigned)block->phi_count);
            }
            for (uint16_t p = 0; p < ir.phi_count; ++p) {
                const EspbJitIRPhi *phi = &ir.phis[p];
                for (uint16_t k = 0; k < phi->input_count; ++k) {
                    const EspbJitIRPhiInput *input =
                        &ir.phi_inputs[phi->first_input + k];
                    const EspbJitIRValue *value = &ir.values[input->value];
                    ESP_LOGI(TAG, "[SSA-INTERVAL-PHI] p=%u pred=%u value=%u defb=%u defi=%u",
                             (unsigned)p, (unsigned)input->pred,
                             (unsigned)input->value, (unsigned)value->def_block,
                             (unsigned)value->def_insn);
                }
            }
        }
    }
    if (ready) reject_stage = 2u;
    if (ready) {
        for (uint16_t b = 0; b < block_count && ready; ++b) {
            const EspbJitIRBlock *block = &scratch->blocks[b];
            for (uint16_t n = 0; n < block->insn_count; ++n) {
                const uint16_t index = (uint16_t)(block->first_insn + n);
                const uint32_t pos =
                    (scratch->block_positions[b] + 1u + n) * 2u;
                const XtensaNoSpillInsn *in = &legacy->insns[index];
                const bool branch = in->decoded.branch_kind != 0u;
                for (uint16_t v = 0; v < value_count; ++v) {
                    if (scratch->intervals[v].first <= pos &&
                        scratch->intervals[v].last > pos &&
                        ir.values[v].def_insn != index) {
                        const uint8_t opcode = in->decoded.opcode;
                        if (opcode == 0x09u || opcode == 0x0Au || in->barrier)
                            scratch->crosses_call[v] = 1u;
                        if (branch) scratch->crosses_branch[v] = 1u;
                    }
                }
                /* The branch condition itself must not occupy a8: it is the
                   backend's branch-expansion scratch even when it dies here. */
                if (branch) {
                    for (uint8_t op = 0; op < ir.insns[index].operand_count; ++op) {
                        const uint16_t value = ir.insns[index].operand[op];
                        if (value >= value_count) { ready = false; break; }
                        scratch->crosses_branch[value] = 1u;
                    }
                }
                if (!ready) break;
            }
        }
    }

    uint8_t pool[13], pool_count = 0u;
    uint32_t call_preserved = 0u, branch_scratch = 0u;
    uint16_t spill_count = 0u;
    uint32_t used_preserved = 0u;
    if (ready) ready = espb_xtensa_ssa_build_pool(
        (legacy_map->call_count != 0u || legacy_map->barrier_count != 0u),
        true, legacy_map->reserve_a8 != 0u, true,
        pool, 13u, &pool_count, &call_preserved, &branch_scratch);
    (void)position_count;
    (void)used_preserved;

    /*
     * The current Xtensa emitter indexes its physical map by bytecode register.
     * Coalescing all SSA versions of that register to the same pair is the
     * correctness condition that lets this map become a true SSA allocation
     * without inserting PHI edge moves into machine code.
     */

    if (ready && (64u + (uint32_t)spill_count * 8u) > 1008u)
        ready = false;
    memset(scratch->value_reg, 0xFF, sizeof(scratch->value_reg));
    uint16_t arg_value = 0u;
    if (ready) {
        for (uint8_t r = 0; r < register_count; ++r) {
            if (!(argument_mask & (UINT64_C(1) << r))) continue;
            while (arg_value < value_count &&
                   !(ir.values[arg_value].flags & ESPB_JIT_IR_VALUE_ARGUMENT))
                ++arg_value;
            if (arg_value >= value_count) { ready = false; break; }
            scratch->value_reg[arg_value++] = r;
        }
    }
    if (ready) {
        for (uint16_t i = 0; i < instruction_count; ++i) {
            if (scratch->insn_to_block[i] == ESPB_JIT_IR_NO_BLOCK) continue;
            const EspbJitIRDecodedInsn *decoded = &legacy->insns[i].decoded;
            const uint8_t defs = decoded->result_count;
            if (defs > 2u) { ready = false; break; }
            for (uint8_t d = 0; d < defs; ++d) {
                const uint16_t value = d == 0u ? ir.insns[i].result :
                    ((ir.insns[i].flags & ESPB_JIT_IR_INSN_HAS_RESULT2) ?
                        ir.insns[i].result2 : ESPB_JIT_IR_NO_VALUE);
                const uint8_t reg = decoded->result_reg[d];
                if (value >= value_count || reg >= register_count ||
                    scratch->value_reg[value] != 0xFFu) {
                    ready = false;
                    break;
                }
                scratch->value_reg[value] = reg;
            }
            if (!ready) break;
        }
    }
    if (ready) {
        for (uint16_t p = 0; p < ir.phi_count; ++p) {
            const uint16_t value = ir.phis[p].result;
            const uint16_t reg = scratch->phi_regs[p];
            if (value >= value_count || reg >= register_count ||
                scratch->value_reg[value] != 0xFFu) {
                ready = false;
                break;
            }
            scratch->value_reg[value] = (uint8_t)reg;
        }
    }
    if (ready) {
        for (uint16_t p = 0; p < ir.phi_count; ++p) {
            const EspbJitIRPhi *phi = &ir.phis[p];
            if (phi->result >= value_count ||
                !(ir.values[phi->result].flags & ESPB_JIT_IR_VALUE_WIDTH64))
                continue;
            const uint8_t reg = scratch->value_reg[phi->result];
            if (reg >= register_count) { ready = false; break; }
            for (uint16_t k = 0; k < phi->input_count; ++k) {
                const uint16_t input = ir.phi_inputs[phi->first_input + k].value;
                if (input >= value_count) { ready = false; break; }
                if (ir.values[input].flags & ESPB_JIT_IR_VALUE_WIDTH64) continue;
                if (ir.values[input].flags & ESPB_JIT_IR_VALUE_ARGUMENT) continue;
                if (reg >= 8u) {
                    ESP_LOGI(TAG, "[SSA-PHI-REJECT] Xtensa func=%u phi=%u reg=%u reason=i32_input_requires_low_vreg",
                             (unsigned)func_idx, (unsigned)p, (unsigned)reg);
                    ready = false;
                    break;
                }
                /*
                 * An I32 predecessor entering an I64 PHI must contribute a
                 * zero-extended pair. Force the bytecode register's high half
                 * to be allocated and cleared after every I32 definition;
                 * relying on an unrelated pre-existing high_clear analysis
                 * incorrectly rejected otherwise valid mixed-width PHIs.
                 */
                legacy_map->high_clear_mask |= (uint8_t)(1u << reg);
            }
            if (!ready) break;
        }
    }
    if (ready) reject_stage = 3u;

    /*
     * Per-value SSA maps may cross only a bounded set of audited barriers in
     * one straight-line block: literal materialization, scalar memory/ALLOCA,
     * alias-safe CMP.EQ.I32, and SELECT.PTR. The IR marks helper operations as
     * call-clobber points so live values are spilled/reloaded around them.
     * The per-value bridge now carries 64-bit vreg masks and uses the current
     * instruction's SSA spill/physical map. Keep admission to one block, no
     * local CALLs, and at most 32 audited barriers until CFG/call joins are proven.
     */
    if (ready) {
        /*
         * Pair-valued CALL results are admitted by the same per-instruction
         * SSA map as other 64-bit definitions. The decoded signature width is
         * carried through result_map[lo/hi], the pair allocator, and the
         * boundary reload masks; do not route these functions to Value[] just
         * because the result is 64-bit.
         */
        uint16_t per_value_failure = 0u;
        /*
         * Local and imported scalar CALLs share the per-instruction Value[]
         * boundary bridge. The bytecode analyzer validates each signature
         * (at most three scalar arguments and one scalar result) and records
         * exact I32/I64 widths. The bridge metadata is bounded to 256
         * instruction entries; call sites have their own bounded table.
         */
        const bool per_value_barriers_supported =
            legacy_map->barrier_count <= 192u;
        if (!per_value_barriers_supported) per_value_failure = 0xB001u;
        if (per_value_barriers_supported &&
            xtensa_try_ssa_allocate_per_insn_map(
                func_idx, legacy, instruction_count, register_count, &ir,
                scratch, legacy_map, &per_value_failure)) {
            /*
             * The old hardware LOOP rewrite is tied to bytecode-vreg entry
             * mappings and skips several bytecodes. Per-instruction SSA maps
             * deliberately change locations at every instruction, so keep
             * the CFG's ordinary BR/BR_IF and counter operations on this path.
             */
            if (legacy_map->loop.enabled) {
                ESP_LOGI(TAG, "[SSA-NATIVE] disable legacy hardware-loop rewrite for per-value map func=%u",
                         (unsigned)func_idx);
                legacy_map->loop.enabled = 0u;
            }
            ESP_LOGI(TAG, "[SSA-NATIVE] Xtensa SSA per-value map selected func=%u insns=%u blocks=%u values=%u phis=%u calls=%u barriers=%u spills=%u phys=%u",
                     (unsigned)func_idx, (unsigned)instruction_count,
                     (unsigned)block_count, (unsigned)value_count,
                     (unsigned)ir.phi_count, (unsigned)legacy_map->call_count,
                     (unsigned)legacy_map->barrier_count,
                     (unsigned)legacy_map->ssa_spill_count,
                     (unsigned)legacy_map->phys_count);
            heap_caps_free(scratch);
            return true;
        }
        ESP_LOGI(TAG, "[SSA-PER-VALUE-REJECT] Xtensa func=%u detail=0x%04x insns=%u blocks=%u values=%u phis=%u calls=%u barriers=%u",
                 (unsigned)func_idx, (unsigned)per_value_failure,
                 (unsigned)instruction_count, (unsigned)block_count,
                 (unsigned)value_count, (unsigned)ir.phi_count,
                 (unsigned)legacy_map->call_count,
                 (unsigned)legacy_map->barrier_count);
        /*
         * Most per-instruction allocator failures encode the bytecode
         * instruction in the low six bits. Print the decoded operation and
         * its SSA result/operand metadata at the common rejection boundary.
         * This also covers failures originating in nested map validation,
         * where the local diagnostic may not have enough context.
         */
        if ((per_value_failure & 0xFF00u) >= 0x6200u &&
            (per_value_failure & 0xFF00u) <= 0x7200u) {
            const uint16_t failure_class = (uint16_t)(per_value_failure & 0xFF00u);
            const uint16_t failed_insn =
                (failure_class == 0x7100u || failure_class == 0x7200u ||
                 failure_class == 0x7300u)
                    ? (uint16_t)(per_value_failure & 0x00FFu)
                    : (uint16_t)(per_value_failure & 0x003Fu);
            if (failed_insn < instruction_count) {
                const XtensaNoSpillInsn *failed = &legacy->insns[failed_insn];
                const EspbJitIRInsn *failed_ir = &ir.insns[failed_insn];
                ESP_LOGI(TAG, "[SSA-REJECT-INSN] func=%u detail=0x%04x insn=%u offset=%u opcode=0x%02x results=%u r0=%u w0=%u v0=%u r1=%u w1=%u v1=%u operands=%u op0=%u op1=%u op2=%u",
                         (unsigned)func_idx, (unsigned)per_value_failure,
                         (unsigned)failed_insn, (unsigned)failed->offset,
                         (unsigned)failed->decoded.opcode,
                         (unsigned)failed->decoded.result_count,
                         (unsigned)(failed->decoded.result_count > 0u ? failed->decoded.result_reg[0] : 0xFFu),
                         (unsigned)(failed->decoded.result_count > 0u ? failed->decoded.result_width[0] : 0u),
                         (unsigned)failed_ir->result,
                         (unsigned)(failed->decoded.result_count > 1u ? failed->decoded.result_reg[1] : 0xFFu),
                         (unsigned)(failed->decoded.result_count > 1u ? failed->decoded.result_width[1] : 0u),
                         (unsigned)failed_ir->result2,
                         (unsigned)failed->decoded.operand_count,
                         (unsigned)(failed->decoded.operand_count > 0u ? failed->decoded.operand_reg[0] : 0xFFu),
                         (unsigned)(failed->decoded.operand_count > 1u ? failed->decoded.operand_reg[1] : 0xFFu),
                         (unsigned)(failed->decoded.operand_count > 2u ? failed->decoded.operand_reg[2] : 0xFFu));
            } else {
                ESP_LOGI(TAG, "[SSA-REJECT-INSN] func=%u detail=0x%04x decoded_index=%u out_of_range",
                         (unsigned)func_idx, (unsigned)per_value_failure,
                         (unsigned)failed_insn);
            }
        }
        if ((per_value_failure & 0xFF00u) == 0x1400u) {
            ESP_LOGI(TAG, "[SSA-NATIVE-REJECT] Xtensa loop CFG stays on compatibility allocator func=%u",
                     (unsigned)func_idx);
            heap_caps_free(scratch);
            return false;
        }
        /*
         * The family map still has no proven synchronization for helper
         * barriers. A single physical location per bytecode register is not
         * sufficient when the value can be clobbered/reloaded across a
         * barrier and different SSA versions reach the continuation.
         * Keep barrier-bearing functions on the compatibility allocator
         * until the native boundary bridge is implemented and tested.
         */
        if (legacy_map->barrier_count != 0u) {
            ESP_LOGI(TAG, "[SSA-NATIVE-REJECT] Xtensa barrier family map not yet safe func=%u barriers=%u; use compatibility allocator",
                     (unsigned)func_idx, (unsigned)legacy_map->barrier_count);
            heap_caps_free(scratch);
            return false;
        }
        if (max_reg > 7u) {
            ESP_LOGI(TAG, "[SSA-NATIVE-REJECT] skip 8-vreg family fallback func=%u max_reg=%u",
                     (unsigned)func_idx, (unsigned)max_reg);
            heap_caps_free(scratch);
            return false;
        }
        /* The family allocator below consumes coarse RPO intervals. */
        ready = espb_jit_ir_build_rpo_live_intervals(
            &ir, scratch->rpo_index, 64u, scratch->block_positions, 64u,
            scratch->intervals, 256u, &position_count);
        if (!ready) reject_stage = 4u;
    }

    /*
     * The current Xtensa emitter has one physical mapping per bytecode vreg.
     * Allocate each vreg's complete SSA-version family as one conservative
     * live interval. This deliberately sacrifices some reuse across disjoint
     * branches, but guarantees that PHI inputs/results need no edge copies.
     */
    uint8_t family_count = 0u;
    memset(scratch->reg_family, 0xFF, sizeof(scratch->reg_family));
    memset(scratch->family_phys_lo, ESPB_XTENSA_SSA_NO_PHYS,
           sizeof(scratch->family_phys_lo));
    memset(scratch->family_phys_hi, ESPB_XTENSA_SSA_NO_PHYS,
           sizeof(scratch->family_phys_hi));
    if (ready) {
        for (uint16_t v = 0; v < value_count; ++v) {
            const uint8_t reg = scratch->value_reg[v];
            if (reg >= register_count) { ready = false; break; }
            uint8_t family = scratch->reg_family[reg];
            if (family == 0xFFu) {
                if (family_count >= register_count) { ready = false; break; }
                family = family_count++;
                scratch->reg_family[reg] = family;
                scratch->family_intervals[family] = scratch->intervals[v];
                /*
                 * The bytecode-register map also has to represent ABI live-in
                 * high halves and explicit I32 high-word clears. They may not
                 * have a separate 64-bit SSA definition, but the emitter still
                 * needs a physical high register for the boundary operation.
                 */
                if ((legacy_map->livein_hi | legacy_map->high_clear_mask) &
                    (uint8_t)(1u << reg))
                    scratch->family_intervals[family].width = 64u;
                /*
                 * Mark a family when any SSA version crosses a call/helper
                 * barrier. Allocation prefers ABI-preserved GPRs for it, but
                 * may fall back to caller-clobbered registers because explicit
                 * Value[] synchronization remains in place at every boundary.
                 */
                scratch->family_crosses_call[family] = scratch->crosses_call[v];
                scratch->family_crosses_branch[family] = scratch->crosses_branch[v];
            } else {
                EspbJitIRLiveInterval *family_interval =
                    &scratch->family_intervals[family];
                if (scratch->intervals[v].first < family_interval->first)
                    family_interval->first = scratch->intervals[v].first;
                if (scratch->intervals[v].last > family_interval->last)
                    family_interval->last = scratch->intervals[v].last;
                if (scratch->intervals[v].width == 64u ||
                    ((legacy_map->livein_hi | legacy_map->high_clear_mask) &
                     (uint8_t)(1u << reg)))
                    family_interval->width = 64u;
                /* Any version crossing a helper barrier keeps the whole
                   bytecode-register family in ABI-preserved GPRs. */
                scratch->family_crosses_call[family] |= scratch->crosses_call[v];
                scratch->family_crosses_branch[family] |= scratch->crosses_branch[v];
            }
        }
    }
    if (ready) {
        for (uint16_t v = 0; v < value_count; ++v) {
            const uint8_t reg = scratch->value_reg[v];
            if (reg >= register_count) { ready = false; break; }
            const uint8_t family = scratch->reg_family[reg];
            if (family >= family_count) { ready = false; break; }
            scratch->value_family[v] = family;
        }
    }
    if (ready) ready = espb_xtensa_ssa_allocate_families(
        scratch->intervals, value_count, scratch->value_family,
        scratch->family_intervals, family_count,
        scratch->family_crosses_call, scratch->family_crosses_branch,
        pool, pool_count, call_preserved, branch_scratch,
        scratch->family_order, 8u,
        scratch->family_phys_lo, scratch->family_phys_hi, 8u,
        scratch->family_conflicts, 8u, &used_preserved);
    if (ready) {
        for (uint16_t v = 0; v < value_count; ++v) {
            const uint8_t family = scratch->value_family[v];
            scratch->physical_map[v] = scratch->family_phys_lo[family];
            scratch->physical_hi[v] = scratch->family_phys_hi[family];
            scratch->spill_slots[v] = ESPB_XTENSA_SSA_NO_SPILL;
        }
    }
    /* The family allocator validates all exact interval-interference edges. */
    if (ready) reject_stage = 5u;
    if (ready) ready = espb_xtensa_ssa_coalesce_register_versions(
        scratch->value_reg, scratch->physical_map, scratch->physical_hi,
        scratch->spill_slots, value_count, register_count,
        scratch->reg_phys_lo, scratch->reg_phys_hi, 8u);
    if (ready) reject_stage = 6u;
    if (ready) {
        for (uint8_t r = 0; r < register_count; ++r) {
            const uint8_t bit = (uint8_t)(1u << r);
            if ((legacy_map->livein_lo & bit) &&
                scratch->reg_phys_lo[r] == 0xFFu) {
                ESP_LOGI(TAG, "[SSA-ADMIT-REJECT] Xtensa func=%u reason=livein_lo reg=%u family=%u",
                         (unsigned)func_idx, (unsigned)r,
                         (unsigned)scratch->reg_family[r]);
                ready = false;
                break;
            }
            if ((legacy_map->livein_hi & bit) &&
                scratch->reg_phys_hi[r] == 0xFFu) {
                ESP_LOGI(TAG, "[SSA-ADMIT-REJECT] Xtensa func=%u reason=livein_hi reg=%u family=%u",
                         (unsigned)func_idx, (unsigned)r,
                         (unsigned)scratch->reg_family[r]);
                ready = false;
                break;
            }
            if ((legacy_map->high_clear_mask & bit) &&
                scratch->reg_phys_hi[r] == 0xFFu) {
                ESP_LOGI(TAG, "[SSA-ADMIT-REJECT] Xtensa func=%u reason=high_clear reg=%u family=%u",
                         (unsigned)func_idx, (unsigned)r,
                         (unsigned)scratch->reg_family[r]);
                ready = false;
                break;
            }
        }
    }
    if (ready) {
        bool livein_phys[16] = {false};
        uint16_t used_mask = 0u;
        uint8_t phys_count = 0u;
        for (uint8_t r = 0; r < register_count; ++r) {
            const uint8_t bit = (uint8_t)(1u << r);
            if (scratch->reg_phys_lo[r] != 0xFFu) {
                const uint8_t p = scratch->reg_phys_lo[r];
                used_mask |= (uint16_t)(1u << p);
                if ((legacy_map->livein_lo & bit) &&
                    (p < 3u || p > 15u || livein_phys[p])) {
                    ready = false;
                    break;
                }
                if (legacy_map->livein_lo & bit) livein_phys[p] = true;
            }
            if (scratch->reg_phys_hi[r] != 0xFFu) {
                const uint8_t p = scratch->reg_phys_hi[r];
                used_mask |= (uint16_t)(1u << p);
                if ((legacy_map->livein_hi & bit) &&
                    (p < 3u || p > 15u || livein_phys[p])) {
                    ready = false;
                    break;
                }
                if (legacy_map->livein_hi & bit) livein_phys[p] = true;
            }
        }
        if (ready) {
            for (uint8_t p = 3u; p <= 15u; ++p)
                if (used_mask & (uint16_t)(1u << p)) ++phys_count;
            memcpy(legacy_map->phys_lo, scratch->reg_phys_lo,
                   sizeof(legacy_map->phys_lo));
            memcpy(legacy_map->phys_hi, scratch->reg_phys_hi,
                   sizeof(legacy_map->phys_hi));
            legacy_map->used_phys_mask = used_mask;
            legacy_map->phys_count = phys_count;
            ESP_LOGI(TAG, "[SSA-NATIVE] Xtensa SSA map selected func=%u insns=%u blocks=%u values=%u phis=%u calls=%u barriers=%u spills=0 phys=%u preserved=0x%04x",
                     (unsigned)func_idx, (unsigned)instruction_count,
                     (unsigned)block_count, (unsigned)value_count,
                     (unsigned)ir.phi_count, (unsigned)legacy_map->call_count,
                     (unsigned)legacy_map->barrier_count, (unsigned)phys_count,
                     (unsigned)used_preserved);
        }
    }
    if (!ready) {
        ESP_LOGI(TAG, "[SSA-REJECT] Xtensa func=%u stage=%u ir_stage=%u ir_detail=0x%04x insns=%u blocks=%u values=%u phis=%u calls=%u barriers=%u spills=%u",
                 (unsigned)func_idx, (unsigned)reject_stage,
                 (unsigned)scratch->ws.failure_stage,
                 (unsigned)scratch->ws.failure_detail, (unsigned)instruction_count,
                 (unsigned)block_count, (unsigned)value_count,
                 (unsigned)ir.phi_count, (unsigned)legacy_map->call_count,
                 (unsigned)legacy_map->barrier_count, (unsigned)spill_count);
    }
    heap_caps_free(scratch);
    return ready;
}

/*
 * Conservative automatic Xtensa register allocation (NO_SPILL).
 * No leaf/NO_SPILL annotation is required: decoding the entire function below
 * proves that every instruction is inline-lowerable and helper-free; calls,
 * memory operations and unknown opcodes reject the path. Each Value half gets
 * its own interval; the allocator may reuse a GPR once the previous interval
 * has ended. This allows mixed I32/I64 functions to fit the eight local GPRs
 * a8-a15 without assuming that every virtual register is simultaneously live.
 */
static inline uint8_t xtensa_jit_signature_value_width(EspbValueType type)
{
    switch (type) {
        case ESPB_TYPE_I64:
        case ESPB_TYPE_U64:
        case ESPB_TYPE_F64:
            return 64u;
        case ESPB_TYPE_I8:
        case ESPB_TYPE_U8:
        case ESPB_TYPE_I16:
        case ESPB_TYPE_U16:
        case ESPB_TYPE_I32:
        case ESPB_TYPE_U32:
        case ESPB_TYPE_F32:
        case ESPB_TYPE_PTR:
        case ESPB_TYPE_BOOL:
        case ESPB_TYPE_INTERNAL_FUNC_IDX:
            return 32u;
        default:
            return 0u;
    }
}

/*
 * Opcodes whose inline lowering is proven to never emit a CALL8 and never
 * write a12-a15 outside the SSA allocation plan. A CALL8 callee may clobber
 * the whole caller a8-a15 window, and helper argument staging writes a10-a15,
 * so any other opcode keeps the conservative full callee-save set. Keep this
 * list in sync with the inline lowerings below.
 */
static inline bool xtensa_opcode_is_call8_free(uint8_t op)
{
    switch (op) {
        case 0x00: case 0x01:                        /* NOP */
        case 0x02: case 0x03: case 0x04:             /* BR / BR_IF / BR_TABLE */
        case 0x0F:                                   /* END */
        case 0x10: case 0x11: case 0x12: case 0x13:  /* MOV family */
        case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: /* LDC */
        case 0x20: case 0x21: case 0x22:             /* I32 add/sub/mul */
        case 0x28: case 0x29: case 0x2A:             /* I32 and/or/xor */
        case 0x2B: case 0x2C: case 0x2D: case 0x2E:  /* I32 shifts/not */
        case 0x38: case 0x39: case 0x3A:             /* I64 and/or/xor: only the
                                                        unconditional v_regs inline
                                                        lowering exists, it touches
                                                        a2/a6/a8-a11 at most (no
                                                        helper bridge is reachable) */
        case 0x3E:                                   /* NOT.I64: unconditional
                                                        inline lowering, a8-a10
                                                        only */
        case 0x40: case 0x41: case 0x42:             /* I32 imm add/sub/mul */
        case 0x47: case 0x48: case 0x49:             /* I32 imm shifts */
        case 0x4A: case 0x4B:                        /* I32 imm or/xor */
        case 0x58:                                   /* SHRU.I64.IMM8 (inline) */
        case 0x7A:                                   /* STORE.PTR (inline) */
        case 0x80: case 0x81: case 0x82: case 0x83:  /* LOAD.I8/I16 */
        case 0x88: case 0x89:                        /* LOAD.PTR / LOAD.BOOL */
        case 0x92: case 0x93: case 0x94: case 0x95:  /* TRUNC */
        case 0x97:                                   /* ZEXT.I8.I32: unconditional
                                                        inline lowering, a8/a9 only
                                                        (0x96 stays out: I16 type
                                                        tag keeps it a barrier) */
        case 0x98: case 0x99:                        /* ZEXT */
        case 0x9B: case 0x9C: case 0x9D:             /* ZEXT/SEXT */
        case 0x9E: case 0x9F: case 0xA0: case 0xA1:  /* SEXT */
        case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4:
        case 0xC5: case 0xC6: case 0xC7: case 0xC8: case 0xC9: /* CMP.I32 */
        case 0xCA: case 0xCB:                        /* CMP.EQ/NE.I64: SSA fastpath
                                                        plus an unconditional
                                                        v_regs inline EQ/NE path;
                                                        the helper bridge is only
                                                        reachable for 0xCC-0xD3 */
            return true;
        default:
            return false;
    }
}

static bool xtensa_try_build_nospill_map(const EspbInstance* instance,
                                         const EspbFunctionBody* body,
                                         XtensaNoSpillMap* out)
{
    if (!instance || !instance->module || !instance->module->function_bodies ||
        !body || !body->code || !out) return false;
    const uint32_t func_idx = (uint32_t)(body - instance->module->function_bodies);
    memset(out, 0, sizeof(*out));
    memset(out->phys_lo, 0xFF, sizeof(out->phys_lo));
    memset(out->phys_hi, 0xFF, sizeof(out->phys_hi));
    out->call8_free_lowering = 1u;

    const uint8_t max_reg = body->header.max_reg_used;
    out->reserve_a8 = (max_reg > 7u) ? 1u : 0u;
    const uint16_t num_regs = body->header.num_virtual_regs;
    const uint16_t code_size = body->code_size;

    /*
     * END returns v0, but the high half is part of the result only for
     * 64-bit function signatures. Treating every END as a full 64-bit read
     * incorrectly extended I32 callees' v0 live range and made CALL barriers
     * preserve/reload stale high halves into the caller's native register map.
     */
    uint8_t end_return_width = 64u; /* conservative fallback for absent metadata */
    if (instance->module->function_signature_indices &&
        instance->module->signatures &&
        func_idx < instance->module->num_functions) {
        const uint16_t end_sig_idx =
            instance->module->function_signature_indices[func_idx];
        if (end_sig_idx < instance->module->num_signatures) {
            const EspbFuncSignature *end_sig =
                &instance->module->signatures[end_sig_idx];
            if (end_sig->num_returns > 0u && end_sig->return_types) {
                const uint8_t signature_width =
                    xtensa_jit_signature_value_width(end_sig->return_types[0]);
                if (signature_width != 0u)
                    end_return_width = signature_width;
            }
        }
    }
    if (num_regs == 0 || max_reg >= num_regs ||
        code_size == 0 || code_size > 2048) {
        if (code_size > 300) JIT_LOGI(TAG, "[NO_SPILL-REJECT] header max=%u regs=%u bytes=%u",
                                      (unsigned)max_reg, (unsigned)num_regs, (unsigned)code_size);
        return false;
    }

    enum { MAX_INSNS = 256 };
#if ESPB_JIT_DEBUG
    const UBaseType_t stack_free_before_scratch =
        code_size > 300u ? uxTaskGetStackHighWaterMark(NULL) : 0u;
    if (code_size > 300u) {
        const bool heap_ok = heap_caps_check_integrity_all(true);
        ESP_LOGI(TAG, "[NO_SPILL_HEAP] phase=before_scratch func_code=%u heap_ok=%u stack_free=%u",
                 (unsigned)code_size, (unsigned)heap_ok, (unsigned)stack_free_before_scratch);
    }
#endif
    XtensaNoSpillScratch* scratch = heap_caps_calloc(1, sizeof(*scratch), MALLOC_CAP_8BIT);
    if (!scratch) {
        if (code_size > 300u) {
            JIT_LOGW(TAG, "[NO_SPILL_ALLOC] failed func_code=%u scratch_bytes=%u",
                     (unsigned)code_size, (unsigned)sizeof(XtensaNoSpillScratch));
        }
        return false;
    }
#define XNS_RETURN_FALSE() do { if (code_size > 300) JIT_LOGI(TAG, "[NO_SPILL-REJECT] analyzer_line=%u", (unsigned)__LINE__); heap_caps_free(scratch); return false; } while (0)
    XtensaNoSpillInsn* insns = scratch->insns;
    uint8_t* boundary = scratch->boundary;
    uint8_t* in_lo = scratch->in_lo;
    uint8_t* in_hi = scratch->in_hi;
    uint8_t* reachable = scratch->reachable;
    /* in_lo/in_hi are dead after definite-init/live-in extraction; reuse them
       as high_in/low_live_in to keep the per-compilation scratch bounded. */
    uint8_t* high_in = in_lo;
    uint8_t* low_live_in = in_hi;
    uint8_t* low_live_out = scratch->low_live_out;
    uint8_t* call_hi_live_out = scratch->call_hi_live_out;
    uint16_t count = 0;
    const uint8_t* pc = body->code;
    const uint8_t* end = pc + code_size;
    
#define XNS_VALID_REG(r) ((r) <= max_reg && (r) < num_regs)
#define XNS_BIT_TEST(bits, idx) (((bits)[(unsigned)(idx) >> 3] & (uint8_t)(1u << ((unsigned)(idx) & 7u))) != 0u)
#define XNS_BIT_SET(bits, idx) ((bits)[(unsigned)(idx) >> 3] |= (uint8_t)(1u << ((unsigned)(idx) & 7u)))

    bool saw_end = false;
    while (pc < end) {
        if (count >= MAX_INSNS) {
            if (code_size > 300) ESP_LOGI(TAG, "[NO_SPILL-REJECT] instruction count exceeds %u", (unsigned)MAX_INSNS);
            XNS_RETURN_FALSE();
        }
        XtensaNoSpillInsn* in = &insns[count++];
        memset(in, 0, sizeof(*in));
        in->offset = (uint16_t)(pc - body->code);
        in->decoded.target_index = -1;
        in->call_index = 0xFFu;
        in->barrier = 0;
        XNS_BIT_SET(boundary, in->offset);
        const uint8_t* instruction_start = pc;
        const uint8_t op = *pc++;
        in->decoded.opcode = op;
        uint8_t rd = 0, r1 = 0, r2 = 0;
        int16_t rel = 0;

        switch (op) {
            case 0x00: case 0x01: /* NOP */
                break;
            case 0x0F: /* END returns v0 using the function's declared width */
                in->decoded.operand_reg[0] = 0;
                in->decoded.operand_width[0] = end_return_width;
                in->decoded.operand_count = 1;
                in->read_lo |= 0x01;
                if (end_return_width == 64u)
                    in->read_hi |= 0x01;
                in->decoded.branch_kind = 3;
                saw_end = true;
                break;
            case 0x02: /* BR rel16 */
                if ((size_t)(end - pc) < 2) XNS_RETURN_FALSE();
                memcpy(&rel, pc, sizeof(rel)); pc += 2;
                in->decoded.branch_kind = 1;
                break;
            case 0x03: /* BR_IF cond, rel16 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0])) XNS_RETURN_FALSE();
                r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                /* Unmapped BR_IF operands use a2 as scratch; a8 remains allocatable. */
                memcpy(&rel, pc, sizeof(rel)); pc += 2;
                in->decoded.branch_kind = 2;
                break;
            case 0x18: { /* LDC.I32 */
                if ((size_t)(end - pc) < 5 || !XNS_VALID_REG(pc[0])) XNS_RETURN_FALSE();
                rd = *pc++;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                pc += 4;
                if (rd < 8) {
                    in->write_lo |= (uint8_t)(1u << rd);
                    in->i32_write |= (uint8_t)(1u << rd);
                } else {
                    in->barrier = 1; /* high-vreg compatibility remains boundary-backed */
                }
                break;
            }
            case 0x19: { /* LDC.I64 */
                if ((size_t)(end - pc) < 9 || !XNS_VALID_REG(pc[0])) XNS_RETURN_FALSE();
                rd = *pc++;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                pc += 8;
                if (rd >= 8) in->barrier = 1; /* high-vreg compatibility remains boundary-backed */
                if (rd < 8) {
                    in->write_lo |= (uint8_t)(1u << rd);
                    in->write_hi |= (uint8_t)(1u << rd);
                }
                break;
            }
            case 0x12: /* MOV.I32 / full Value copy */
            case 0x13: /* MOV.64 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++;
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_width[0] = 64u;
                in->decoded.operand_count = 1u;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                if (rd >= 8 || r1 >= 8) in->barrier = 1;
                break;
            case 0x20: /* ADD.I32 */
            case 0x21: /* SUB.I32 */
            case 0x22: /* MUL.I32 */
            case 0x2B: /* SHL.I32 */
            case 0x2C: /* SHRS.I32 */
            case 0x2D: /* SHRU.I32 */
            case 0x28: /* AND.I32 */
            case 0x29: /* OR.I32 */
            case 0x2A: /* XOR.I32 */
            case 0xC0: /* CMP.EQ.I32 */
            case 0xC1: /* CMP.NE.I32 */
            case 0xC2: /* CMP.LT.I32S */
            case 0xC3: /* CMP.GT.I32S */
            case 0xC4: /* CMP.LE.I32S */
            case 0xC5: /* CMP.GE.I32S */
            case 0xC6: /* CMP.LT.I32U */
            case 0xC7: /* CMP.GT.I32U */
            case 0xC8: /* CMP.LE.I32U */
            case 0xC9: /* CMP.GE.I32U */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2;
                /* The legacy read/write bitsets cover only vregs 0..7.
                   SSA needs explicit result metadata for every vreg, including
                   high-register destinations used by the native allocator. */
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                if (rd < 8) in->write_lo |= (uint8_t)(1u << rd);
                if (op >= 0xC0 && (rd >= 8 || r1 >= 8 || r2 >= 8)) in->barrier = 1;
                if (rd < 8 && op >= 0x2B && op <= 0x2D)
                    in->write_hi |= (uint8_t)(1u << rd);
                /*
                 * Aliasing comparisons still require a Value[] boundary in
                 * the general CFG path. The narrowly admitted one-block
                 * compare/select path handles them with the explicit
                 * alias-safe native lowering below.
                 */
                if ((op >= 0xC0 && op <= 0xC9) && (rd == r1 || rd == r2))
                    in->barrier = 1;
                if (rd < 8 && (op == 0x20 || op == 0x21 || op == 0x22 ||
                    op == 0x28 || op == 0x29 || op == 0x2A ||
                    (op >= 0xC0 && op <= 0xC9) || (op >= 0x2B && op <= 0x2D)))
                    in->i32_write |= (uint8_t)(1u << rd);
                if (rd < 8 && op >= 0xC0 && op <= 0xC9)
                    in->write_hi |= (uint8_t)(1u << rd); /* boolean high word = 0 */
                break;
            case 0x2E: /* NOT.I32 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++;
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_count = 1;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) {
                    in->write_lo |= (uint8_t)(1u << rd);
                    in->i32_write |= (uint8_t)(1u << rd);
                }
                if (rd >= 8 || r1 >= 8) in->barrier = 1;
                break;
            case 0x23: /* DIVS.I32 */
            case 0x24: /* REMS.I32 */
            case 0x26: /* DIVU.I32 */
            case 0x27: /* REMU.I32 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2]) || out->call_count >= 32) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2;
                /*
                 * These helper-backed opcodes still define a new I32 SSA
                 * value. Without explicit result metadata the allocator keeps
                 * the previous generation for rd, so the following native
                 * instruction reads a stale physical value instead of the
                 * helper result (notably signed division/remainder chains).
                 */
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                if (rd < 8) {
                    in->write_lo |= (uint8_t)(1u << rd);
                    in->write_hi |= (uint8_t)(1u << rd);
                    in->i32_write |= (uint8_t)(1u << rd);
                }
                /*
                 * Register the windowed helper call so the call-aware
                 * machinery covers it exactly like ADD.I64/SUB.I64: the
                 * barrier audit admits the map (is_call_site), the boundary
                 * analysis saves/reloads live values across the CALL8 window
                 * rotation, and the allocator applies the callee-saved pool.
                 * Without this the unaudited barrier rejected the whole map.
                 */
                in->call_index = out->call_count;
                out->calls[out->call_count++] = (XtensaNoSpillCallSite){
                    .offset = in->offset, .arg_count = 2, .has_result = 1
                };
                in->barrier = 1; /* helper call: round-trip live mapped values */
                break;
            case 0x30: /* ADD.I64 */
            case 0x31: /* SUB.I64 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 64u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 64u; in->decoded.operand_count = 2;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (r2 < 8) { in->read_lo |= (uint8_t)(1u << r2); in->read_hi |= (uint8_t)(1u << r2); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                /*
                 * ADD.I64 uses the inline ADD.N carry sequence only when all
                 * assigned halves are in a8-a15. If allocation chooses a3-a7,
                 * the emitter uses the Value[] helper bridge; mark the opcode
                 * as a barrier so exact SSA operands/live-through values are
                 * synchronized for that fallback.
                 */
                if (op == 0x30 || rd >= 8 || r1 >= 8 || r2 >= 8)
                    in->barrier = 1u;
                break;
            case 0x32: /* MUL.I64 */
            case 0x33: /* DIVS.I64 */
            case 0x34: /* REMS.I64 */
            case 0x35: /* DIVS.I64 legacy */
            case 0x37: /* REMU.I64 */
            case 0x3B: /* SHL.I64 helper */
            case 0x3C: /* SHR.I64 helper */
            case 0x3D: /* USHR.I64 helper */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2]) || out->call_count >= 32) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 64u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 64u; in->decoded.operand_count = 2;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (r2 < 8) { in->read_lo |= (uint8_t)(1u << r2); in->read_hi |= (uint8_t)(1u << r2); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->call_index = out->call_count;
                out->calls[out->call_count++] = (XtensaNoSpillCallSite){ .offset = in->offset, .arg_count = 2, .has_result = 1 };
                in->barrier = 1;
                break;
            case 0x38: /* AND.I64 */
            case 0x39: /* OR.I64 */
            case 0x3A: /* XOR.I64 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 64u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 64u; in->decoded.operand_count = 2;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (r2 < 8) { in->read_lo |= (uint8_t)(1u << r2); in->read_hi |= (uint8_t)(1u << r2); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                /* AND/OR/XOR have direct SSA physical-register emitters.
                   XOR.I64 lowering is byte-identical in shape to AND.I64
                   (per-half triplets, op2=0x30). The 08d1670a lift was once
                   reverted on a suspected QEMU hang, but the recorded CI runs
                   for that commit are green on both targets (esp32 QEMU smoke
                   3m27s, paired benchmark 2m27s, all 10 cases result=PASS);
                   the suspected hang matches the quota-limited bitcode-build
                   job (21m14s), not any QEMU run. Re-lifted with the same
                   paired-corpus guard in CI. */
                break;
            case 0x50: /* ADD.I64.IMM8 */
            case 0x51: /* SUB.I64.IMM8 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 64u; in->decoded.operand_count = 1; pc++;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                if (rd >= 8 || r1 >= 8) in->barrier = 1;
                break;
            case 0x52: /* MUL.I64.IMM8 helper */
            case 0x53: /* DIVS.I64.IMM8 helper */
            case 0x54: /* DIVU.I64.IMM8 helper */
            case 0x55: /* REMS.I64.IMM8 helper */
            case 0x56: /* REMU.I64.IMM8 helper */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1]) || out->call_count >= 32) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 64u; in->decoded.operand_count = 1; pc++;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->call_index = out->call_count;
                out->calls[out->call_count++] = (XtensaNoSpillCallSite){ .offset = in->offset, .arg_count = 1, .has_result = 1 };
                in->barrier = 1; /* keep I64 IMM8 helpers on proven general path */
                break;
            case 0x58: /* SHRU.I64.IMM8 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 64u; in->decoded.operand_count = 1; pc++;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                if (rd >= 8 || r1 >= 8) in->barrier = 1;
                break;
            case 0x09: { /* CALL_IMPORT */
                if ((size_t)(end - pc) < 2) XNS_RETURN_FALSE();
                const uint16_t import_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);
                pc += 2;
                const EspbModule* module = instance->module;
                if (import_idx >= module->num_imports || !module->imports ||
                    !module->signatures || out->call_count >= 32 ||
                    module->imports[import_idx].kind != ESPB_IMPORT_KIND_FUNC) XNS_RETURN_FALSE();
                const uint16_t sig_idx = module->imports[import_idx].desc.func.type_idx;
                if (sig_idx >= module->num_signatures) XNS_RETURN_FALSE();
                const EspbFuncSignature* sig = &module->signatures[sig_idx];
                uint8_t args = sig->num_params;
                bool has_varargs = false;
                if (pc < end && *pc == 0xAA) {
                    has_varargs = true;
                    ++pc;
                    if (pc >= end) XNS_RETURN_FALSE();
                    args = *pc++;
                    if (args > 16 || (size_t)(end - pc) < args) XNS_RETURN_FALSE();
                    pc += args;
                }
                /*
                 * The per-instruction SSA bridge supports up to three scalar
                 * arguments and one scalar result. Use the actual signature
                 * widths: the 8-byte Value slot does not make an I32 argument
                 * a 64-bit register pair.
                 */
                if (has_varargs || args != sig->num_params ||
                    args > 3u || args > num_regs || sig->num_returns > 1u ||
                    (args != 0u && !sig->param_types) ||
                    (sig->num_returns != 0u && !sig->return_types))
                    XNS_RETURN_FALSE();
                for (uint8_t a = 0; a < args; ++a) {
                    const uint8_t width =
                        xtensa_jit_signature_value_width(sig->param_types[a]);
                    if (width == 0u) XNS_RETURN_FALSE();
                    in->read_lo |= (uint8_t)(1u << a);
                    if (width == 64u) in->read_hi |= (uint8_t)(1u << a);
                    in->decoded.operand_reg[a] = a;
                    in->decoded.operand_width[a] = width;
                }
                in->decoded.operand_count = args;
                if (sig->num_returns > 0) {
                    const uint8_t width =
                        xtensa_jit_signature_value_width(sig->return_types[0]);
                    if (width == 0u) XNS_RETURN_FALSE();
                    in->write_lo |= 0x01u;
                    if (width == 64u) in->write_hi |= 0x01u;
                    in->decoded.result_reg[0] = 0u;
                    in->decoded.result_width[0] = width;
                    in->decoded.result_count = 1u;
                }
                in->call_index = out->call_count;
                out->calls[out->call_count++] = (XtensaNoSpillCallSite){
                    .offset = in->offset, .arg_count = args,
                    .has_result = (uint8_t)(sig->num_returns > 0),
                    .is_import = 1u
                };
                break;
            }
            case 0x0A: { /* CALL local_func_idx(u16) */
                if ((size_t)(end - pc) < 2) XNS_RETURN_FALSE();
                const uint16_t local_func_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);
                pc += 2;
                const EspbModule* module = instance->module;
                if (local_func_idx >= module->num_functions ||
                    !module->function_signature_indices || !module->signatures ||
                    out->call_count >= 32) XNS_RETURN_FALSE();
                const uint16_t sig_idx = module->function_signature_indices[local_func_idx];
                if (sig_idx >= module->num_signatures) XNS_RETURN_FALSE();
                const EspbFuncSignature* sig = &module->signatures[sig_idx];
                const uint8_t args = sig->num_params;
                if (args > 3u || args > num_regs || sig->num_returns > 1u ||
                    (args != 0u && !sig->param_types) ||
                    (sig->num_returns != 0u && !sig->return_types))
                    XNS_RETURN_FALSE();
                for (uint8_t a = 0; a < args; ++a) {
                    const uint8_t width =
                        xtensa_jit_signature_value_width(sig->param_types[a]);
                    if (width == 0u) XNS_RETURN_FALSE();
                    in->read_lo |= (uint8_t)(1u << a);
                    if (width == 64u) in->read_hi |= (uint8_t)(1u << a);
                    in->decoded.operand_reg[a] = a;
                    in->decoded.operand_width[a] = width;
                }
                in->decoded.operand_count = args;
                if (sig->num_returns > 0) {
                    const uint8_t width =
                        xtensa_jit_signature_value_width(sig->return_types[0]);
                    if (width == 0u) XNS_RETURN_FALSE();
                    /*
                     * Result width is explicit SSA metadata. The per-value
                     * allocator assigns the low/high pair and the CALL
                     * boundary bridge restores both halves after dispatch.
                     */
                    in->write_lo |= 0x01u;
                    if (width == 64u) in->write_hi |= 0x01u;
                    in->decoded.result_reg[0] = 0u;
                    in->decoded.result_width[0] = width;
                    in->decoded.result_count = 1u;
                }
                in->call_index = out->call_count;
                out->calls[out->call_count++] = (XtensaNoSpillCallSite){
                    .offset = in->offset,
                    .arg_count = args,
                    .has_result = (uint8_t)(sig->num_returns > 0)
                };
                break;
            }
            case 0x40: /* ADD.I32.IMM8 */
            case 0x41: /* SUB.I32.IMM8 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; pc++;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) {
                    in->write_lo |= (uint8_t)(1u << rd);
                    in->write_hi |= (uint8_t)(1u << rd);
                    in->i32_write |= (uint8_t)(1u << rd);
                }
                if (rd >= 8 || r1 >= 8) in->barrier = 1;
                break;
            case 0x47: /* SHRS.I32.IMM8 */
            case 0x48: /* SHRU.I32.IMM8 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; pc++;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) {
                    in->write_lo |= (uint8_t)(1u << rd);
                    in->write_hi |= (uint8_t)(1u << rd);
                    in->i32_write |= (uint8_t)(1u << rd);
                }
                /* SSA result metadata is required even for high vregs: the
                   per-value allocator must create a new definition rather
                   than retaining the preceding physical value for rd. */
                break;
            case 0x42: /* MUL.I32.IMM8 */
            case 0x49: /* AND.I32.IMM8 */
            case 0x4A: /* OR.I32.IMM8 */
            case 0x4B: /* XOR.I32.IMM8 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; pc++;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) {
                    in->write_lo |= (uint8_t)(1u << rd);
                    in->write_hi |= (uint8_t)(1u << rd);
                    in->i32_write |= (uint8_t)(1u << rd);
                }
                /* Native per-value SSA lowering handles the full vreg range;
                   high_clear_mask materializes the I32 result's upper word. */
                break;
            case 0x43: /* DIVS.I32.IMM8 */
            case 0x44: /* DIVU.I32.IMM8 */
            case 0x45: /* REMS.I32.IMM8 */
            case 0x46: /* REMU.I32.IMM8 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; pc++;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); in->i32_write |= (uint8_t)(1u << rd); }
                in->barrier = 1; /* helper ABI clobbers native registers */
                break;
            case 0xBD: /* INTTOPTR */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1; /* PTR type tag is stored in Value[] high word */
                break;
            case 0x9D: /* SEXT.I8.I32 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1; /* I32 type tag and sign-extended result live in Value[] */
                break;
            case 0x9F: /* SEXT.I16.I32 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1; /* I32 type tag and sign-extended result live in Value[] */
                break;
            case 0x99: /* ZEXT.I16.I32 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1; /* I32 type tag and zero-extended result live in Value[] */
                break;
            case 0xA1: /* SEXT.I32.I64 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                if (rd >= 8 || r1 >= 8) in->barrier = 1;
                break;
            case 0x1F: /* ST_GLOBAL global_idx(u16), Rs */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                pc += 2; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                in->barrier = 1;
                break;
            case 0x1A: /* LDC.F32 */
                if ((size_t)(end - pc) < 5 || !XNS_VALID_REG(pc[0])) XNS_RETURN_FALSE();
                rd = *pc++; pc += 4;
                if (rd < 8) in->write_lo |= (uint8_t)(1u << rd);
                in->barrier = 1; /* low-word store; preserve a live high word across Value[] */
                break;
            case 0x1B: /* LDC.F64 */
                if ((size_t)(end - pc) < 9 || !XNS_VALID_REG(pc[0])) XNS_RETURN_FALSE();
                rd = *pc++; pc += 8;
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1;
                break;
            case 0x1E: /* LD_GLOBAL */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0])) XNS_RETURN_FALSE();
                rd = *pc++; pc += 2;
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                else {
                    /* vregs >= 8 have no legacy write mask: record the 64-bit
                     * helper result explicitly so the SSA allocator assigns a
                     * location and consumers reload the loaded generation. */
                    in->decoded.result_reg[0] = rd;
                    in->decoded.result_width[0] = 64u;
                    in->decoded.result_count = 1u;
                }
                in->barrier = 1;
                break;
            case 0x1D: /* LD_GLOBAL_ADDR */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0])) XNS_RETURN_FALSE();
                rd = *pc++; pc += 2;
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1;
                break;
            case 0x36: /* DIV.I64.U */
            case 0x6B: /* DIV.F64 */
                if (out->call_count >= 32) XNS_RETURN_FALSE();
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (r2 < 8) { in->read_lo |= (uint8_t)(1u << r2); in->read_hi |= (uint8_t)(1u << r2); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->call_index = out->call_count;
                out->calls[out->call_count++] = (XtensaNoSpillCallSite){ .offset = in->offset, .arg_count = 2, .has_result = 1 };
                in->barrier = 1;
                break;
            case 0x78: /* STORE.F32 */
            case 0x70: /* STORE.I8 */
            case 0x71: /* STORE.U8 */
            case 0x72: /* STORE.I16 */
            case 0x73: /* STORE.U16 */
            case 0x74: /* STORE.I32 */
            case 0x76: /* STORE.I64 */
            case 0x79: /* STORE.F64 */
            case 0x7A: /* STORE.PTR */
                if ((size_t)(end - pc) < 4 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2; pc += 2;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                if ((op == 0x76 || op == 0x79) && r1 < 8) in->read_hi |= (uint8_t)(1u << r1);
                in->barrier = 1;
                break;
            case 0x80: /* LOAD.I8S */
            case 0x81: /* LOAD.I8U */
            case 0x82: /* LOAD.I16S */
            case 0x83: /* LOAD.I16U */
            case 0x84: /* LOAD.I32 */
            case 0x85: /* LOAD.I64 */
            case 0x86: /* LOAD.F32 */
            case 0x87: /* LOAD.F64 */
            case 0x88: /* LOAD.PTR */
                if ((size_t)(end - pc) < 4 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; pc += 2;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                /*
                 * Loads define their destination like any other opcode. The
                 * inline lowerings write Value[] directly, so the generic
                 * tail needs an explicit result record to commit the new
                 * generation to its SSA spill slot or physical register;
                 * without it consumers read the previous generation that is
                 * still resident there (atomics i64 returned a stale alloca
                 * pointer through exactly this gap).
                 */
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] =
                    (op == 0x85u || op == 0x87u) ? 64u : 32u;
                in->decoded.result_count = 1u;
                in->barrier = 1;
                break;
            case 0x8F: /* ALLOCA: Rd = helper(Value[] size, align) -> 32-bit pointer */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++;
                r1 = *pc++;
                in->decoded.operand_reg[0] = r1;
                in->decoded.operand_width[0] = 32u;
                in->decoded.operand_count = 1u;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                pc++; /* alignment */
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) {
                    in->write_lo |= (uint8_t)(1u << rd);
                    in->write_hi |= (uint8_t)(1u << rd); /* Value[] carries the pointer type tag. */
                }
                in->barrier = 1; /* helper consumes and produces Value[] state */
                break;
            case 0x9B: /* ZEXT.I32.I64 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 64u;
                in->decoded.result_count = 1u;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1;
                break;
            case 0xB1: /* CVT.U64.F64 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1;
                break;
            case 0x93: /* TRUNC.I32.I16: machine result remains I32 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->i32_write |= (uint8_t)(1u << rd); }
                if (rd >= 8 || r1 >= 8) in->barrier = 1;
                break;
            case 0x96: /* ZEXT.I8.I16 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1; /* I16 type tag is stored in Value[] high word */
                break;
            case 0x97: /* ZEXT.I8.I32 */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); in->i32_write |= (uint8_t)(1u << rd); }
                break;
            case 0xCA: /* CMP.EQ.I64 */
            case 0xCB: /* CMP.NE.I64 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2;
                in->decoded.operand_width[0] = 64u;
                in->decoded.operand_width[1] = 64u;
                in->decoded.result_reg[0] = rd;
                in->decoded.result_width[0] = 32u;
                in->decoded.result_count = 1u;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (r2 < 8) { in->read_lo |= (uint8_t)(1u << r2); in->read_hi |= (uint8_t)(1u << r2); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                break;
            case 0xBE: /* SELECT.I32 */
            case 0xBF: /* SELECT.I64 */
                if ((size_t)(end - pc) < 4 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1]) ||
                    !XNS_VALID_REG(pc[2]) || !XNS_VALID_REG(pc[3])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2; {
                    const uint8_t rf = *pc++; in->decoded.operand_reg[2] = rf; in->decoded.operand_count = 3;
                    const uint8_t value_width = (op == 0xBF) ? 64u : 32u;
                    in->decoded.operand_width[0] = 32u;
                    in->decoded.operand_width[1] = value_width;
                    in->decoded.operand_width[2] = value_width;
                    in->decoded.result_reg[0] = rd;
                    in->decoded.result_width[0] = value_width;
                    in->decoded.result_count = 1u;
                    /* Native SELECT is safe with branch-local destination writes:
                       the unselected source remains intact even when the allocator
                       coalesces the result with either source operand. */
                    if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                    if (r2 < 8) {
                        in->read_lo |= (uint8_t)(1u << r2);
                        if (value_width == 64u) in->read_hi |= (uint8_t)(1u << r2);
                    }
                    if (rf < 8) {
                        in->read_lo |= (uint8_t)(1u << rf);
                        if (value_width == 64u) in->read_hi |= (uint8_t)(1u << rf);
                    }
                    if (rd < 8) {
                        in->write_lo |= (uint8_t)(1u << rd);
                        if (value_width == 64u) in->write_hi |= (uint8_t)(1u << rd);
                    }
                }
                /*
                 * The compatibility emitter writes SELECT results through
                 * Value[] while the legacy register cache may still hold an
                 * older version of rd (or its sources). Treat SELECT as a
                 * synchronization boundary unless the validated per-value
                 * SSA native lowering explicitly suppresses this bridge.
                 */
                in->barrier = 1u;
                break;
            case 0xD6: /* SELECT.PTR */
                if ((size_t)(end - pc) < 4 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2]) || !XNS_VALID_REG(pc[3])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2; {
                    const uint8_t rf = *pc++; in->decoded.operand_reg[2] = rf; in->decoded.operand_count = 3;
                    in->decoded.operand_width[0] = 32u;
                    in->decoded.operand_width[1] = 32u;
                    in->decoded.operand_width[2] = 32u;
                    in->decoded.result_reg[0] = rd;
                    in->decoded.result_width[0] = 32u;
                    in->decoded.result_count = 1u;
                    if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                    /* SELECT.PTR helper copies complete Value slots, not just
                       pointer low words. Make both source high words and the
                       destination high word part of the barrier round-trip. */
                    if (r2 < 8) {
                        in->read_lo |= (uint8_t)(1u << r2);
                        in->read_hi |= (uint8_t)(1u << r2);
                    }
                    if (rf < 8) {
                        in->read_lo |= (uint8_t)(1u << rf);
                        in->read_hi |= (uint8_t)(1u << rf);
                    }
                    if (rd < 8) {
                        in->write_lo |= (uint8_t)(1u << rd);
                        in->write_hi |= (uint8_t)(1u << rd);
                    }
                }
                in->barrier = 1;
                break;
            case 0xFC: { /* Extended helper operations: Value[] barrier with exact vreg effects. */
                if (pc >= end) XNS_RETURN_FALSE();
                const uint8_t subop = *pc++;
                switch (subop) {
                    case 0x00: { /* MEMORY.INIT data_idx, Rd, Rs, Rn */
                        if ((size_t)(end - pc) < 7) XNS_RETURN_FALSE();
                        pc += 4;
                        rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_reg[2] = rd; in->decoded.operand_count = 3;
                        if (!XNS_VALID_REG(rd) || !XNS_VALID_REG(r1) || !XNS_VALID_REG(r2)) XNS_RETURN_FALSE();
                        if (rd < 8) in->read_lo |= (uint8_t)(1u << rd);
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                        in->barrier = 1;
                        break;
                    }
                    case 0x01: /* DATA.DROP data_idx */
                        if ((size_t)(end - pc) < 4) XNS_RETURN_FALSE();
                        pc += 4; in->barrier = 1;
                        break;
                    case 0x02: case 0x03: { /* MEMORY.COPY / MEMORY.FILL: three input vregs */
                        if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                            !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                        r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_reg[2] = rd = *pc++; in->decoded.operand_count = 3;
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                        if (rd < 8) in->read_lo |= (uint8_t)(1u << rd);
                        in->barrier = 1;
                        break;
                    }
                    case 0x04: { /* TABLE.INIT table, elem_idx, Rd, Rs, Rn */
                        if ((size_t)(end - pc) < 8) XNS_RETURN_FALSE();
                        pc += 5;
                        rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_reg[2] = rd; in->decoded.operand_count = 3;
                        if (!XNS_VALID_REG(rd) || !XNS_VALID_REG(r1) || !XNS_VALID_REG(r2)) XNS_RETURN_FALSE();
                        if (rd < 8) in->read_lo |= (uint8_t)(1u << rd);
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                        in->barrier = 1;
                        break;
                    }
                    case 0x05: /* ELEM.DROP: no-op in this runtime */
                        if ((size_t)(end - pc) < 4) XNS_RETURN_FALSE();
                        pc += 4;
                        break;
                    case 0x06: { /* HEAP_REALLOC Rd, Rptr, Rsize */
                        if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                            !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                        rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2;
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                        in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 32u; in->decoded.result_count = 1u;
                        if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                        in->barrier = 1;
                        break;
                    }
                    case 0x07: { /* HEAP_FREE Rp */
                        if ((size_t)(end - pc) < 1 || !XNS_VALID_REG(*pc)) XNS_RETURN_FALSE();
                        r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        in->barrier = 1;
                        break;
                    }
                    case 0x08: { /* TABLE.SIZE Rd, table */
                        if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0])) XNS_RETURN_FALSE();
                        rd = *pc++; pc++;
                        in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 32u; in->decoded.result_count = 1u;
                        if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                        in->barrier = 1;
                        break;
                    }
                    case 0x09: { /* HEAP_CALLOC Rd, Rcount, Rsize */
                        if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                            !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                        rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2;
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                        in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 32u; in->decoded.result_count = 1u;
                        if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                        in->barrier = 1;
                        break;
                    }
                    case 0x0B: { /* HEAP_MALLOC Rd, Rsize */
                        if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                        rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 32u; in->decoded.result_count = 1u;
                        if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                        in->barrier = 1;
                        break;
                    }
                    case 0x16: { /* TABLE.COPY tableD, tableS, Rd, Rs, Rn */
                        if ((size_t)(end - pc) < 5) XNS_RETURN_FALSE();
                        pc += 2;
                        rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_reg[2] = rd; in->decoded.operand_count = 3;
                        if (!XNS_VALID_REG(rd) || !XNS_VALID_REG(r1) || !XNS_VALID_REG(r2)) XNS_RETURN_FALSE();
                        if (rd < 8) in->read_lo |= (uint8_t)(1u << rd);
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                        in->barrier = 1;
                        break;
                    }
                    case 0x17: { /* TABLE.FILL table, Rd, Rval, Rn */
                        if ((size_t)(end - pc) < 4) XNS_RETURN_FALSE();
                        pc++;
                        rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_reg[2] = rd; in->decoded.operand_count = 3;
                        if (!XNS_VALID_REG(rd) || !XNS_VALID_REG(r1) || !XNS_VALID_REG(r2)) XNS_RETURN_FALSE();
                        if (rd < 8) in->read_lo |= (uint8_t)(1u << rd);
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                        in->barrier = 1;
                        break;
                    }
                    case 0x18: { /* TABLE.GET Rd, table, Rs */
                        if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                        rd = *pc++; pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1;
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 32u; in->decoded.result_count = 1u;
                        if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                        in->barrier = 1;
                        break;
                    }
                    case 0x19: { /* TABLE.SET table, Rd, Rval */
                        if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                        pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_count = 2;
                        if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                        if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                        in->barrier = 1;
                        break;
                    }
                    default:
                        XNS_RETURN_FALSE();
                }
                break;
            }
            case 0xD7: case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: { /* ATOMIC.RMW.I32 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 32u; in->decoded.operand_count = 2;
                in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 32u; in->decoded.result_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1;
                break;
            }
            case 0xDD: { /* ATOMIC.CMPXCHG.I32 Rd, Ra, Rexp, Rdes */
                if ((size_t)(end - pc) < 4 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2]) || !XNS_VALID_REG(pc[3])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 32u; in->decoded.operand_count = 2; {
                    const uint8_t rdes = *pc++; in->decoded.operand_reg[2] = rdes; in->decoded.operand_width[2] = 32u; in->decoded.operand_count = 3;
                    in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 32u;
                    in->decoded.result_reg[1] = r2; in->decoded.result_width[1] = 32u;
                    in->decoded.result_count = 2;
                    if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                    if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                    if (rdes < 8) in->read_lo |= (uint8_t)(1u << rdes);
                    if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                    if (r2 < 8) { in->write_lo |= (uint8_t)(1u << r2); in->write_hi |= (uint8_t)(1u << r2); }
                }
                in->barrier = 1;
                break;
            }
            case 0xDE: { /* ATOMIC.LOAD.I32 Rd, Ra */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1;
                in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 32u; in->decoded.result_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1;
                break;
            }
            case 0xDF: { /* ATOMIC.STORE.I32 Rs, Ra */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 32u; in->decoded.operand_count = 2;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                in->barrier = 1;
                break;
            }
            case 0xEC: { /* ATOMIC.LOAD.I64 Rd, Ra */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1;
                in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 64u; in->decoded.result_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1;
                break;
            }
            case 0xED: { /* ATOMIC.STORE.I64 Rs, Ra */
                if ((size_t)(end - pc) < 2 || !XNS_VALID_REG(pc[0]) || !XNS_VALID_REG(pc[1])) XNS_RETURN_FALSE();
                r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 64u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 32u; in->decoded.operand_count = 2;
                if (r1 < 8) { in->read_lo |= (uint8_t)(1u << r1); in->read_hi |= (uint8_t)(1u << r1); }
                if (r2 < 8) in->read_lo |= (uint8_t)(1u << r2);
                in->barrier = 1;
                break;
            }
            case 0xEE: /* ATOMIC.FENCE */
                in->barrier = 1;
                break;
            case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: { /* ATOMIC.RMW.I64 */
                if ((size_t)(end - pc) < 3 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 64u; in->decoded.operand_count = 2;
                in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 64u; in->decoded.result_count = 1;
                if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                if (r2 < 8) { in->read_lo |= (uint8_t)(1u << r2); in->read_hi |= (uint8_t)(1u << r2); }
                if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                in->barrier = 1;
                break;
            }
            case 0xF6: { /* ATOMIC.CMPXCHG.I64 Rd, Ra, Rexp, Rdes */
                if ((size_t)(end - pc) < 4 || !XNS_VALID_REG(pc[0]) ||
                    !XNS_VALID_REG(pc[1]) || !XNS_VALID_REG(pc[2]) || !XNS_VALID_REG(pc[3])) XNS_RETURN_FALSE();
                rd = *pc++; r1 = *pc++; in->decoded.operand_reg[0] = r1; in->decoded.operand_width[0] = 32u; in->decoded.operand_count = 1; r2 = *pc++; in->decoded.operand_reg[1] = r2; in->decoded.operand_width[1] = 64u; in->decoded.operand_count = 2; {
                    const uint8_t rdes = *pc++; in->decoded.operand_reg[2] = rdes; in->decoded.operand_width[2] = 64u; in->decoded.operand_count = 3;
                    in->decoded.result_reg[0] = rd; in->decoded.result_width[0] = 64u;
                    in->decoded.result_reg[1] = r2; in->decoded.result_width[1] = 64u;
                    in->decoded.result_count = 2;
                    if (r1 < 8) in->read_lo |= (uint8_t)(1u << r1);
                    if (r2 < 8) { in->read_lo |= (uint8_t)(1u << r2); in->read_hi |= (uint8_t)(1u << r2); }
                    if (rdes < 8) { in->read_lo |= (uint8_t)(1u << rdes); in->read_hi |= (uint8_t)(1u << rdes); }
                    if (rd < 8) { in->write_lo |= (uint8_t)(1u << rd); in->write_hi |= (uint8_t)(1u << rd); }
                    if (r2 < 8) { in->write_lo |= (uint8_t)(1u << r2); in->write_hi |= (uint8_t)(1u << r2); }
                }
                in->barrier = 1;
                break;
            }
            default:
                if (code_size > 300) JIT_LOGI(TAG, "[NO_SPILL-REJECT] opcode=0x%02x offset=%u",
                                              (unsigned)op, (unsigned)in->offset);
                XNS_RETURN_FALSE();
        }
        if (!xtensa_opcode_is_call8_free(op))
            out->call8_free_lowering = 0u;
        if (pc <= instruction_start) {
            ESP_LOGE(TAG, "[NO_SPILL-DECODE-STALLED] off=%u opcode=0x%02x count=%u",
                     (unsigned)in->offset, (unsigned)op, (unsigned)count);
            XNS_RETURN_FALSE();
        }
        if (code_size > 300u && (count & 31u) == 0u) {
            ESP_LOGI(TAG, "[NO_SPILL-DECODE-PROGRESS] count=%u off=%u/%u",
                     (unsigned)count, (unsigned)(pc - body->code),
                     (unsigned)code_size);
        }

        /*
         * Materialize the ordered semantic operands before any allocator
         * consumes the legacy bitsets. The bitsets remain useful for liveness,
         * but are sets: they cannot encode duplicate sources or result order.
         * A source uses the high half iff this opcode reads the full Value.
         */
        for (uint8_t si = 0; si < in->decoded.operand_count; ++si) {
            const uint8_t sr = in->decoded.operand_reg[si];
            if (in->decoded.operand_width[si] == 0u) {
                in->decoded.operand_width[si] = (uint8_t)(
                    (sr < 8u && (in->read_hi & (uint8_t)(1u << sr))) ? 64u : 32u);
            }
        }
        const uint8_t written = (uint8_t)(in->write_lo | in->write_hi);
        /* rd is the primary bytecode result; preserve it ahead of secondary
           results (for example CMPXCHG's updated expected-value register). */
        bool primary_result_present = false;
        for (uint8_t di = 0; di < in->decoded.result_count; ++di) {
            if (in->decoded.result_reg[di] == rd) {
                primary_result_present = true;
                break;
            }
        }
        if (rd < 8u && (written & (uint8_t)(1u << rd)) &&
            !primary_result_present) {
            if (in->decoded.result_count >= 2u) XNS_RETURN_FALSE();
            const uint8_t di = in->decoded.result_count++;
            in->decoded.result_reg[di] = rd;
            in->decoded.result_width[di] = (uint8_t)(
                (in->write_hi & (uint8_t)(1u << rd)) ? 64u : 32u);
        }
        for (uint8_t vr = 0; vr < 8u; ++vr) {
            if (vr == rd || !(written & (uint8_t)(1u << vr))) continue;
            if (in->decoded.result_count >= 2u) XNS_RETURN_FALSE();
            const uint8_t di = in->decoded.result_count++;
            in->decoded.result_reg[di] = vr;
            in->decoded.result_width[di] = (uint8_t)(
                (in->write_hi & (uint8_t)(1u << vr)) ? 64u : 32u);
        }
        /* Normalize the real Xtensa decode record, including ordered
           operands and both destinations, through the common SSA lowering.
           Larger legacy frames remain on the existing fallback path because
           the first shared IR register namespace is intentionally 16 entries. */
        if (max_reg < 16u) {
            EspbJitIRInsn lowered;
            EspbJitIRInsnSemantics semantics;
            if (!espb_jit_ir_lower_decoded_insns(
                    &in->decoded, 1u, (uint8_t)(max_reg + 1u),
                    &lowered, &semantics)) XNS_RETURN_FALSE();
        }
        const uint16_t next = (uint16_t)(pc - body->code);
        in->target_offset = next;
        if (in->decoded.branch_kind == 1 || in->decoded.branch_kind == 2) {
            const int32_t target = (int32_t)in->offset + (int32_t)rel;
            if (target < 0 || target > (int32_t)code_size) XNS_RETURN_FALSE();
            in->target_offset = (uint16_t)target;
        }
        if (in->barrier) {
            if (out->barrier_count >= 192) XNS_RETURN_FALSE();
            out->barrier_offsets[out->barrier_count++] = in->offset;
        }
    }
    /* Cross-check the decoded offsets against the shared authoritative
     * operand-size table: outside the variable-length opcodes (0x09
     * CALL_IMPORT tail, 0xFC extended prefix) every instruction must occupy
     * exactly 1 + operand bytes and the stream must be fully consumed, so
     * this decoder cannot drift from the runtime contract. 0x04 BR_TABLE is
     * rejected by the decoder above. */
    {
        bool base_valid = true;
        size_t expected_offset = 0u;
        for (uint16_t i = 0; i < count; ++i) {
            const uint8_t table_op = insns[i].decoded.opcode;
            if (base_valid && insns[i].offset != expected_offset) XNS_RETURN_FALSE();
            if (table_op == 0x09u || table_op == 0xFCu) {
                base_valid = false;
                continue;
            }
            const uint8_t operand_bytes = espb_jit_opcode_operand_size(table_op);
            if (operand_bytes == ESPB_JIT_OPCODE_OPERAND_UNKNOWN) XNS_RETURN_FALSE();
            expected_offset = (size_t)insns[i].offset + 1u + operand_bytes;
            base_valid = true;
        }
        if (base_valid && expected_offset != (size_t)code_size) XNS_RETURN_FALSE();
    }
    if (code_size > 300u) {
        ESP_LOGI(TAG, "[NO_SPILL-DECODE-END] count=%u code=%u saw_end=%u",
                 (unsigned)count, (unsigned)code_size, (unsigned)saw_end);
    }
    XNS_BIT_SET(boundary, code_size);
    if (!saw_end || count == 0) XNS_RETURN_FALSE();

    /* Resolve all control-flow targets to instruction boundaries. */
    for (uint16_t i = 0; i < count; ++i) {
        if (insns[i].decoded.branch_kind != 1 && insns[i].decoded.branch_kind != 2) continue;
        const uint16_t target = insns[i].target_offset;
        if (!XNS_BIT_TEST(boundary, target)) XNS_RETURN_FALSE();
        if (target == code_size) continue;
        bool found = false;
        for (uint16_t j = 0; j < count; ++j) {
            if (insns[j].offset == target) {
                insns[i].decoded.target_index = (int16_t)j;
                found = true;
                break;
            }
        }
        if (!found) XNS_RETURN_FALSE();
    }

    /* Build reachability directly from the persistent common records.
       No branch-kind or target-index mirror arrays are needed. */
    if (!espb_jit_ir_build_reachable_strided(
            insns, sizeof(*insns), offsetof(XtensaNoSpillInsn, decoded),
            count, reachable, scratch->cfg_queue))
        XNS_RETURN_FALSE();

    /* Forward must-analysis: identify low/high halves read before a definite write.
       A separate seen bitmap is essential: reachable is already fully populated
       and cannot indicate whether a node has received its first predecessor. */
    uint8_t* initialized = boundary;
    memset(initialized, 0, (size_t)((count + 7u) / 8u));
    XNS_BIT_SET(initialized, 0u);
    bool changed = true;
    unsigned iterations = 0;
    while (changed && iterations++ < MAX_INSNS * 9u) {
        changed = false;
        for (uint16_t i = 0; i < count; ++i) {
            if (!XNS_BIT_TEST(reachable, i)) continue;
            const uint8_t out_lo = (uint8_t)(in_lo[i] | insns[i].write_lo);
            const uint8_t out_hi = (uint8_t)(in_hi[i] | insns[i].write_hi);
            int16_t succ[2] = {-1, -1};
            uint8_t n = 0;
            if (insns[i].decoded.branch_kind == 1 || insns[i].decoded.branch_kind == 2)
                succ[n++] = insns[i].decoded.target_index;
            if ((insns[i].decoded.branch_kind == 0 || insns[i].decoded.branch_kind == 2) && i + 1 < count)
                succ[n++] = (int16_t)(i + 1);
            for (uint8_t k = 0; k < n; ++k) {
                const int16_t d = succ[k];
                if (d < 0 || d >= (int16_t)count) continue;
                if (!XNS_BIT_TEST(initialized, d)) {
                    XNS_BIT_SET(initialized, d); in_lo[d] = out_lo; in_hi[d] = out_hi; changed = true;
                } else {
                    const uint8_t ml = (uint8_t)(in_lo[d] & out_lo);
                    const uint8_t mh = (uint8_t)(in_hi[d] & out_hi);
                    if (ml != in_lo[d] || mh != in_hi[d]) {
                        in_lo[d] = ml; in_hi[d] = mh; changed = true;
                    }
                }
            }
        }
    }
    if (changed) {
        if (code_size > 300) ESP_LOGI(TAG, "[NO_SPILL-REJECT] forward liveness did not converge");
        XNS_RETURN_FALSE();
    }
    for (uint16_t i = 0; i < count; ++i) if (XNS_BIT_TEST(reachable, i)) {
        out->livein_lo |= (uint8_t)(insns[i].read_lo & (uint8_t)~in_lo[i]);
        out->livein_hi |= (uint8_t)(insns[i].read_hi & (uint8_t)~in_hi[i]);
    }

    /* Forward definite-init state is no longer needed. Reinitialize the aliased
       arrays before using them as backward liveness sets. */
    memset(high_in, 0, count);
    memset(low_live_in, 0, count);

    /* Backward high-word liveness determines where I32 writes must clear high. */
    changed = true; iterations = 0;
    while (changed && iterations++ < MAX_INSNS * 9u) {
        changed = false;
        for (int i = (int)count - 1; i >= 0; --i) {
            if (!XNS_BIT_TEST(reachable, i)) continue;
            uint8_t out_hi = 0;
            int16_t succ[2] = {-1, -1};
            uint8_t n = 0;
            if (insns[i].decoded.branch_kind == 1 || insns[i].decoded.branch_kind == 2)
                succ[n++] = insns[i].decoded.target_index;
            if ((insns[i].decoded.branch_kind == 0 || insns[i].decoded.branch_kind == 2) && i + 1 < count)
                succ[n++] = (int16_t)(i + 1);
            for (uint8_t k = 0; k < n; ++k) {
                const int16_t d = succ[k];
                if (d >= 0 && d < (int16_t)count && XNS_BIT_TEST(reachable, d)) out_hi |= high_in[d];
            }
            const uint8_t writes = (uint8_t)(insns[i].write_lo | insns[i].write_hi);
            const uint8_t in = (uint8_t)(insns[i].read_hi | (out_hi & (uint8_t)~writes));
            if (in != high_in[i]) { high_in[i] = in; changed = true; }
        }
    }
    if (changed) XNS_RETURN_FALSE();
    /* Full backward liveness is used to preserve only values crossing local CALLs. */
    changed = true; iterations = 0;
    while (changed && iterations++ < MAX_INSNS * 9u) {
        changed = false;
        for (int i = (int)count - 1; i >= 0; --i) {
            if (!XNS_BIT_TEST(reachable, i)) continue;
            uint8_t out_lo = 0, out_hi = 0;
            int16_t succ[2] = {-1, -1};
            uint8_t n = 0;
            if (insns[i].decoded.branch_kind == 1 || insns[i].decoded.branch_kind == 2)
                succ[n++] = insns[i].decoded.target_index;
            if ((insns[i].decoded.branch_kind == 0 || insns[i].decoded.branch_kind == 2) && i + 1 < count)
                succ[n++] = (int16_t)(i + 1);
            for (uint8_t k = 0; k < n; ++k) {
                const int16_t d = succ[k];
                if (d >= 0 && d < (int16_t)count && XNS_BIT_TEST(reachable, d)) {
                    out_lo |= low_live_in[d];
                    out_hi |= high_in[d];
                }
            }
            const uint8_t in_lo_live = (uint8_t)(insns[i].read_lo |
                (out_lo & (uint8_t)~insns[i].write_lo));
            if (out_lo != low_live_out[i] || in_lo_live != low_live_in[i] ||
                out_hi != call_hi_live_out[i]) {
                low_live_out[i] = out_lo;
                low_live_in[i] = in_lo_live;
                call_hi_live_out[i] = out_hi;
                changed = true;
            }
        }
    }
    if (changed) XNS_RETURN_FALSE();

    /* The full liveness pass computes the same high-word live-out set that
       the earlier high-only pass used. Reuse it instead of keeping a second
       256-byte per-instruction array in compiler scratch. */
    for (uint16_t i = 0; i < count; ++i) if (XNS_BIT_TEST(reachable, i))
        out->high_clear_mask |= (uint8_t)(insns[i].i32_write & call_hi_live_out[i]);

    /* Mark safe CMP + BR_IF pairs for direct conditional-branch lowering.
       The result vreg must be dead after BR_IF and that BR_IF must have no
       alternate predecessor; otherwise its pre-existing value is observable. */
    for (uint16_t i = 0; i + 1u < count; ++i) {
        const uint16_t cmp_off = insns[i].offset;
        const uint16_t br_off = insns[i + 1u].offset;
        const uint8_t cmp_op = body->code[cmp_off];
        if (cmp_op < 0xC0u || cmp_op > 0xC9u ||
            insns[i + 1u].decoded.branch_kind != 2u || body->code[br_off] != 0x03u)
            continue;
        const uint8_t rd = body->code[cmp_off + 1u];
        const uint8_t r1 = body->code[cmp_off + 2u];
        const uint8_t r2 = body->code[cmp_off + 3u];
        if (rd >= 8u || r1 >= 8u || r2 >= 8u ||
            rd == r1 || rd == r2 || body->code[br_off + 1u] != rd)
            continue;
        const uint8_t bit = (uint8_t)(1u << rd);
        if ((low_live_out[i + 1u] | call_hi_live_out[i + 1u]) & bit)
            continue;
        bool alternate_entry = false;
        for (uint16_t j = 0; j < count; ++j) {
            if (insns[j].decoded.target_index == (int16_t)(i + 1u)) {
                alternate_entry = true;
                break;
            }
        }
        if (alternate_entry) continue;
        out->fused_cmp_bits[cmp_off >> 3] |= (uint8_t)(1u << (cmp_off & 7u));
    }

    xtensa_try_detect_hardware_loop(body, count, insns,
                                    low_live_in, low_live_out, call_hi_live_out, out);
    bool unsupported_backedge = false;
    for (uint16_t i = 0; i < count; ++i) {
        if (!XNS_BIT_TEST(reachable, i)) continue;
        const XtensaNoSpillInsn *in = &insns[i];
        if ((in->decoded.branch_kind == 1u || in->decoded.branch_kind == 2u) &&
            in->target_offset <= in->offset &&
            (!out->loop.enabled || in->offset != out->loop.backedge_off)) {
            unsupported_backedge = true;
            break;
        }
    }
    /* Barriers round-trip only values read by the operation or live across it. */
    for (uint16_t bi = 0; bi < out->barrier_count; ++bi) {
        bool found = false;
        for (uint16_t i = 0; i < count; ++i) {
            if (insns[i].offset != out->barrier_offsets[bi]) continue;
            found = true;
            if (XNS_BIT_TEST(reachable, i)) {
                out->barrier_save_lo[bi] = (uint8_t)(insns[i].read_lo |
                    (low_live_out[i] & (uint8_t)~insns[i].write_lo));
                out->barrier_save_hi[bi] = (uint8_t)(insns[i].read_hi |
                    (call_hi_live_out[i] & (uint8_t)~insns[i].write_hi));
                out->barrier_reload_lo[bi] = low_live_out[i];
                out->barrier_reload_hi[bi] = call_hi_live_out[i];
            }
            break;
        }
        if (!found) XNS_RETURN_FALSE();
    }

    for (uint16_t i = 0; i < count; ++i) {
        if (!XNS_BIT_TEST(reachable, i) || insns[i].call_index == 0xFFu) continue;
        XtensaNoSpillCallSite* call = &out->calls[insns[i].call_index];
        /*
         * The SSA bridge replaces the legacy physical map after analysis.
         * Call preservation is therefore deliberately conservative: do not
         * elide synchronization based on legacy a3-a7 assignments.
         */
        /* Arguments still need materializing in Value[]. Only live-through
           values in the call-preserved window can skip both save and reload. */
        call->save_lo = (uint8_t)(insns[i].read_lo |
            (low_live_out[i] & (uint8_t)~insns[i].write_lo));
        call->save_hi = (uint8_t)(insns[i].read_hi |
            (call_hi_live_out[i] & (uint8_t)~insns[i].write_hi));
        call->reload_lo = low_live_out[i];
        call->reload_hi = call_hi_live_out[i];
    }

    /*
     * Call-only functions may use the SSA map: call operands and live-through
     * values are materialized by the per-instruction Value[] bridge below.
     * Mixed CALL + generic helper-barrier functions remain rejected by the
     * SSA allocator until their two boundary protocols are unified.
     */

    /* END returns v0 as a full Value. Keep functions whose high return half
       is not an entry live-in on the general path until all implicit ABI
       definitions of that half are represented by the bytecode liveness map. */
    if (saw_end && max_reg <= 2u && (out->livein_hi & 0x01u) == 0) XNS_RETURN_FALSE();

    /*
     * SSA is the primary allocator for its supported bounded region. Try it
     * immediately after semantic/liveness analysis, before legacy graph
     * coloring can reject a function for bytecode-register pressure. The
     * legacy allocator below remains a compatibility fallback only.
     */
    for (uint16_t ci = 0; ci < count; ++ci) {
        if (!XNS_BIT_TEST(reachable, ci)) continue;
        const uint16_t off = insns[ci].offset;
        const uint8_t op = body->code[off];
        if (op == 0x18u || (op >= 0x20u && op <= 0x22u) ||
            (op >= 0x28u && op <= 0x2Eu) ||
            (op >= 0x40u && op <= 0x42u) ||
            (op >= 0x47u && op <= 0x4Bu) ||
            op == 0x50u || op == 0x51u || op == 0x58u ||
            (op >= 0xBEu && op <= 0xBFu) ||
            (op >= 0xC0u && op <= 0xCBu) || op == 0xD6u ||
            op == 0x1Cu) {
            /* The compatibility bridge uses a8/a9 for Value[] operands. */
            out->reserve_a8 = 1u;
        }
    }
    if (count > 128u) {
        ESP_LOGI(TAG, "[SSA-GATE-REJECT] Xtensa func=%u reason=insn_limit insns=%u max_reg=%u code_bytes=%u",
                 (unsigned)func_idx, (unsigned)count, (unsigned)max_reg,
                 (unsigned)code_size);
    }
    if (count <= 256u && max_reg <= 63u) {
        if (xtensa_try_ssa_allocate_map(func_idx, scratch, count, max_reg, out)) {
            heap_caps_free(scratch);
#if ESPB_JIT_DEBUG
            if (code_size > 300u) {
                const bool heap_ok = heap_caps_check_integrity_all(true);
                ESP_LOGI(TAG, "[NO_SPILL_HEAP] phase=after_ssa_primary_free func_code=%u heap_ok=%u",
                         (unsigned)code_size, (unsigned)heap_ok);
            }
#endif
            return true;
        }
        ESP_LOGI(TAG, "[SSA-FALLBACK] Xtensa func=%u: SSA allocator declined; using legacy compatibility allocator",
                 (unsigned)func_idx);
    }
    if (unsupported_backedge) {
        ESP_LOGI(TAG, "[NO_SPILL-REJECT] Xtensa unrecognized loop backedge func=%u",
                 (unsigned)func_idx);
        XNS_RETURN_FALSE();
    }

    /* CFG interference is more accurate than one first-to-last interval per
       vreg half: values in disjoint branches/regions can reuse the same GPR. */
    uint16_t interference[16] = {0};
    uint16_t present_mask = 0;
    uint8_t crosses_call[16] = {0}, crosses_branch[16] = {0};
    uint8_t interval_count = 0;
#define XNS_ADD_CLIQUE(mv) do { \
        const uint16_t _m = (uint16_t)(mv); \
        for (uint8_t _a = 0; _a < 16u; ++_a) if (_m & (uint16_t)(1u << _a)) { \
            present_mask |= (uint16_t)(1u << _a); \
            for (uint8_t _b = (uint8_t)(_a + 1u); _b < 16u; ++_b) if (_m & (uint16_t)(1u << _b)) { \
                interference[_a] |= (uint16_t)(1u << _b); \
                interference[_b] |= (uint16_t)(1u << _a); \
            } \
        } \
    } while (0)
#define XNS_ADD_EDGE(av, bv) do { \
        const uint8_t _a = (uint8_t)(av), _b = (uint8_t)(bv); \
        if (_a != _b) { interference[_a] |= (uint16_t)(1u << _b); interference[_b] |= (uint16_t)(1u << _a); } \
    } while (0)

    uint16_t entry_live = 0;
    for (uint8_t r = 0; r < 8u; ++r) {
        const uint8_t bit = (uint8_t)(1u << r);
        if (out->livein_lo & bit) entry_live |= (uint16_t)(1u << (r * 2u));
        if (out->livein_hi & bit) entry_live |= (uint16_t)(1u << (r * 2u + 1u));
    }
    XNS_ADD_CLIQUE(entry_live);

    uint8_t peak_pressure = 0;
    for (uint16_t i = 0; i < count; ++i) {
        if (!XNS_BIT_TEST(reachable, i)) continue;
        uint16_t li = 0, lo = 0, defs = 0;
        for (uint8_t r = 0; r < 8u; ++r) {
            const uint8_t bit = (uint8_t)(1u << r);
            if (low_live_in[i] & bit) li |= (uint16_t)(1u << (r * 2u));
            if (high_in[i] & bit) li |= (uint16_t)(1u << (r * 2u + 1u));
            if (low_live_out[i] & bit) lo |= (uint16_t)(1u << (r * 2u));
            if (call_hi_live_out[i] & bit) lo |= (uint16_t)(1u << (r * 2u + 1u));
            if (insns[i].write_lo & bit) defs |= (uint16_t)(1u << (r * 2u));
            if (insns[i].write_hi & bit) defs |= (uint16_t)(1u << (r * 2u + 1u));
        }
        XNS_ADD_CLIQUE(li);
        XNS_ADD_CLIQUE(lo);
        XNS_ADD_CLIQUE(defs);
        /* Standard interference is def-vs-live-out. A source whose old value
           dies at this instruction may share the destination register; native
           ALU instructions consume their inputs before committing the result.
           Values needed after the instruction are already protected by lo. */
        for (uint8_t d = 0; d < 16u; ++d) if (defs & (uint16_t)(1u << d))
            for (uint8_t v = 0; v < 16u; ++v) if (lo & (uint16_t)(1u << v)) XNS_ADD_EDGE(d, v);

        const uint16_t pressure_sets[3] = {li, lo, (uint16_t)(defs | lo)};
        for (uint8_t ps = 0; ps < 3u; ++ps) {
            uint8_t pressure = 0;
            for (uint8_t v = 0; v < 16u; ++v) if (pressure_sets[ps] & (uint16_t)(1u << v)) ++pressure;
            if (pressure > peak_pressure) peak_pressure = pressure;
        }
        if (insns[i].call_index != 0xFFu || insns[i].barrier) {
            for (uint8_t r = 0; r < 8u; ++r) {
                const uint8_t bit = (uint8_t)(1u << r);
                if ((low_live_out[i] & bit) && !(insns[i].write_lo & bit)) crosses_call[r * 2u] = 1u;
                if ((call_hi_live_out[i] & bit) && !(insns[i].write_hi & bit)) crosses_call[r * 2u + 1u] = 1u;
            }
        }
        if (insns[i].decoded.branch_kind != 0u)
            for (uint8_t v = 0; v < 16u; ++v) if (li & (uint16_t)(1u << v)) crosses_branch[v] = 1u;
    }
    for (uint8_t v = 0; v < 16u; ++v) if (present_mask & (uint16_t)(1u << v)) ++interval_count;
    if (interval_count == 0u) XNS_RETURN_FALSE();

    bool reserve_a2_scratch = false, reserve_a8_scratch = false, reserve_a9_scratch = false;
    for (uint16_t ci = 0; ci < count; ++ci) {
        if (!XNS_BIT_TEST(reachable, ci)) continue;
        const uint16_t off = insns[ci].offset;
        const uint8_t op = body->code[off];
        if (op == 0x18u || (op >= 0x20u && op <= 0x22u) ||
            (op >= 0x28u && op <= 0x2Eu) ||
            (op >= 0x40u && op <= 0x42u) ||
            (op >= 0x47u && op <= 0x4Bu) ||
            op == 0x50u || op == 0x51u || op == 0x58u ||
            (op >= 0xBEu && op <= 0xBFu) ||
            (op >= 0xC0u && op <= 0xCBu) || op == 0xD6u ||
            op == 0x1Cu) {
            /* VCACHE bridges materialize through a8/a9 and spill stage-out uses a2. */
            reserve_a2_scratch = true;
            reserve_a8_scratch = true;
            reserve_a9_scratch = true;
        }
        if (op == 0x30 || op == 0x31 || op == 0x50 || op == 0x51 || op == 0xBE || op == 0xBF)
            reserve_a2_scratch = true;
        if (op == 0x31) {
            /* The SUB.I64 borrow sequence preserves both low operands in
               a8/a9; a9 is covered by the rule below, a8 needs its own
               reservation so the SSA allocator never assigns it. */
            reserve_a8_scratch = true;
        }
        if (op == 0x2E || op == 0x31 || op == 0x3E || op == 0x50 ||
            op == 0x51 || op == 0xCA || op == 0xCB)
            reserve_a9_scratch = true;
        if (op == 0x49 || op == 0x4A || op == 0x4B) {
            /* Immediate bitwise lowering materializes its constant in a9. */
            reserve_a9_scratch = true;
        }
        if (op >= 0xC0 && op <= 0xC9) {
            /* Spilled compare operands are materialized in a2/a8. */
            reserve_a2_scratch = true;
            reserve_a8_scratch = true;
        }
        if (op == 0x42 && off + 3u < code_size) {
            const int8_t imm8 = (int8_t)body->code[off + 3u];
            /* The emitter uses a9 for every non-power-of-two constant except 0, 1 and -1.
               Do not let the SSA allocator assign a9 in those cases. */
            const bool fast_mul = (imm8 == 0 || imm8 == 1 || imm8 == -1 ||
                                   (imm8 > 1 && (((uint8_t)imm8 & ((uint8_t)imm8 - 1u)) == 0u)));
            if (!fast_mul) reserve_a9_scratch = true;
        }
    }
    /* Barrier staging/save/reload emits through a2. It must never alias
       a live SSA value, even when the guest opcode itself does not use a2. */
    if (out->barrier_count != 0u) reserve_a2_scratch = true;

    /* SELECT.I32/I64 uses a8 as an internal branch temporary even in leaf
       functions. Reserve it independently of the call-aware ABI path. */
    if (reserve_a8_scratch) out->reserve_a8 = 1u;

    uint8_t phys_pool[13], alloc_count = 0, callee_saved_count = 0;
    if (out->call_count != 0 || out->barrier_count != 0) {
        out->reserve_a8 = 1u;
        /* CALL8 rotates caller a8-a15 into callee a0-a7. The caller's
           a2-a7 remain intact; a6 is reserved for the Value[] base. */
        for (uint8_t p = 3; p <= 7; ++p) if (p != 6u) phys_pool[alloc_count++] = p;
        if (!reserve_a2_scratch) phys_pool[alloc_count++] = 2;
        callee_saved_count = alloc_count;
        if (!reserve_a8_scratch) phys_pool[alloc_count++] = 8;
        if (!reserve_a9_scratch) phys_pool[alloc_count++] = 9;
        for (uint8_t p = 10; p <= 15; ++p) phys_pool[alloc_count++] = p;
    } else {
        /* Leaf code has already copied the incoming Value[] pointer to a6.
           With no guest CALL sites, a3-a5 and a7 become ordinary caller-saved
           temporaries. Barrier operations spill/reload live values around
           helpers, so these registers are available between barriers too.
           Keep a2 reserved for helper ABI/scratch and a6 for Value[]. */
        for (uint8_t p = 3; p <= 7; ++p) {
            if (p == 6u) continue;
            phys_pool[alloc_count++] = p;
        }
        for (uint8_t p = 8; p <= 15; ++p) {
            if (p == 8u && out->reserve_a8) continue;
            if (p == 9u && reserve_a9_scratch) continue;
            phys_pool[alloc_count++] = p;
        }
    }

    /* DSATUR-style greedy coloring: constrained and highly connected values first. */
    uint8_t assigned[16];
    memset(assigned, 0xFF, sizeof(assigned));
    uint16_t remaining = present_mask;
    while (remaining != 0u) {
        int best = -1;
        uint8_t best_allowed = 0xFFu, best_sat = 0, best_degree = 0;
        for (uint8_t v = 0; v < 16u; ++v) {
            if (!(remaining & (uint16_t)(1u << v))) continue;
            uint8_t allowed = alloc_count;
            if (crosses_branch[v]) for (uint8_t p = 0; p < alloc_count; ++p)
                if (phys_pool[p] == 8u) { --allowed; break; }
            uint16_t colors = 0;
            uint8_t degree = 0;
            for (uint8_t n = 0; n < 16u; ++n) if (interference[v] & (uint16_t)(1u << n)) {
                if (present_mask & (uint16_t)(1u << n)) ++degree;
                if (assigned[n] != 0xFFu) colors |= (uint16_t)(1u << assigned[n]);
            }
            uint8_t sat = 0;
            for (uint8_t p = 0; p < 16u; ++p) if (colors & (uint16_t)(1u << p)) ++sat;
            if (best < 0 || allowed < best_allowed ||
                (allowed == best_allowed && sat > best_sat) ||
                (allowed == best_allowed && sat == best_sat && degree > best_degree)) {
                best = (int)v; best_allowed = allowed; best_sat = sat; best_degree = degree;
            }
        }
        if (best < 0) XNS_RETURN_FALSE();
        const uint8_t v = (uint8_t)best;
        uint8_t order[13], order_count = 0;
        if (out->call_count != 0) {
            const uint8_t pb = crosses_call[v] ? 0u : callee_saved_count;
            const uint8_t pe = crosses_call[v] ? callee_saved_count : alloc_count;
            for (uint8_t p = pb; p < pe; ++p) order[order_count++] = p;
            const uint8_t fb = crosses_call[v] ? callee_saved_count : 0u;
            const uint8_t fe = crosses_call[v] ? alloc_count : callee_saved_count;
            for (uint8_t p = fb; p < fe; ++p) order[order_count++] = p;
        } else for (uint8_t p = 0; p < alloc_count; ++p) order[order_count++] = p;

        int chosen = -1;
        for (uint8_t oi = 0; oi < order_count; ++oi) {
            const uint8_t phys = phys_pool[order[oi]];
            if (phys == 8u && crosses_branch[v]) continue;
            bool conflict = false;
            for (uint8_t n = 0; n < 16u; ++n)
                if ((interference[v] & (uint16_t)(1u << n)) && assigned[n] == phys) { conflict = true; break; }
            if (!conflict) { chosen = (int)order[oi]; break; }
        }
        if (chosen < 0) {
            if (code_size > 300u)
                ESP_LOGI(TAG, "[NO_SPILL-REJECT] graph-color bytes=%u calls=%u barriers=%u values=%u pool=%u vreg=%u high=%u degree=%u allowed=%u",
                         (unsigned)code_size, (unsigned)out->call_count, (unsigned)out->barrier_count,
                         (unsigned)interval_count, (unsigned)alloc_count, (unsigned)(v / 2u),
                         (unsigned)(v & 1u), (unsigned)best_degree, (unsigned)best_allowed);
            XNS_RETURN_FALSE();
        }
        const uint8_t phys = phys_pool[chosen];
        assigned[v] = phys;
        remaining &= (uint16_t)~(1u << v);
        if (v & 1u) out->phys_hi[v / 2u] = phys;
        else out->phys_lo[v / 2u] = phys;
        out->used_phys_mask |= (uint16_t)(1u << phys);
    }
    out->max_pressure = peak_pressure;
#undef XNS_ADD_EDGE
#undef XNS_ADD_CLIQUE

    /* Now that physical assignments are final, elide round-trips for
       live-through values resident in call-preserved a3-a7. */
    for (uint16_t i = 0; i < count; ++i) {
        if (!XNS_BIT_TEST(reachable, i) || insns[i].call_index == 0xFFu) continue;
        XtensaNoSpillCallSite* call = &out->calls[insns[i].call_index];
        uint8_t preserved_lo = 0, preserved_hi = 0;
        for (uint8_t r = 0; r < 8; ++r) {
            const uint8_t bit = (uint8_t)(1u << r);
            if (out->phys_lo[r] >= 3u && out->phys_lo[r] <= 7u &&
                (low_live_out[i] & bit) && !(insns[i].write_lo & bit)) preserved_lo |= bit;
            if (out->phys_hi[r] >= 3u && out->phys_hi[r] <= 7u &&
                (call_hi_live_out[i] & bit) && !(insns[i].write_hi & bit)) preserved_hi |= bit;
        }
        call->save_lo = (uint8_t)(insns[i].read_lo |
            ((low_live_out[i] & (uint8_t)~insns[i].write_lo) & (uint8_t)~preserved_lo));
        call->save_hi = (uint8_t)(insns[i].read_hi |
            ((call_hi_live_out[i] & (uint8_t)~insns[i].write_hi) & (uint8_t)~preserved_hi));
        call->reload_lo = (uint8_t)(low_live_out[i] & (uint8_t)~preserved_lo);
        call->reload_hi = (uint8_t)(call_hi_live_out[i] & (uint8_t)~preserved_hi);
    }

    /*
     * Barriers use the same call-preserved a3-a7 window as helper calls.
     * Once SSA assignments are final, avoid round-tripping live-through
     * halves that are already resident in that preserved window.
     */
    for (uint16_t bi = 0; bi < out->barrier_count; ++bi) {
        uint16_t index = UINT16_MAX;
        for (uint16_t i = 0; i < count; ++i) {
            if (insns[i].offset == out->barrier_offsets[bi]) {
                index = i;
                break;
            }
        }
        if (index == UINT16_MAX || !XNS_BIT_TEST(reachable, index))
            XNS_RETURN_FALSE();
        uint8_t preserved_lo = 0u, preserved_hi = 0u;
        for (uint8_t r = 0; r < 8u; ++r) {
            const uint8_t bit = (uint8_t)(1u << r);
            if (out->phys_lo[r] >= 3u && out->phys_lo[r] <= 7u &&
                (low_live_out[index] & bit) &&
                !(insns[index].write_lo & bit))
                preserved_lo |= bit;
            if (out->phys_hi[r] >= 3u && out->phys_hi[r] <= 7u &&
                (call_hi_live_out[index] & bit) &&
                !(insns[index].write_hi & bit))
                preserved_hi |= bit;
        }
        out->barrier_save_lo[bi] = (uint8_t)(
            insns[index].read_lo |
            ((low_live_out[index] & (uint8_t)~insns[index].write_lo) &
             (uint8_t)~preserved_lo));
        out->barrier_save_hi[bi] = (uint8_t)(
            insns[index].read_hi |
            ((call_hi_live_out[index] & (uint8_t)~insns[index].write_hi) &
             (uint8_t)~preserved_hi));
        out->barrier_reload_lo[bi] = (uint8_t)(
            low_live_out[index] & (uint8_t)~preserved_lo);
        out->barrier_reload_hi[bi] = (uint8_t)(
            call_hi_live_out[index] & (uint8_t)~preserved_hi);
    }

    bool livein_phys[16] = {false};
    /* Validate all physical registers used by live-ins, including the
       call-preserved a3-a7 window. */
    for (uint8_t r = 0; r < 8u && r <= max_reg; ++r) {
        if (out->livein_lo & (uint8_t)(1u << r)) {
            const uint8_t p = out->phys_lo[r];
            if (p < 3 || p > 15 || livein_phys[p]) XNS_RETURN_FALSE();
            livein_phys[p] = true;
        }
        if (out->livein_hi & (uint8_t)(1u << r)) {
            const uint8_t p = out->phys_hi[r];
            if (p < 3 || p > 15 || livein_phys[p]) XNS_RETURN_FALSE();
            livein_phys[p] = true;
        }
        if ((out->high_clear_mask & (uint8_t)(1u << r)) && out->phys_hi[r] == 0xFF)
            XNS_RETURN_FALSE();
    }
    for (uint8_t p = 3; p <= 15; ++p) if (out->used_phys_mask & (uint16_t)(1u << p)) ++out->phys_count;

#undef XNS_BIT_SET
#undef XNS_BIT_TEST
#undef XNS_VALID_REG
    if (count > 128u || max_reg >= 64u) {
        ESP_LOGI(TAG, "[SSA-GATE-REJECT] Xtensa func=%u reason=%s insns=%u max_reg=%u",
                 (unsigned)func_idx, count > 128u ? "insn_limit" : "vreg_limit",
                 (unsigned)count, (unsigned)max_reg);
    }
    heap_caps_free(scratch);
#if ESPB_JIT_DEBUG
    if (code_size > 300u) {
        const bool heap_ok = heap_caps_check_integrity_all(true);
        ESP_LOGI(TAG, "[NO_SPILL_HEAP] phase=after_scratch_free func_code=%u heap_ok=%u",
                 (unsigned)code_size, (unsigned)heap_ok);
    }
#endif
    return true;
#undef XNS_RETURN_FALSE
}

/* True when this HOT body can expose the register-only internal entry.
 * Used by precompile ordering so these leaves are ready before any caller. */
bool espb_jit_xtensa_is_register_abi_leaf(EspbInstance* instance,
                                           const EspbFunctionBody* body)
{
    if (!instance || !instance->module || !body) return false;
    XtensaNoSpillMap *map = (XtensaNoSpillMap *)heap_caps_calloc(1u, sizeof(*map), MALLOC_CAP_8BIT);
    if (!map) return false;
    const bool eligible = xtensa_try_build_nospill_map(instance, body, map) &&
                          map->call_count == 0 && map->barrier_count == 0;
    xtensa_free_nospill_map(map);
    if (!eligible) return false;
    const EspbModule *module = instance->module;
    const ptrdiff_t local = body - module->function_bodies;
    if (local < 0 || (uint32_t)local >= module->num_functions ||
        !module->function_signature_indices || !module->signatures) return false;
    const uint16_t sig_idx = module->function_signature_indices[local];
    if (sig_idx >= module->num_signatures) return false;
    const EspbFuncSignature *sig = &module->signatures[sig_idx];
    if (sig->num_params > 3u || sig->num_returns > 1u) return false;
    for (uint8_t i = 0; i < sig->num_params; ++i) {
        const EspbValueType t = sig->param_types ? sig->param_types[i] : ESPB_TYPE_UNKNOWN;
        if (!((t >= ESPB_TYPE_I8 && t <= ESPB_TYPE_U64) ||
              t == ESPB_TYPE_PTR || t == ESPB_TYPE_BOOL)) return false;
    }
    for (uint8_t i = 0; i < sig->num_returns; ++i) {
        const EspbValueType t = sig->return_types ? sig->return_types[i] : ESPB_TYPE_UNKNOWN;
        if (!((t >= ESPB_TYPE_I8 && t <= ESPB_TYPE_U64) ||
              t == ESPB_TYPE_PTR || t == ESPB_TYPE_BOOL)) return false;
    }
    return true;
}

/* Extract local CALL dependencies from any fully decoded function.
 * Barriers disqualify allocator fast paths, not callee-before-caller ordering. */
bool espb_jit_xtensa_get_callaware_dependencies(EspbInstance* instance,
                                                 const EspbFunctionBody* body,
                                                 uint16_t* targets,
                                                 uint8_t capacity,
                                                 uint8_t* out_count)
{
    if (!out_count) return false;
    *out_count = 0;
    XtensaNoSpillMap *map = (XtensaNoSpillMap *)heap_caps_calloc(1u, sizeof(*map), MALLOC_CAP_8BIT);
    if (!map) return false;
    if (!xtensa_try_build_nospill_map(instance, body, map) || map->call_count == 0) {
        xtensa_free_nospill_map(map);
        return false;
    }
    bool deps_ok = true;
    for (uint8_t i = 0; i < map->call_count; ++i) {
        const uint16_t off = map->calls[i].offset;
        if (off >= body->code_size || body->code[off] != 0x0A) continue;
        if ((size_t)off + 3u > body->code_size || *out_count >= capacity || !targets) {
            deps_ok = false;
            break;
        }
        targets[(*out_count)++] = (uint16_t)body->code[off + 1u] |
                                  ((uint16_t)body->code[off + 2u] << 8);
    }
    xtensa_free_nospill_map(map);
    return deps_ok;
}

EspbResult espb_jit_compile_function_xtensa_inline(
    EspbInstance* instance,
    uint32_t func_idx,
    const EspbFunctionBody* body,
    void** out_code,
    size_t* out_size
) {
    if (!instance || !body || !out_code || !out_size) {
        ESP_LOGE(TAG, "Invalid parameters");
        return ESPB_ERR_INVALID_OPERAND;
    }

    const EspbFuncHeader* header = &body->header;
    uint16_t num_vregs = header->num_virtual_regs;
    const uint8_t* code = body->code;
    size_t code_size = body->code_size;
    
#if ESPB_JIT_DEBUG
    ESP_LOGI(TAG, "Starting inline Xtensa JIT compilation for func_idx=%u (code_size=%zu, num_vregs=%u)", 
             func_idx, code_size, num_vregs);
#endif

#if ESPB_JIT_DUMP_USED_OPCODES
    // === Opcode profiling (compile-time) ===
    // Counts occurrences of opcodes in this function's bytecode.
    // Also tries to detect a backward-loop range (hot loop) via BR/BR_IF negative offsets.
    uint32_t opcode_hist[256] = {0};
    uint32_t loop_min = 0xFFFFFFFFu;
    uint32_t loop_max = 0;

    // Minimal length decoder for the subset of opcodes seen in fibonacci_iterative / run_performance_test.
    // Returns 1 (only opcode byte) on unknown to ensure forward progress.
    // NOTE: This is C code (no lambdas).

    {
        const uint8_t* start = code;
        const uint8_t* end = code + code_size;
        const uint8_t* p = start;
        const uint8_t* e = end;
        while (p < e) {
            uint32_t off = (uint32_t)(p - start);
            uint8_t o = *p;
            opcode_hist[o]++;

            // loop detection for backward BR/BR_IF
            if (o == 0x02 && p + 1 + 2 <= e) {
                int16_t rel = (int16_t)((uint16_t)p[1] | ((uint16_t)p[2] << 8));
                uint32_t tgt = (uint32_t)((int32_t)off + 1 + 2 + rel);
                if (rel < 0) {
                    if (tgt < loop_min) loop_min = tgt;
                    if (off > loop_max) loop_max = off;
                }
            } else if (o == 0x03 && p + 1 + 1 + 2 <= e) {
                int16_t rel = (int16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
                uint32_t tgt = (uint32_t)((int32_t)off + 1 + 1 + 2 + rel);
                if (rel < 0) {
                    if (tgt < loop_min) loop_min = tgt;
                    if (off > loop_max) loop_max = off;
                }
            }

            uint32_t len = espb_jit_xtensa_debug_op_len(o, p, e);
            if (len == 0) len = 1;
            if (p + len > e) break;
            p += len;
        }
    }

    JIT_LOGI(TAG, "[opc-prof] func_idx=%u opcode histogram (nonzero):", (unsigned)func_idx);
    for (int i = 0; i < 256; i++) {
        if (opcode_hist[i]) {
            JIT_LOGI(TAG, "[opc-prof]   op=0x%02X count=%u", i, (unsigned)opcode_hist[i]);
        }
    }
    if (loop_min != 0xFFFFFFFFu) {
        JIT_LOGI(TAG, "[opc-prof] detected backward-loop bytecode range: [%u..%u]", (unsigned)loop_min, (unsigned)loop_max);

        uint32_t loop_hist[256] = {0};
        const uint8_t* start = code;
        const uint8_t* end = code + code_size;
        const uint8_t* p = start;
        while (p < end) {
            uint32_t off = (uint32_t)(p - start);
            uint8_t o = *p;
            if (off >= loop_min && off <= loop_max) loop_hist[o]++;
            uint32_t len = espb_jit_xtensa_debug_op_len(o, p, end);
            if (len == 0) len = 1;
            if (p + len > end) break;
            p += len;
        }
        JIT_LOGI(TAG, "[opc-prof] loop-range opcode histogram (nonzero):");
        for (int i = 0; i < 256; i++) {
            if (loop_hist[i]) {
                JIT_LOGI(TAG, "[opc-prof]   loop op=0x%02X count=%u", i, (unsigned)loop_hist[i]);
            }
        }
    } else {
        JIT_LOGI(TAG, "[opc-prof] no backward loop detected");
    }
#endif

    // Bytecode dump for debugging control-flow / decoding issues.
    {
        uint32_t dump_n = (code_size < 96) ? (uint32_t)code_size : 96u;
        char line[3 * 16 + 16];
        for (uint32_t i = 0; i < dump_n; i += 16) {
            uint32_t n = (dump_n - i) < 16 ? (dump_n - i) : 16;
            int pos = snprintf(line, sizeof(line), "%03u: ", (unsigned)i);
            for (uint32_t j = 0; j < n; j++) {
                pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", code[i + j]);
            }
            JIT_LOGI(TAG, "[bc] %s", line);
        }
    }

    if (func_idx == 6u && code_size <= 256u) {
        for (uint32_t dump_off = 0; dump_off < code_size; dump_off += 16u) {
            char dump_line[64];
            size_t dump_len = 0;
            for (uint32_t j = dump_off; j < code_size && j < dump_off + 16u; ++j) {
                dump_len += (size_t)snprintf(dump_line + dump_len, sizeof(dump_line) - dump_len,
                                             "%02x ", code[j]);
            }
            ESP_LOGI(TAG, "[BC-DUMP] func=6 off=%u %s", (unsigned)dump_off, dump_line);
        }
    }

    // Allocate JIT buffer
    // Native spill/barrier bridges can expand a single bytecode instruction
    // into many save/reload operations. Dense I64 CALL-live-through functions
    // can exceed 96 native bytes per bytecode byte because each barrier emits
    // exact spill/save/reload bridges. Budget up to 224x for those functions;
    // the 64KB per-function ceiling still bounds executable-memory use.
    size_t max_size = (size_t)code_size * 224u + 8192u;
    if (max_size < 4096u) max_size = 4096u;
    if (max_size > (64u * 1024u)) max_size = (64u * 1024u);

    uint8_t* buffer = (uint8_t*)espb_exec_alloc(max_size);
    if (!buffer) {
        ESP_LOGE(TAG, "Failed to allocate JIT buffer");
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    
    JIT_LOGI(TAG, "Allocated JIT buffer at %p (size=%zu)", (void*)buffer, max_size);

    // Basic writable self-test (word store only; IRAM may not support byte stores)
    *(uint32_t*)buffer = 0x00000000u;

    XtensaJitContext ctx = {
        .buffer = buffer,
        .capacity = max_size,
        .offset = 0,
        .error = false,
        .word_buf = 0,
        .word_fill = 0,
        .bc_to_native = NULL,  // Will be set later after bc_to_native allocation
        .current_bc_off = 0,
        .code_size = code_size,
        .emitted_loads = 0,
        .emitted_stores = 0
    };

    XtensaLiteralPool litpool = {0};

    /* The map contains 192-entry barrier tables and a 256-byte bitmap.
       Keep it off the ESP32 task stack (the JIT compiler is stack-intensive). */
    XtensaNoSpillMap* xtensa_nospill_map =
        (XtensaNoSpillMap*)heap_caps_calloc(1, sizeof(XtensaNoSpillMap), MALLOC_CAP_8BIT);
    if (!xtensa_nospill_map) {
        espb_exec_free(buffer);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
#if ESPB_JIT_DEBUG
    const uint32_t jit_stack_before_analysis = uxTaskGetStackHighWaterMark(NULL);
#endif
    const bool xtensa_nospill_candidate = xtensa_try_build_nospill_map(instance, body, xtensa_nospill_map);
#if ESPB_JIT_DEBUG
    const uint32_t jit_stack_after_analysis = uxTaskGetStackHighWaterMark(NULL);
    if (code_size > 300u) {
        const bool heap_ok = heap_caps_check_integrity_all(true);
        ESP_LOGI(TAG, "[NO_SPILL_STACK] func=%u code=%u before_words=%u after_words=%u heap_ok=%u candidate=%u calls=%u barriers=%u",
                 (unsigned)func_idx, (unsigned)code_size,
                 (unsigned)jit_stack_before_analysis, (unsigned)jit_stack_after_analysis,
                 (unsigned)heap_ok, (unsigned)xtensa_nospill_candidate,
                 (unsigned)xtensa_nospill_map->call_count,
                 (unsigned)xtensa_nospill_map->barrier_count);
    }
#endif
    const bool xtensa_nospill_has_calls = xtensa_nospill_candidate &&
        (xtensa_nospill_map->call_count != 0);
    /* Enable call-aware NO_SPILL only for explicitly analyzed CALL/CALL_IMPORT
       sites. Generic Value[] barriers still require post-operation reload
       semantics and remain on the general path. */
    const bool xtensa_nospill_has_barriers = xtensa_nospill_candidate &&
        (xtensa_nospill_map->barrier_count != 0);
    /* Barriers round-trip live Value words around the operation. In addition
       to full-Value helpers, ALLOCA is safe here because its helper reads/writes
       Value[] directly; scalar LOAD/STORE opcodes are inline and use only
       reserved scratch registers. */
    bool xtensa_nospill_call_barriers_safe = true;
    if (xtensa_nospill_has_barriers) {
        for (uint16_t bi = 0; bi < xtensa_nospill_map->barrier_count; ++bi) {
            const uint16_t off = xtensa_nospill_map->barrier_offsets[bi];
            const uint8_t op = body->code[off];
            bool is_call_site = false;
            for (uint8_t ci = 0; ci < xtensa_nospill_map->call_count; ++ci) {
                if (xtensa_nospill_map->calls[ci].offset == off) { is_call_site = true; break; }
            }
            const bool audited_barrier =
                (op == 0x12u || op == 0x13u || op == 0x18u || op == 0x19u ||
                 op == 0x1Du || op == 0x40u || op == 0x41u || op == 0x9Bu) ||
                (op >= 0x43u && op <= 0x46u) ||
                (op >= 0x70u && op <= 0x88u) || op == 0x8Fu ||
                (op >= 0xC0u && op <= 0xC9u);
            if (!is_call_site && !audited_barrier) {
                ESP_LOGI(TAG, "[NO_SPILL-BARRIER-REJECT] func=%u offset=%u opcode=0x%02x calls=%u barriers=%u",
                         (unsigned)func_idx, (unsigned)off, (unsigned)op,
                         (unsigned)xtensa_nospill_map->call_count,
                         (unsigned)xtensa_nospill_map->barrier_count);
                xtensa_nospill_call_barriers_safe = false;
                break;
            }
        }
    }
    /* CALL arguments and helper-boundary values are synchronized by the
       per-instruction SSA bridge; only maps with complete physical locations
       and the audited barrier set are admitted below. */
    /*
     * The legacy family map only has proven bytecode-register coherence for
     * the first eight vregs. If a wider function has no per-instruction SSA
     * map, mixing mapped low registers with Value[] fallback operations can
     * read stale copies. Keep such functions entirely on the compatibility
     * path; the full per-value map is allowed to cover all 64 vregs.
     */
    const bool xtensa_nospill_wide_map_safe =
        body->header.max_reg_used < 8u ||
        xtensa_nospill_map->ssa_insn_phys_maps != NULL;
    bool xtensa_nospill_local_call_sites_only = true;
    if (xtensa_nospill_has_calls) {
        for (uint8_t ci = 0; ci < xtensa_nospill_map->call_count; ++ci) {
            if (xtensa_nospill_map->calls[ci].is_import) {
                xtensa_nospill_local_call_sites_only = false;
                break;
            }
        }
    }
    const bool xtensa_nospill_call_map_safe =
        !xtensa_nospill_has_calls ||
        (xtensa_nospill_map->call_count <= 32u &&
         xtensa_nospill_map->barrier_count == 0u &&
         xtensa_nospill_map->ssa_block_count == 1u &&
         xtensa_nospill_map->ssa_phi_count == 0u &&
         xtensa_nospill_local_call_sites_only &&
         xtensa_nospill_map->ssa_insn_phys_maps != NULL);
    /*
     * A validated per-instruction SSA map is the authoritative proof for
     * call/helper boundaries, including imported calls and multi-block
     * functions. Do not re-apply the older family-map restrictions (local
     * calls only, zero barriers) after that map has already validated every
     * save/reload location. Keep the conservative legacy gate only when no
     * full per-value map was produced.
     */
    const bool xtensa_nospill_has_full_ssa_map =
        xtensa_nospill_map->ssa_insn_phys_maps != NULL &&
        xtensa_nospill_map->ssa_insn_count != 0u;
    /*
     * The per-value map allocates every PHI family as one no-copy register
     * group using CFG interference, then records exact operand/result and
     * barrier locations for every instruction. Successful construction has
     * therefore already proved the join locations; requiring a single block
     * here would throw away that proof and silently route call/PHI functions
     * back through the vreg allocator. Complex loop CFGs are rejected earlier
     * by the SSA builder until edge-specific loop lowering is implemented.
     */
    const bool xtensa_nospill_full_ssa_call_safe =
        xtensa_nospill_has_full_ssa_map &&
        ((!xtensa_nospill_has_calls && !xtensa_nospill_has_barriers) ||
         (xtensa_nospill_map->call_count <= 32u &&
          xtensa_nospill_map->barrier_count <= 192u));
    /*
     * The legacy family-map barrier audit is only a fallback proof. When a
     * complete per-instruction SSA map exists, it has already validated each
     * barrier's exact reaching definitions, spill locations and reload map.
     * Re-applying the legacy opcode whitelist here incorrectly rejects
     * otherwise valid SSA call regions (for example I64 CALL-live-through).
     * Without a full SSA map, retain the conservative legacy barrier gate.
     */
    const bool xtensa_nospill_legacy_barriers_safe =
        xtensa_nospill_has_full_ssa_map || !xtensa_nospill_has_barriers ||
        xtensa_nospill_call_barriers_safe;
    const bool xtensa_nospill_fastpath = xtensa_nospill_candidate &&
        xtensa_nospill_wide_map_safe &&
        xtensa_nospill_legacy_barriers_safe &&
        (xtensa_nospill_has_full_ssa_map
            ? xtensa_nospill_full_ssa_call_safe
            : xtensa_nospill_call_map_safe);

    /*
     * END must materialize the declared function result width, not merely
     * whichever halves happen to have physical locations. A 32-bit callee
     * can still have an allocated high-half location because its incoming
     * Value[0] carries a stale upper word; copying that half leaks caller
     * state through a uint32_t return.
     */
    uint8_t function_return_width = 64u;
    /*
     * function_signature_indices is indexed by LOCAL function index
     * (body - function_bodies). Callers pass a GLOBAL func index that
     * includes num_imported_funcs, so use the body-derived local index
     * here; with the global index every signature after the imports was
     * read one entry off (an i64 callee could inherit an i32 return
     * width and publish a zero high word at END).
     */
    const uint32_t local_sig_func_idx =
        (instance && instance->module && instance->module->function_bodies && body)
            ? (uint32_t)(body - instance->module->function_bodies)
            : func_idx;
    if (instance && instance->module &&
        instance->module->function_signature_indices &&
        instance->module->signatures &&
        local_sig_func_idx < instance->module->num_functions) {
        const uint16_t return_sig_idx =
            instance->module->function_signature_indices[local_sig_func_idx];
        if (return_sig_idx < instance->module->num_signatures) {
            const EspbFuncSignature *return_sig =
                &instance->module->signatures[return_sig_idx];
            if (return_sig->num_returns > 0u && return_sig->return_types) {
                const uint8_t width =
                    xtensa_jit_signature_value_width(return_sig->return_types[0]);
                if (width != 0u) function_return_width = width;
            }
        }
    }
    if (xtensa_nospill_candidate && !xtensa_nospill_wide_map_safe) {
        ESP_LOGI(TAG, "[NO_SPILL-REJECT] wide mixed map func=%u max_reg=%u: no full per-value map",
                 (unsigned)func_idx, (unsigned)body->header.max_reg_used);
    }
    if (xtensa_nospill_fastpath) {
        ESP_LOGI(TAG, "[JIT-OPT] Xtensa NO_SPILL enabled func=%u max_reg=%u phys=%u pressure=%u livein_lo=0x%02x livein_hi=0x%02x",
                 (unsigned)func_idx, (unsigned)body->header.max_reg_used,
                 (unsigned)xtensa_nospill_map->phys_count, (unsigned)xtensa_nospill_map->max_pressure,
                 (unsigned)xtensa_nospill_map->livein_lo, (unsigned)xtensa_nospill_map->livein_hi);
        if (xtensa_nospill_has_calls)
            ESP_LOGI(TAG, "[JIT-OPT] Xtensa NO_SPILL call-aware sites=%u barriers=%u",
                     (unsigned)xtensa_nospill_map->call_count, (unsigned)xtensa_nospill_map->barrier_count);
    }

    /* Register-only CALLX8 ABI is restricted to verified leaf NO_SPILL bodies.
       The internal entry receives up to three 64-bit Values in a2-a7 after
       window rotation, maps them to the allocator's physical registers, and
       enters after the normal Value[] live-in loads. */
    bool xtensa_internal_abi = false;
    uint8_t xtensa_internal_num_args = 0;
    uint8_t xtensa_internal_num_returns = 0;
    uint8_t xtensa_internal_zero_mask = 0;
    uint32_t xtensa_internal_body_offset = 0;
    uint8_t xtensa_callee_save_mask = 0x0F;
    EspbFunctionBody *xtensa_jit_body = (EspbFunctionBody*)body;
    xtensa_jit_body->jit_code_internal = NULL;
    xtensa_jit_body->jit_internal_abi = 0;
    xtensa_jit_body->jit_num_args = 0;
    xtensa_jit_body->jit_max_reg_used = 0;
    xtensa_jit_body->jit_ssa_frame_regs = 0;
    memset(xtensa_jit_body->jit_vreg_phys_lo, 0, sizeof(xtensa_jit_body->jit_vreg_phys_lo));
    memset(xtensa_jit_body->jit_vreg_phys_hi, 0, sizeof(xtensa_jit_body->jit_vreg_phys_hi));
    const EspbModule *xtensa_module = instance->module;
    if (xtensa_nospill_fastpath && xtensa_nospill_map->call_count == 0 &&
        xtensa_nospill_map->barrier_count == 0 &&
        xtensa_nospill_map->ssa_spill_count == 0 && xtensa_module &&
        func_idx >= xtensa_module->num_imported_funcs) {
        const uint32_t local_idx = func_idx - xtensa_module->num_imported_funcs;
        if (local_idx < xtensa_module->num_functions &&
            xtensa_module->function_signature_indices && xtensa_module->signatures) {
            const uint16_t sig_idx = xtensa_module->function_signature_indices[local_idx];
            if (sig_idx < xtensa_module->num_signatures) {
                const EspbFuncSignature *sig = &xtensa_module->signatures[sig_idx];
                bool supported = sig->num_params <= 3 && sig->num_returns <= 1;
                /* Call-aware maps may place values live across CALLX8 in a3-a7.
                   Keep register-only entry only when every live-in argument maps
                   outside the incoming a2-a7 window, avoiding parallel-copy cycles. */
                for (uint8_t a = 0; a < sig->num_params; ++a) {
                    const uint8_t bit = (uint8_t)(1u << a);
                    if ((xtensa_nospill_map->livein_lo & bit) && xtensa_nospill_map->phys_lo[a] < 8u) supported = false;
                    if ((xtensa_nospill_map->livein_hi & bit) && xtensa_nospill_map->phys_hi[a] < 8u) supported = false;
                }
                for (uint8_t i = 0; i < sig->num_params; ++i) {
                    const EspbValueType t = sig->param_types ? sig->param_types[i] : ESPB_TYPE_UNKNOWN;
                    if (!((t >= ESPB_TYPE_I8 && t <= ESPB_TYPE_U64) ||
                          t == ESPB_TYPE_PTR || t == ESPB_TYPE_BOOL)) supported = false;
                }
                for (uint8_t i = 0; i < sig->num_returns; ++i) {
                    const EspbValueType t = sig->return_types ? sig->return_types[i] : ESPB_TYPE_UNKNOWN;
                    if (!((t >= ESPB_TYPE_I8 && t <= ESPB_TYPE_U64) ||
                          t == ESPB_TYPE_PTR || t == ESPB_TYPE_BOOL)) supported = false;
                }
                if (supported) {
                    /*
                     * The secondary register-only entry provides just a
                     * private Value[0] slot for the shared END epilogue.
                     * Any barrier may materialize operands/results through
                     * the full Value[] bridge, so such functions must enter
                     * through the normal (instance, Value[]) ABI. Their body
                     * still uses the native SSA physical-register map.
                     */
                    xtensa_internal_abi =
                        xtensa_nospill_map->ssa_spill_count == 0u &&
                        xtensa_nospill_map->barrier_count == 0u;
                    xtensa_internal_num_args = sig->num_params;
                    xtensa_internal_num_returns = sig->num_returns;
                    for (uint8_t r = xtensa_internal_num_args; r < 8; ++r) {
                        const uint8_t bit = (uint8_t)(1u << r);
                        if ((xtensa_nospill_map->livein_lo | xtensa_nospill_map->livein_hi) & bit)
                            xtensa_internal_zero_mask |= bit;
                    }
                    xtensa_jit_body->jit_internal_abi =
                        xtensa_internal_abi ? 1u : 0u;
                    xtensa_jit_body->jit_num_args = xtensa_internal_num_args;
                    xtensa_jit_body->jit_max_reg_used = (uint8_t)body->header.max_reg_used;
                    xtensa_jit_body->jit_call_zero_mask = xtensa_internal_zero_mask;
                    for (uint8_t r = 0; r < 8; ++r) {
                        xtensa_jit_body->jit_vreg_phys_lo[r] = xtensa_nospill_map->phys_lo[r];
                        xtensa_jit_body->jit_vreg_phys_hi[r] = xtensa_nospill_map->phys_hi[r];
                    }
                }
            }
        }
    }

    // Prologue: Windowed ABI
    /*
     * Windowed CALL8 needs a 32-byte window-save area at the top of the
     * caller frame: 16 bytes for this window's a4-a7 and 16 bytes for the
     * caller's caller a0-a3. Keep the whole area out of context, callee-save,
     * and SSA spill slots.
     */
    const uint16_t xtensa_jit_vararg_scratch_offset =
        (xtensa_nospill_fastpath && xtensa_nospill_has_full_ssa_map)
            ? (uint16_t)(64u + (uint32_t)xtensa_nospill_map->ssa_spill_count * 8u)
            : 64u;
    const uint16_t xtensa_jit_frame_size =
        (xtensa_nospill_fastpath && xtensa_nospill_has_full_ssa_map &&
         xtensa_nospill_map->ssa_frame_size >= 128u)
            ? xtensa_nospill_map->ssa_frame_size : 128u;
    emit_entry(&ctx, 1, xtensa_jit_frame_size);

    // Pre-seed literal pool with common helper addresses to avoid frequent flushes
    // (dedup will keep them unique). This typically reduces pool flushes to 1 per function.
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_call_import);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_ld_global_addr);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_ld_global);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_runtime_alloca);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_store_i64);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_store_i32);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_store_i16);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_store_i8);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_store_bool);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_load_i8_s);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_load_i8_u);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_load_i16_s);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_load_i16_u);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_load_bool);
    lit_add(&litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_sext_i8_i32);

    if (xtensa_nospill_fastpath) {
        /*
         * The top 32 bytes of the frame are reserved for the Xtensa window
         * save area (a4-a7 plus the previous window's a0-a3). Keep the stable
         * instance/v_regs and callee-save slots below that area. Even a function
         * classified as leaf may gain a helper call during lowering.
         */
        emit_mov_n(&ctx, 8, 2);
        emit_s32i(&ctx, 8, 1, 32);
        emit_mov_n(&ctx, 8, 3);
        emit_s32i(&ctx, 8, 1, 36);
        emit_mov_n(&ctx, 6, 3);
    } else {
        // Save incoming args (caller passes in a2/a3 under windowed ABI).
        emit_mov_n(&ctx, 8, 2);
        emit_s32i(&ctx, 8, 1, 32);
        emit_mov_n(&ctx, 8, 3);
        emit_s32i(&ctx, 8, 1, 36);
        emit_mov_n(&ctx, 11, 3);
        emit_mov_n(&ctx, 6, 3);
    }

    /* Leaf register ABI has a verified physical-register usage mask.
       Generic functions keep conservative full callee-save preservation.
       NO_SPILL reserves a6 as the stable Value[] base. Across CALL8, callee
       a6 aliases caller a14, so every generated NO_SPILL callee must preserve
       a14 even when the allocator did not assign it to an SSA value. */
    if (xtensa_nospill_fastpath) {
        /*
         * Save only the callee-saved registers the generated body can
         * actually clobber. a14 stays forced per the a6/a14 CALL8 contract
         * above. a12/a13/a15 are dropped only when the allocation plan left
         * them unused AND no decoded lowering can emit a CALL8: a CALL8
         * callee may clobber the whole caller a8-a15 window, and helper
         * argument staging writes a10-a15. Anything else keeps 0x0F.
         *
         * Spill machinery alone never touches a12-a15: stage-in/stage-out
         * use a2 as their only scratch, the native-at-spill lowerings use
         * a2/a8/a9 plus allocation-plan registers, and the live bridge only
         * runs for barrier-ordinal instructions (barrier_count != 0 keeps
         * the full set). A spill-only call8-free function therefore keeps
         * the reduced mask.
         */
        const uint8_t xtensa_used_callee =
            (uint8_t)((xtensa_nospill_map->used_phys_mask >> 12) & 0x0Fu);
        uint8_t xtensa_save_mask = (uint8_t)(0x04u | xtensa_used_callee);
        if (xtensa_nospill_map->call_count != 0 ||
            xtensa_nospill_map->barrier_count != 0 ||
            !xtensa_nospill_map->call8_free_lowering)
            xtensa_save_mask = 0x0Fu;
        xtensa_callee_save_mask = xtensa_save_mask;
    }
    if (xtensa_callee_save_mask & 0x01u) emit_s32i(&ctx, 12, 1, 40);
    if (xtensa_callee_save_mask & 0x02u) emit_s32i(&ctx, 13, 1, 44);
    if (xtensa_callee_save_mask & 0x04u) emit_s32i(&ctx, 14, 1, 48);
    if (xtensa_callee_save_mask & 0x08u) emit_s32i(&ctx, 15, 1, 52);

    // Emit initial pool now (jump+pool) so subsequent helper calls can use backward l32r without extra flushes.
    flush_literal_pool(&ctx, &litpool);

    if (xtensa_nospill_fastpath && xtensa_nospill_map->ssa_insn_phys_maps) {
        for (uint8_t r = 0; r < xtensa_nospill_map->ssa_register_count; ++r) {
            const uint64_t bit = UINT64_C(1) << r;
            if (!(xtensa_nospill_map->ssa_entry_arg_mask & bit)) continue;
            const uint16_t spill = xtensa_nospill_map->ssa_entry_spill_slots[r];
            if (spill != ESPB_XTENSA_SSA_NO_SPILL) {
                const uint16_t off = (uint16_t)(64u + spill * 8u);
                emit_l32i(&ctx, 2u, 6u, (uint16_t)(r * 8u));
                emit_s32i(&ctx, 2u, 1u, off);
                /* Preserve the complete Value[] payload, including I32 tags. */
                emit_l32i(&ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                emit_s32i(&ctx, 2u, 1u, (uint16_t)(off + 4u));
            } else {
                emit_l32i(&ctx, xtensa_nospill_map->phys_lo[r], 6,
                          (uint16_t)(r * 8u));
                if (xtensa_nospill_map->ssa_entry_i64_mask & bit)
                    emit_l32i(&ctx, xtensa_nospill_map->phys_hi[r], 6,
                              (uint16_t)(r * 8u + 4u));
            }
        }
    } else if (xtensa_nospill_fastpath) {
        /* Legacy eight-vreg map remains unchanged until the SSA map is admitted. */
        for (uint8_t r = 0; r < 8; ++r) {
            const uint8_t bit = (uint8_t)(1u << r);
            if (!(xtensa_nospill_map->livein_lo & bit) &&
                !(xtensa_nospill_map->livein_hi & bit)) continue;
            const uint16_t spill = xtensa_nospill_map->ssa_entry_spill_slots[r];
            if (spill != ESPB_XTENSA_SSA_NO_SPILL) {
                const uint16_t off = (uint16_t)(64u + spill * 8u);
                if (xtensa_nospill_map->livein_lo & bit) {
                    emit_l32i(&ctx, 2u, 6u, (uint16_t)(r * 8u));
                    emit_s32i(&ctx, 2u, 1u, off);
                }
                if (xtensa_nospill_map->livein_hi & bit) {
                    emit_l32i(&ctx, 2u, 6u, (uint16_t)(r * 8u + 4u));
                    emit_s32i(&ctx, 2u, 1u, (uint16_t)(off + 4u));
                }
            } else {
                if (xtensa_nospill_map->livein_lo & bit)
                    emit_l32i(&ctx, xtensa_nospill_map->phys_lo[r], 6, (uint16_t)(r * 8u));
                if (xtensa_nospill_map->livein_hi & bit)
                    emit_l32i(&ctx, xtensa_nospill_map->phys_hi[r], 6, (uint16_t)(r * 8u + 4u));
            }
        }
    }
    if (xtensa_internal_abi) xtensa_internal_body_offset = (uint32_t)ctx.offset;

    (void)num_vregs;  // Will use later for bounds checks

    // Compile bytecode
    const uint8_t* start = code;
    const uint8_t* end = start + code_size;
    const uint8_t* pc = start;

    // Control-flow support (bytecode offset -> native offset mapping + forward-branch fixups)
    // Enough for BR / BR_IF style CFG.
    #define XTENSA_BC_UNSET 0xFFFFFFFFu
    uint32_t* bc_to_native = (uint32_t*)heap_caps_malloc((code_size + 1) * sizeof(uint32_t), MALLOC_CAP_8BIT);
    if (!bc_to_native) {
        xtensa_free_nospill_map(xtensa_nospill_map);
        espb_exec_free(buffer);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    for (size_t i = 0; i <= code_size; i++) bc_to_native[i] = XTENSA_BC_UNSET;
    uint8_t* vcache_block_map = (uint8_t*)heap_caps_malloc(code_size + 1u, MALLOC_CAP_8BIT);
    if (!vcache_block_map) {
        heap_caps_free(bc_to_native);
        xtensa_free_nospill_map(xtensa_nospill_map);
        espb_exec_free(buffer);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    memset(vcache_block_map, 0, code_size + 1u);
    ctx.bc_to_native = bc_to_native;  // Set bc_to_native pointer in context after allocation

    typedef struct {
        uint32_t j_pos_native;   // where the 3-byte 'j' starts in native buffer
        uint32_t target_bc_off;  // target bytecode offset
    } XtensaBranchFixup;

    XtensaBranchFixup* fixups = (XtensaBranchFixup*)heap_caps_malloc((code_size + 1) * sizeof(XtensaBranchFixup), MALLOC_CAP_8BIT);
    uint32_t fixup_count = 0;
    uint32_t loop_fixup_pos = XTENSA_BC_UNSET;
    if (!fixups) {
        heap_caps_free(vcache_block_map);
        heap_caps_free(bc_to_native);
        xtensa_free_nospill_map(xtensa_nospill_map);
        espb_exec_free(buffer);
        return ESPB_ERR_OUT_OF_MEMORY;
    }

    uint8_t last_op = 0x00;
    size_t last_off = 0;
    uint8_t direct_call_sites = 0;

    // Compile-time per-opcode accounting. Keep these 1536 bytes off the
    // constrained ESP32 task stack; they do not affect generated machine code.
#if ESPB_JIT_DEBUG
    uint16_t* opcode_stats = (uint16_t*)heap_caps_calloc(
        3u * 256u, sizeof(uint16_t), MALLOC_CAP_8BIT);
    if (!opcode_stats) {
        heap_caps_free(fixups);
        heap_caps_free(ctx.call_fixups);
        heap_caps_free(vcache_block_map);
        heap_caps_free(bc_to_native);
        xtensa_free_nospill_map(xtensa_nospill_map);
        espb_exec_free(buffer);
        return ESPB_ERR_OUT_OF_MEMORY;
    }
    uint16_t* opcode_count = opcode_stats;
    uint16_t* opcode_loads = opcode_stats + 256u;
    uint16_t* opcode_stores = opcode_stats + 512u;
#endif

    // Four-entry I32 vreg cache, live only across adjacent branch-free native
    // Xtensa ALU bytecodes. Every other opcode is a coherence/control-flow barrier.
    // a12-a15 are saved by the prologue and restored by the epilogue.
    typedef struct { uint8_t vreg, phys; bool valid, dirty; uint32_t stamp; } XtensaVregCacheSlot;
    XtensaVregCacheSlot vcache[4] = {
        { 0, 12, false, false, 0 }, { 0, 13, false, false, 0 },
        { 0, 14, false, false, 0 }, { 0, 15, false, false, 0 }
    };
    uint32_t vcache_clock = 0, vcache_hits = 0, vcache_spills = 0, vcache_coalesced_writes = 0;

    // Build basic-block entry map. The cache is flushed before every branch;
    // block entries are independently marked so no branch can enter a live cache run.
    size_t vcache_scan_blocked_at = code_size;
    uint8_t vcache_scan_blocked_byte = 0;
    const bool vcache_function_safe = xtensa_vcache_scan_blocks(
        code, code_size, vcache_block_map, &vcache_scan_blocked_at, &vcache_scan_blocked_byte);

    // Report the first conservative blocker after its state has been initialized.
    if (!vcache_function_safe) {
        ESP_LOGI(TAG, "[vcache-scan] disabled_at=%u byte=0x%02X code_bytes=%u",
                 (unsigned)vcache_scan_blocked_at, (unsigned)vcache_scan_blocked_byte,
                 (unsigned)code_size);
    }
#define XTENSA_VCACHE_FIND(v, result) do { \
        (result) = -1; \
        for (int _i = 0; _i < 4; ++_i) { \
            if (vcache[_i].valid && vcache[_i].vreg == (v)) { (result) = _i; break; } \
        } \
    } while (0)
#define XTENSA_VCACHE_LOAD(v, dst) do { \
        if (xtensa_nospill_fastpath && xtensa_nospill_map->ssa_current_valid) { \
            /* Resolve the exact reaching SSA operand, not the legacy vreg copy. */ \
            const uint8_t _si = xtensa_nospill_map->ssa_current_index; \
            const uint8_t _count = xtensa_nospill_map->ssa_insn_operand_count[_si]; \
            uint8_t _operand = 0xFFu; \
            for (uint8_t _oi = 0; _oi < _count; ++_oi) { \
                if (_oi < 64u && (xtensa_ssa_vcache_operand_used & (UINT64_C(1) << _oi)) == 0u && \
                    xtensa_nospill_map->ssa_insn_operand_regs[_si][_oi] == (v)) { \
                    _operand = _oi; break; \
                } \
            } \
            if (_operand == 0xFFu) { \
                for (uint8_t _oi = 0; _oi < _count; ++_oi) { \
                    if (xtensa_nospill_map->ssa_insn_operand_regs[_si][_oi] == (v)) { \
                        _operand = _oi; break; \
                    } \
                } \
            } \
            if (_operand != 0xFFu) { \
                xtensa_ssa_vcache_operand_used |= (UINT64_C(1) << _operand); \
                if (xtensa_nospill_map->ssa_insn_operand_widths[_si][_operand] == 64u) { \
                    if (!xtensa_ssa_emit_operand_to_reg(&ctx, xtensa_nospill_map, _si, \
                                                        _operand, (dst), 9u)) ctx.error = true; \
                } else if (!xtensa_ssa_emit_operand_to_reg(&ctx, xtensa_nospill_map, _si, \
                                                           _operand, (dst), 0xFFu)) ctx.error = true; \
            } else { \
                emit_l32i(&ctx, (dst), 6, (uint16_t)((v) * 8)); \
            } \
        } else if (xtensa_nospill_fastpath) { \
            emit_l32i(&ctx, (dst), 6, (uint16_t)((v) * 8)); \
        } else { \
            int _slot; XTENSA_VCACHE_FIND((v), _slot); \
            if (_slot >= 0) { emit_mov_n(&ctx, (dst), vcache[_slot].phys); \
                vcache[_slot].stamp = ++vcache_clock; ++vcache_hits; \
            } else { emit_l32i(&ctx, (dst), 6, (uint16_t)((v) * 8)); } \
        } \
    } while (0)
#define XTENSA_VCACHE_STORE(v, src) do { \
        if (xtensa_nospill_fastpath) { \
            /* Publish through Value[]; common tail commits the exact SSA def. */ \
            emit_s32i(&ctx, (src), 6, (uint16_t)((v) * 8)); \
            xtensa_ssa_vcache_wrote_value = true; \
        } else { \
            int _slot; XTENSA_VCACHE_FIND((v), _slot); \
            if (_slot < 0) { \
                _slot = -1; \
                for (int _i = 0; _i < 4; ++_i) if (!vcache[_i].valid) { _slot = _i; break; } \
                if (_slot < 0) { _slot = (vcache[0].stamp <= vcache[1].stamp) ? 0 : 1; \
                    for (int _i = 2; _i < 4; ++_i) if (vcache[_i].stamp < vcache[_slot].stamp) _slot = _i; } \
                if (vcache[_slot].valid && vcache[_slot].dirty) { \
                    emit_s32i(&ctx, vcache[_slot].phys, 6, (uint16_t)(vcache[_slot].vreg * 8)); \
                    ++vcache_spills; \
                } \
                vcache[_slot].vreg = (v); vcache[_slot].valid = true; vcache[_slot].dirty = false; \
            } else if (vcache[_slot].dirty) { ++vcache_coalesced_writes; } \
            if (vcache[_slot].phys != (src)) emit_mov_n(&ctx, vcache[_slot].phys, (src)); \
            vcache[_slot].dirty = true; vcache[_slot].stamp = ++vcache_clock; \
        } \
    } while (0)
#define XTENSA_VCACHE_FLUSH() do { \
        for (int _i = 0; _i < 4; ++_i) { \
            if (vcache[_i].valid && vcache[_i].dirty) { \
                emit_s32i(&ctx, vcache[_i].phys, 6, (uint16_t)(vcache[_i].vreg * 8)); \
                ++vcache_spills; \
            } \
            vcache[_i].valid = false; vcache[_i].dirty = false; \
        } \
    } while (0)
#define XTENSA_VCACHE_FINISH(v, src, keep) do { \
        if (keep) { \
            XTENSA_VCACHE_STORE((v), (src)); \
        } else { \
            int _slot; XTENSA_VCACHE_FIND((v), _slot); \
            if (_slot >= 0) { \
                if (vcache[_slot].dirty) ++vcache_coalesced_writes; \
                vcache[_slot].valid = false; vcache[_slot].dirty = false; \
            } \
            XTENSA_VCACHE_FLUSH(); \
            emit_s32i(&ctx, (src), 6, (uint16_t)((v) * 8)); \
            if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true; \
        } \
    } while (0)

    while (pc < end && !ctx.error) {
        last_op = *pc;
        last_off = (size_t)(pc - start);
        uint8_t op = *pc++;
        uint64_t xtensa_ssa_vcache_operand_used = 0u;
        bool xtensa_ssa_vcache_wrote_value = false;
        // TEMP diagnostic: correlate ALLOCA helper return PCs with bytecode offsets.

        // Flush before recording native-address mapping: every branch target enters
        // with coherent v_regs. Helper/division opcodes never see a dirty cache.
        const bool vcache_block_entry = (vcache_block_map[last_off] & 0x01u) != 0;
        bool vcacheable = vcache_function_safe && !vcache_block_entry &&
            ((op == 0x18) || (op >= 0x20 && op <= 0x22) || (op >= 0x28 && op <= 0x2E) || (op >= 0x40 && op <= 0x42) || (op >= 0x47 && op <= 0x4B) || (op >= 0xC0 && op <= 0xC9));
        // BR_IF may consume a cached condition, but the cache is always written
        // back immediately after reading it and before control can leave the block.
        bool vcache_branch_consumer = vcache_function_safe && op == 0x03 && !vcache_block_entry;
        // LDC.I32 has five operand bytes; NOT.I32 has two; the other cached ALU ops have three.
        const size_t vcache_operand_bytes = (op == 0x18) ? 5u : ((op == 0x2E) ? 2u : 3u);
        bool vcache_next = false;
        if (vcacheable && (size_t)(end - pc) >= vcache_operand_bytes + 1u) {
            const uint8_t next_op = pc[vcache_operand_bytes];
            const size_t next_off = last_off + 1u + vcache_operand_bytes;
            const bool next_block_entry = (vcache_block_map[next_off] & 0x01u) != 0;
            const bool next_vcacheable =
                (next_op == 0x18) ||
                (next_op >= 0x20 && next_op <= 0x22) ||
                (next_op >= 0x28 && next_op <= 0x2E) ||
                (next_op >= 0x40 && next_op <= 0x42) ||
                (next_op >= 0x47 && next_op <= 0x4B) ||
                (next_op >= 0xC0 && next_op <= 0xC9);
            bool next_branch_consumer = false;
            if (next_op == 0x03 && !next_block_entry &&
                (size_t)(end - pc) >= vcache_operand_bytes + 4u) {
                const uint8_t next_cond = pc[vcache_operand_bytes + 1u];
                int next_slot;
                XTENSA_VCACHE_FIND(next_cond, next_slot);
                if (next_slot >= 0) {
                    vcache[next_slot].stamp = ++vcache_clock;
                    next_branch_consumer = true;
                } else if (next_cond == pc[0]) {
                    next_branch_consumer = true;
                }
            }
            vcache_next = (next_vcacheable || next_branch_consumer) && !next_block_entry;
        }
        if (xtensa_nospill_fastpath) {
            /* NO_SPILL owns a8-a15; disable the overlapping local vcache. */
            vcacheable = false;
            vcache_branch_consumer = false;
            vcache_next = false;
        }
        if (!vcacheable && !vcache_branch_consumer) XTENSA_VCACHE_FLUSH();
        bool xtensa_nospill_barrier = false;
        bool xtensa_ssa_spill_live_bridge = false;
        uint16_t xtensa_nospill_barrier_index = 0xFFFFu;
        if (xtensa_nospill_fastpath) {
            for (uint16_t bi = 0; bi < xtensa_nospill_map->barrier_count; ++bi) {
                if (xtensa_nospill_map->barrier_offsets[bi] == (uint16_t)last_off) {
                    xtensa_nospill_barrier = true;
                    xtensa_nospill_barrier_index = bi;
                    break;
                }
            }
        }
        /*
         * Install the current SSA-value locations before either barrier
         * synchronization or opcode emission consumes the bytecode map.
         */
        /*
         * Direct SSA mode changes the physical view at every bytecode
         * instruction. The entry view was used by the prologue; each opcode
         * now sees the locations of its exact SSA operands and definitions.
         */
        if (xtensa_nospill_fastpath &&
            xtensa_nospill_map->ssa_insn_phys_maps) {
            xtensa_nospill_map->ssa_current_valid = 0u;
            bool found_ssa_map = false;
            for (uint16_t si = 0; si < xtensa_nospill_map->ssa_insn_count; ++si) {
                if (xtensa_nospill_map->ssa_insn_offsets[si] != (uint16_t)last_off)
                    continue;
                const uint8_t *ssa_map =
                    &xtensa_nospill_map->ssa_insn_phys_maps[
                        (size_t)si * XTENSA_SSA_INSN_MAP_STRIDE];
                memcpy(xtensa_nospill_map->phys_lo, ssa_map, 64u);
                memcpy(xtensa_nospill_map->phys_hi, ssa_map + 64u, 64u);
                xtensa_nospill_map->ssa_current_index = si;
                xtensa_nospill_map->ssa_current_valid = 1u;
                xtensa_nospill_map->ssa_current_spill = 0u;
                const uint16_t *spill_slots =
                    &xtensa_nospill_map->ssa_insn_spill_slots[(size_t)si * 64u];
                for (uint8_t sr = 0; sr < 64u; ++sr) {
                    if (spill_slots[sr] != ESPB_XTENSA_SSA_NO_SPILL) {
                        xtensa_nospill_map->ssa_current_spill = 1u;
                        break;
                    }
                }
                /* Explicit SSA operands/results can spill independently of
                 * the legacy per-vreg compatibility slots. */
                for (uint8_t oi = 0;
                     oi < xtensa_nospill_map->ssa_insn_operand_count[si]; ++oi) {
                    if (xtensa_nospill_map->ssa_insn_operand_spills[si][oi] !=
                        ESPB_XTENSA_SSA_NO_SPILL) {
                        xtensa_nospill_map->ssa_current_spill = 1u;
                        break;
                    }
                }
                if (xtensa_nospill_map->ssa_insn_bridge[si])
                    xtensa_nospill_map->ssa_current_spill = 1u;
                for (uint8_t ri = 0;
                     ri < xtensa_nospill_map->ssa_insn_result_count[si]; ++ri) {
                    if (xtensa_nospill_map->ssa_insn_result_spills[si][ri] !=
                        ESPB_XTENSA_SSA_NO_SPILL) {
                        xtensa_nospill_map->ssa_current_spill = 1u;
                        break;
                    }
                }
                found_ssa_map = true;
                break;
            }
            if (!found_ssa_map) {
                ESP_LOGE(TAG, "[SSA-EMIT-MAP] missing instruction map func=%u bc=%u",
                         (unsigned)func_idx, (unsigned)last_off);
                ctx.error = true;
                break;
            }
            const uint8_t ssa_barrier_index =
                xtensa_nospill_map->ssa_current_index;
            const uint64_t ssa_barrier_save = xtensa_ssa_barrier_mask_get(
                xtensa_nospill_map, ssa_barrier_index,
                XTENSA_SSA_BARRIER_MASK_SAVE);
            const uint64_t ssa_barrier_reload = xtensa_ssa_barrier_mask_get(
                xtensa_nospill_map, ssa_barrier_index,
                XTENSA_SSA_BARRIER_MASK_RELOAD);
            /*
             * The full per-instruction SSA map is authoritative for helper
             * boundaries. The legacy opcode-offset list is only a fallback
             * audit and may not classify every CALL_IMPORT family member.
             * If SSA has live values crossing this instruction, force both
             * save and post-call reload even when the legacy list omitted it.
             */
            if (ssa_barrier_save != 0u || ssa_barrier_reload != 0u)
                xtensa_nospill_barrier = true;
            xtensa_ssa_spill_live_bridge =
                xtensa_nospill_map->ssa_current_spill &&
                ssa_barrier_save != 0u;
        }

        /*
         * Some legacy "barriers" only mean that the old eight-vreg map could
         * not represent a high virtual register. With a complete per-value
         * SSA map and no spills, these opcodes execute directly in their
         * assigned physical registers and do not touch Value[] or clobber
         * native registers. Round-tripping them through Value[] would reload
         * stale words over freshly produced SSA values (notably LDC.I32 r8+).
         */
        /*
         * Native SELECT lowering consumes and defines only the physical
         * locations. The generic barrier bridge would reload the old Value[]
         * destination after the SELECT and silently discard that result.
         * Suppress that bridge only when every operand has a resident,
         * non-spilled physical mapping; otherwise the verified helper path
         * must retain the Value[] synchronization.
         */
        const bool xtensa_native_select_no_sync =
            xtensa_nospill_fastpath &&
            xtensa_nospill_map->ssa_current_valid &&
            !xtensa_nospill_map->ssa_current_spill &&
            (op == 0xBEu || op == 0xBFu || op == 0xD6u) &&
            last_off + 5u <= body->code_size &&
            xtensa_nospill_reg_valid(xtensa_nospill_map, body->code[last_off + 1u]) &&
            xtensa_nospill_reg_valid(xtensa_nospill_map, body->code[last_off + 2u]) &&
            xtensa_nospill_reg_valid(xtensa_nospill_map, body->code[last_off + 3u]) &&
            xtensa_nospill_reg_valid(xtensa_nospill_map, body->code[last_off + 4u]);
        /* ADD.I64 is classified as a barrier because its fallback uses Value[].
           When the emitter selects the native ADD.N carry sequence, however,
           it writes directly to the SSA pair. Reloading the old Value[]
           destination would discard the newly computed result. */
        bool xtensa_native_add64_no_sync = false;
        if (xtensa_nospill_fastpath && xtensa_nospill_map->ssa_current_valid &&
            !xtensa_nospill_map->ssa_current_spill && op == 0x30u &&
            last_off + 4u <= body->code_size) {
            const uint8_t rd = body->code[last_off + 1u];
            const uint8_t rs1 = body->code[last_off + 2u];
            const uint8_t rs2 = body->code[last_off + 3u];
            if (xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                xtensa_nospill_reg_valid(xtensa_nospill_map, rs1) &&
                xtensa_nospill_reg_valid(xtensa_nospill_map, rs2)) {
                const uint8_t regs[6] = {
                    xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd),
                    xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd),
                    xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1),
                    xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1),
                    xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2),
                    xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, rs2)
                };
                xtensa_native_add64_no_sync = true;
                for (uint8_t ri = 0; ri < 6u; ++ri)
                    if (regs[ri] < 8u || regs[ri] > 15u)
                        xtensa_native_add64_no_sync = false;
            }
        }
        /* Other legacy barriers also have native SSA lowerings. If their
           native path is selected, it writes the new SSA result directly and
           must not be followed by a reload of the pre-instruction Value[]. */
        bool xtensa_native_sub64_no_sync = false;
        bool xtensa_native_sub64_imm_no_sync = false;
        bool xtensa_native_add64_imm_no_sync = false;
        bool xtensa_native_shru64_imm_no_sync = false;
        if (xtensa_nospill_fastpath && xtensa_nospill_map->ssa_current_valid &&
            !xtensa_nospill_map->ssa_current_spill) {
            if (op == 0x31u && last_off + 4u <= body->code_size) {
                const uint8_t rd = body->code[last_off + 1u];
                const uint8_t rs1 = body->code[last_off + 2u];
                const uint8_t rs2 = body->code[last_off + 3u];
                if (xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs1) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs2)) {
                    const uint8_t regs[6] = {
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd),
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, rs2)
                    };
                    xtensa_native_sub64_no_sync = true;
                    for (uint8_t ri = 0; ri < 6u; ++ri)
                        if (regs[ri] >= 16u || regs[ri] == 8u || regs[ri] == 9u)
                            xtensa_native_sub64_no_sync = false;
                }
            } else if (op == 0x51u && last_off + 4u <= body->code_size) {
                const uint8_t rd = body->code[last_off + 1u];
                const uint8_t rs = body->code[last_off + 2u];
                if (xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs)) {
                    const uint8_t regs[4] = {
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd),
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs)
                    };
                    xtensa_native_sub64_imm_no_sync = true;
                    for (uint8_t ri = 0; ri < 4u; ++ri)
                        if (regs[ri] >= 16u || regs[ri] == 2u ||
                            regs[ri] == 8u || regs[ri] == 9u)
                            xtensa_native_sub64_imm_no_sync = false;
                }
            } else if (op == 0x50u && last_off + 4u <= body->code_size) {
                const uint8_t rd = body->code[last_off + 1u];
                const uint8_t rs = body->code[last_off + 2u];
                if (xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs)) {
                    const uint8_t regs[4] = {
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd),
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs)
                    };
                    xtensa_native_add64_imm_no_sync = true;
                    for (uint8_t ri = 0; ri < 4u; ++ri)
                        if (regs[ri] < 8u || regs[ri] > 15u)
                            xtensa_native_add64_imm_no_sync = false;
                }
            } else if (op == 0x58u && last_off + 4u <= body->code_size) {
                const uint8_t rd = body->code[last_off + 1u];
                const uint8_t rs = body->code[last_off + 2u];
                if (xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs)) {
                    const uint8_t regs[4] = {
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd),
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs),
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs)
                    };
                    xtensa_native_shru64_imm_no_sync = true;
                    for (uint8_t ri = 0; ri < 4u; ++ri)
                        if (regs[ri] >= 16u || regs[ri] == 2u)
                            xtensa_native_shru64_imm_no_sync = false;
                }
            }
        }
        if (xtensa_nospill_barrier &&
            ((xtensa_nospill_map->ssa_current_valid &&
              !xtensa_nospill_map->ssa_current_spill &&
              ((op >= 0x10u && op <= 0x13u) ||
               op == 0x18u || op == 0x19u)) ||
             xtensa_native_select_no_sync ||
             xtensa_native_add64_no_sync ||
             xtensa_native_sub64_no_sync ||
             xtensa_native_sub64_imm_no_sync ||
             xtensa_native_add64_imm_no_sync ||
             xtensa_native_shru64_imm_no_sync)) {
            xtensa_nospill_barrier = false;
        }

        /*
         * Spilled instructions that the exact-operand bridge executes fully
         * in registers publish their result themselves; the generic spill
         * stage-out would only copy the same value back from Value[].
         */
        const bool xtensa_ssa_native_spill_exec =
            xtensa_ssa_native_spill_alu_exec(
                xtensa_nospill_map, body, last_off, op);

        /*
         * Native execution can also replace the Value[] save/reload pair
         * with direct location moves when the transition is fully
         * representable: every non-result reload-mask register is resident
         * before the instruction, its pre-home does not alias a result
         * register (native execution overwrites those) and the move set is
         * hazard-free, so plain register-order moves cannot destroy a value
         * before it is copied.
         */
        bool xtensa_ssa_native_bridge = false;
        if (xtensa_ssa_native_spill_exec &&
            xtensa_nospill_map->ssa_current_valid &&
            xtensa_nospill_map->ssa_insn_phys_maps &&
            xtensa_nospill_map->ssa_insn_spill_slots &&
            (size_t)xtensa_nospill_map->ssa_current_index + 1u <
                xtensa_nospill_map->ssa_insn_count) {
            const uint8_t nb_bar = xtensa_nospill_map->ssa_current_index;
            const uint8_t nb_next = (uint8_t)(nb_bar + 1u);
            const uint64_t nb_reload = xtensa_ssa_barrier_mask_get(
                xtensa_nospill_map, nb_bar,
                XTENSA_SSA_BARRIER_MASK_RELOAD);
            const uint64_t nb_i64 = xtensa_ssa_barrier_mask_get(
                xtensa_nospill_map, nb_bar,
                XTENSA_SSA_BARRIER_MASK_RELOAD_I64);
            const uint8_t *nb_cur =
                &xtensa_nospill_map->ssa_insn_phys_maps[
                    (size_t)nb_bar * XTENSA_SSA_INSN_MAP_STRIDE];
            const uint8_t *nb_post =
                &xtensa_nospill_map->ssa_insn_phys_maps[
                    (size_t)nb_next * XTENSA_SSA_INSN_MAP_STRIDE];
            const uint16_t *nb_cur_slots =
                &xtensa_nospill_map->ssa_insn_spill_slots[
                    (size_t)nb_bar * 64u];
            const uint16_t *nb_post_slots =
                &xtensa_nospill_map->ssa_insn_spill_slots[
                    (size_t)nb_next * 64u];
            xtensa_ssa_native_bridge = true;
            uint8_t nb_dests[128];
            uint8_t nb_dest_count = 0;
            for (uint8_t r = 0; r < xtensa_nospill_map->ssa_register_count;
                 ++r) {
                const uint64_t bit = UINT64_C(1) << r;
                if (!(nb_reload & bit)) continue;
                bool nb_result = false;
                for (uint8_t ri = 0;
                     ri < xtensa_nospill_map->ssa_insn_result_count[nb_bar];
                     ++ri) {
                    if (xtensa_nospill_map->ssa_insn_result_regs[nb_bar][ri] != r)
                        continue;
                    nb_result = true;
                    break;
                }
                if (nb_result) continue;
                const bool nb_wide = (nb_i64 & bit) != 0u;
                if (nb_cur[r] == ESPB_XTENSA_SSA_NO_PHYS ||
                    (nb_wide &&
                     nb_cur[64u + r] == ESPB_XTENSA_SSA_NO_PHYS)) {
                    xtensa_ssa_native_bridge = false;
                    break;
                }
                bool nb_hits_result = false;
                for (uint8_t ri = 0;
                     ri < xtensa_nospill_map->ssa_insn_result_count[nb_bar];
                     ++ri) {
                    const size_t result_off =
                        (size_t)nb_bar * XTENSA_SSA_INSN_MAP_STRIDE +
                        XTENSA_SSA_INSN_RESULT_OFFSET + (size_t)ri * 2u;
                    const uint8_t res_lo =
                        xtensa_nospill_map->ssa_insn_phys_maps[result_off];
                    const uint8_t res_hi =
                        xtensa_nospill_map->ssa_insn_phys_maps[result_off + 1u];
                    if (nb_cur[r] == res_lo ||
                        nb_cur[r] == res_hi ||
                        (nb_wide &&
                         nb_cur[64u + r] == res_lo) ||
                        (nb_wide && res_hi != ESPB_XTENSA_SSA_NO_PHYS &&
                         nb_cur[64u + r] == res_hi)) {
                        nb_hits_result = true;
                        break;
                    }
                }
                if (nb_hits_result) {
                    xtensa_ssa_native_bridge = false;
                    break;
                }
                uint8_t nb_post_lo = nb_post[r];
                uint8_t nb_post_hi = nb_post[64u + r];
                uint16_t nb_post_slot = ESPB_XTENSA_SSA_NO_SPILL;
                bool nb_exact = false;
                for (uint8_t oi = 0;
                     oi < xtensa_nospill_map->ssa_insn_operand_count[nb_next];
                     ++oi) {
                    if (xtensa_nospill_map->ssa_insn_operand_regs[nb_next][oi] != r)
                        continue;
                    nb_exact = true;
                    const size_t nb_off =
                        (size_t)nb_next * XTENSA_SSA_INSN_MAP_STRIDE +
                        XTENSA_SSA_INSN_OPERAND_OFFSET + (size_t)oi * 2u;
                    nb_post_lo =
                        xtensa_nospill_map->ssa_insn_phys_maps[nb_off];
                    nb_post_hi =
                        xtensa_nospill_map->ssa_insn_phys_maps[nb_off + 1u];
                    nb_post_slot =
                        xtensa_nospill_map->ssa_insn_operand_spills[nb_next][oi];
                    break;
                }
                if (!nb_exact && nb_post_lo == ESPB_XTENSA_SSA_NO_PHYS &&
                    nb_post_hi == ESPB_XTENSA_SSA_NO_PHYS) {
                    nb_post_slot = nb_post_slots[r];
                    if (nb_post_slot == ESPB_XTENSA_SSA_NO_SPILL)
                        nb_post_slot = nb_cur_slots[r];
                }
                bool nb_has_post;
                if (nb_post_slot != ESPB_XTENSA_SSA_NO_SPILL)
                    nb_has_post = true;
                else if (nb_wide)
                    nb_has_post =
                        nb_post_lo != ESPB_XTENSA_SSA_NO_PHYS &&
                        nb_post_hi != ESPB_XTENSA_SSA_NO_PHYS;
                else
                    nb_has_post =
                        nb_post_lo != ESPB_XTENSA_SSA_NO_PHYS;
                if (!nb_has_post) {
                    xtensa_ssa_native_bridge = false;
                    break;
                }
                if (nb_post_slot == ESPB_XTENSA_SSA_NO_SPILL) {
                    if (nb_post_lo != nb_cur[r]) {
                        nb_dests[nb_dest_count++] = nb_post_lo;
                        if (nb_post_lo == nb_cur[r] ||
                            (nb_wide &&
                             nb_post_lo == nb_cur[64u + r])) {
                            xtensa_ssa_native_bridge = false;
                            break;
                        }
                    }
                    if (nb_wide && nb_post_hi != nb_cur[64u + r]) {
                        nb_dests[nb_dest_count++] = nb_post_hi;
                        if (nb_post_hi == nb_cur[r] ||
                            nb_post_hi == nb_cur[64u + r]) {
                            xtensa_ssa_native_bridge = false;
                            break;
                        }
                    }
                }
            }
            if (xtensa_ssa_native_bridge) {
                for (uint8_t d = 0; d < nb_dest_count; ++d) {
                    for (uint8_t e = d + 1; e < nb_dest_count; ++e) {
                        if (nb_dests[d] == nb_dests[e]) {
                            xtensa_ssa_native_bridge = false;
                            break;
                        }
                    }
                    if (!xtensa_ssa_native_bridge) break;
                }
            }
            if (xtensa_ssa_native_bridge) {
                for (uint8_t d = 0; d < nb_dest_count; ++d) {
                    for (uint8_t r2 = 0;
                         r2 < xtensa_nospill_map->ssa_register_count; ++r2) {
                        const uint64_t bit2 = UINT64_C(1) << r2;
                        if (!(nb_reload & bit2)) continue;
                        bool r2_result = false;
                        for (uint8_t ri = 0;
                             ri < xtensa_nospill_map->ssa_insn_result_count[nb_bar];
                             ++ri) {
                            if (xtensa_nospill_map->ssa_insn_result_regs[nb_bar][ri] != r2)
                                continue;
                            r2_result = true;
                            break;
                        }
                        if (r2_result) continue;
                        if (nb_cur[r2] == nb_dests[d] ||
                            ((nb_i64 & bit2) &&
                             nb_cur[64u + r2] == nb_dests[d])) {
                            xtensa_ssa_native_bridge = false;
                            break;
                        }
                    }
                    if (!xtensa_ssa_native_bridge) break;
                }
            }
        }

        if (xtensa_nospill_fastpath && xtensa_nospill_map->ssa_current_spill) {
            /*
             * Spill bridges synchronize through Value[]. The legacy vcache
             * must not retain dirty or stale copies across that boundary:
             * flush it before importing the current SSA locations.
             */
            XTENSA_VCACHE_FLUSH();
            /*
             * Instructions the exact-operand bridge executes fully in
             * registers read every operand from its spill slot or physical
             * register; no consumer sees the skipped Value[] publish, so
             * only the vcache flush is needed for them.
             */
            if (!xtensa_ssa_native_spill_exec)
                xtensa_ssa_spill_stage_in(&ctx, xtensa_nospill_map,
                                          xtensa_nospill_map->ssa_current_index);
        }

        if (xtensa_nospill_fastpath && op == 0xFCu &&
            xtensa_nospill_map->ssa_current_valid) {
            const uint8_t fci = xtensa_nospill_map->ssa_current_index;
            JIT_LOGD(TAG, "[SSA-FC-BAR] bc=%u idx=%u barrier=%u save=0x%016llx reload=0x%016llx ops=%u",
                     (unsigned)last_off, (unsigned)fci,
                     (unsigned)xtensa_nospill_barrier,
                     (unsigned long long)xtensa_ssa_barrier_mask_get(
                         xtensa_nospill_map, fci, XTENSA_SSA_BARRIER_MASK_SAVE),
                     (unsigned long long)xtensa_ssa_barrier_mask_get(
                         xtensa_nospill_map, fci, XTENSA_SSA_BARRIER_MASK_RELOAD),
                     (unsigned)xtensa_nospill_map->ssa_insn_operand_count[fci]);
            for (uint8_t foi = 0; foi < xtensa_nospill_map->ssa_insn_operand_count[fci]; ++foi) {
                const size_t fpo = (size_t)fci * XTENSA_SSA_INSN_MAP_STRIDE +
                    XTENSA_SSA_INSN_OPERAND_OFFSET + (size_t)foi * 2u;
                JIT_LOGD(TAG, "[SSA-FC-BAR-OP] bc=%u n=%u reg=%u width=%u phys=%u/%u spill=%u",
                         (unsigned)last_off, (unsigned)foi,
                         (unsigned)xtensa_nospill_map->ssa_insn_operand_regs[fci][foi],
                         (unsigned)xtensa_nospill_map->ssa_insn_operand_widths[fci][foi],
                         (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[fpo],
                         (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[fpo + 1u],
                         (unsigned)xtensa_nospill_map->ssa_insn_operand_spills[fci][foi]);
            }
        }

        /*
         * A rejected NO_SPILL map can still contain partial phys_lo/phys_hi
         * assignments. Never run its barrier save bridge on the compatibility
         * path: it would write those stale physical registers over live
         * Value[] arguments (notably SELECT.PTR's pointer operands).
         */
        if (xtensa_nospill_fastpath &&
            (xtensa_nospill_barrier || xtensa_ssa_spill_live_bridge)) {
            if (xtensa_nospill_map->ssa_current_valid &&
                xtensa_nospill_map->ssa_insn_phys_maps) {
                XTENSA_VCACHE_FLUSH();
                /* Native execution clobbers no live-through home, so the
                 * save half of the bridge is pure overhead; the reload half
                 * is replaced by direct location moves after the opcode. */
                if (!xtensa_ssa_native_bridge)
                    xtensa_ssa_barrier_save_to_vregs(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                emit_mov_n(&ctx, 11, 6);
            } else if (xtensa_nospill_barrier &&
                       xtensa_nospill_barrier_index != 0xFFFFu) {
                const uint8_t save_lo = xtensa_nospill_map->barrier_save_lo[xtensa_nospill_barrier_index];
                const uint8_t save_hi = xtensa_nospill_map->barrier_save_hi[xtensa_nospill_barrier_index];
                for (uint8_t r = 0; r < 8; ++r) {
                    const uint8_t bit = (uint8_t)(1u << r);
                    if ((save_lo & bit) &&
                        xtensa_nospill_map->phys_lo[r] != ESPB_XTENSA_SSA_NO_PHYS)
                        emit_s32i(&ctx, xtensa_nospill_map->phys_lo[r], 6, (uint16_t)(r * 8u));
                    if ((save_hi & bit) &&
                        xtensa_nospill_map->phys_hi[r] != ESPB_XTENSA_SSA_NO_PHYS)
                        emit_s32i(&ctx, xtensa_nospill_map->phys_hi[r], 6, (uint16_t)(r * 8u + 4u));
                }
                emit_mov_n(&ctx, 11, 6);
            } else if (xtensa_nospill_barrier) {
                ctx.error = true;
            }
        }
#if ESPB_JIT_DEBUG
        const uint32_t op_loads_before = ctx.emitted_loads;
        const uint32_t op_stores_before = ctx.emitted_stores;
#endif

        // NOTE: Alignment disabled for performance. Xtensa can execute unaligned 2/3-byte instructions.
        // emit_align4_with_nops(&ctx);
        // Update current_bc_off for potential bc_to_native update after literal pool
        ctx.current_bc_off = last_off;
        if (last_off <= code_size && bc_to_native[last_off] == XTENSA_BC_UNSET) {
            bc_to_native[last_off] = (uint32_t)ctx.offset;
            // Debug: log bc offset mapping (only around problem area)
            if (last_off >= 320 && last_off <= 350) {
                JIT_LOGI(TAG, "[bc_map_debug] bc=%u -> native=%u (op=0x%02X)",
                         (unsigned)last_off, (unsigned)ctx.offset, (unsigned)op);
            }
        }
        /* TEMP DIAGNOSTIC: dump the raw bytecode stream for the crashing
           0xFC mem.fill region so the SSA operand map can be compared
           against the actual bytecode register assignments. */
#if ESPB_JIT_DEBUG
        if (ctx.offset > 3000u && last_off >= 330u && last_off <= 402u) {
            ESP_LOGI(TAG, "[BC-TRACE] bc=%u op=0x%02X b=%02x %02x %02x %02x %02x %02x %02x %02x",
                     (unsigned)last_off, (unsigned)op,
                     (last_off + 0u < body->code_size) ? body->code[last_off + 0u] : 0u,
                     (last_off + 1u < body->code_size) ? body->code[last_off + 1u] : 0u,
                     (last_off + 2u < body->code_size) ? body->code[last_off + 2u] : 0u,
                     (last_off + 3u < body->code_size) ? body->code[last_off + 3u] : 0u,
                     (last_off + 4u < body->code_size) ? body->code[last_off + 4u] : 0u,
                     (last_off + 5u < body->code_size) ? body->code[last_off + 5u] : 0u,
                     (last_off + 6u < body->code_size) ? body->code[last_off + 6u] : 0u,
                     (last_off + 7u < body->code_size) ? body->code[last_off + 7u] : 0u);
        }
#endif /* ESPB_JIT_DEBUG */

        if (xtensa_nospill_fastpath && xtensa_nospill_map->loop.enabled &&
            last_off == xtensa_nospill_map->loop.header_off) {
            emit_align_loop_start(&ctx);
            bc_to_native[last_off] = (uint32_t)ctx.offset;
            loop_fixup_pos = emit_loop_placeholder(
                &ctx, xtensa_nospill_map->phys_lo[xtensa_nospill_map->loop.counter_reg]);
        }

        // (runtime trace disabled)

        switch (op) {
            case 0x00: // NOP
            case 0x01: // NOP
                break;

            case 0x88: { // LOAD.PTR Rd(u8), Ra(u8), offset(i16) - INLINE (same as I32 on 32-bit)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // PTR is 4 bytes on 32-bit architecture, same as I32

                // a8 = base pointer from v_regs[ra].ptr
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                // a8 += off16
                if (off16 != 0) {
                    if (off16 >= -128 && off16 <= 127) {
                        emit_addi(&ctx, 8, 8, (int8_t)off16);
                    } else {
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                        emit_mov_n(&ctx, 10, 8);
                        emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));
                        emit_add_n(&ctx, 8, 8, 10);
                    }
                }

                // Load 32-bit pointer value
                // Check alignment for optimal code path
                if ((off16 & 3) == 0) {
                    // Aligned: use l32i directly
                    emit_l32i(&ctx, 9, 8, 0);
                } else {
                    // Unaligned: use byte-by-byte load
                    emit_l8ui(&ctx, 9, 8, 0);       // a9 = byte0
                    emit_l8ui(&ctx, 10, 8, 1);      // a10 = byte1
                    emit_slli(&ctx, 10, 10, 8);
                    emit_or(&ctx, 9, 9, 10);
                    emit_l8ui(&ctx, 10, 8, 2);      // a10 = byte2
                    emit_slli(&ctx, 10, 10, 16);
                    emit_or(&ctx, 9, 9, 10);
                    emit_l8ui(&ctx, 10, 8, 3);      // a10 = byte3
                    emit_slli(&ctx, 10, 10, 24);
                    emit_or(&ctx, 9, 9, 10);
                }

                // Store result to v_regs[rd].ptr
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8));

                // Store type ESPB_TYPE_PTR (value 5) to v_regs[rd].type
                emit_movi_n(&ctx, 10, 5);  // ESPB_TYPE_PTR = 5
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x92: { // TRUNC.I64.I8 Rd(u8), Rs(u8)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Use low 32 bits of v_regs[rs] to truncate to signed 8-bit

                // a8 = v_regs[rs].low32
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Truncate to 8-bit signed and sign-extend back to 32-bit
                emit_slli(&ctx, 8, 8, 24);
                emit_srai(&ctx, 8, 8, 24);

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Store type ESPB_TYPE_I8 (value 7) to v_regs[rd].type
                emit_movi_n(&ctx, 10, 7);  // ESPB_TYPE_I8 = 7
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x94: { // TRUNC.I32.I8 Rd(u8), Rs(u8) - truncate to signed 8-bit
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Load value from v_regs[rs].i32, truncate to 8-bit signed, store to v_regs[rd]
                // Result: rd = (int8_t)rs (sign-extended back to 32-bit for storage)

                // a8 = v_regs[rs].i32
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Truncate to 8-bit signed and sign-extend back to 32-bit
                // This is done by: (val << 24) >> 24 (arithmetic shift)
                emit_slli(&ctx, 8, 8, 24);
                emit_srai(&ctx, 8, 8, 24);

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Store type ESPB_TYPE_I8 (value 7) to v_regs[rd].type
                emit_movi_n(&ctx, 10, 7);  // ESPB_TYPE_I8 = 7
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x95: { // TRUNC.I16.I8 Rd(u8), Rs(u8) - truncate to signed 8-bit
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // a8 = v_regs[rs].i32 (contains low 16 bits)
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Truncate to 8-bit signed and sign-extend back to 32-bit
                emit_slli(&ctx, 8, 8, 24);
                emit_srai(&ctx, 8, 8, 24);

                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Store type ESPB_TYPE_I8 (value 7) to v_regs[rd].type
                emit_movi_n(&ctx, 10, 7);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x93: { // TRUNC.I32.I16 Rd(u8), Rs(u8) - truncate to signed 16-bit
                if (pc + 2 > end) { ctx.error = true; break; }
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, pc[0]) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, pc[1])) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, pc[0]);
                    const uint8_t ps = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, pc[1]);
                    pc += 2;
                    if (pd >= 16u || ps >= 16u) { ctx.error = true; break; }
                    emit_slli(&ctx, pd, ps, 16);
                    emit_srai(&ctx, pd, pd, 16);
                    break;
                }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Load value from v_regs[rs].i32, truncate to 16-bit signed, store to v_regs[rd]
                // Result: rd = (int16_t)rs (sign-extended back to 32-bit for storage)

                // a8 = v_regs[rs].i32
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Truncate to 16-bit signed and sign-extend back to 32-bit
                // This is done by: (val << 16) >> 16 (arithmetic shift)
                emit_slli(&ctx, 8, 8, 16);
                emit_srai(&ctx, 8, 8, 16);

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Store type ESPB_TYPE_I16 (value 8) to v_regs[rd].type
                emit_movi_n(&ctx, 10, 8);  // ESPB_TYPE_I16 = 8
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x0F: { // END
                /*
                 * A normal JIT-to-JIT call returns through callee Value[0].
                 * The final SSA value can be spilled even when other values
                 * are still resident. Always publish the exact reaching v0
                 * definition here; the old !ssa_current_spill gate left a
                 * stale Value[0] for callers whenever any spill was active.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_insn_phys_maps &&
                    xtensa_nospill_map->ssa_insn_spill_slots) {
                    const uint8_t end_index =
                        xtensa_nospill_map->ssa_current_index;
                    /*
                     * END consumes the exact reaching SSA value for v0.
                     * The per-vreg map at map_off can still describe an older
                     * generation when v0 was redefined and spilled earlier.
                     * Use the ordered END operand mapping, not the legacy
                     * one-location-per-vreg compatibility view.
                     */
                    const uint8_t end_operand_count =
                        xtensa_nospill_map->ssa_insn_operand_count[end_index];
                    if (end_operand_count == 0u ||
                        xtensa_nospill_map->ssa_insn_operand_regs[end_index][0] != 0u) {
                        ESP_LOGE(TAG, "[SSA-END-REJECT] missing exact v0 operand func=%u index=%u count=%u",
                                 (unsigned)func_idx, (unsigned)end_index,
                                 (unsigned)end_operand_count);
                        ctx.error = true;
                        break;
                    }
                    const uint16_t result_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[end_index][0];
                    const size_t map_off =
                        (size_t)end_index * XTENSA_SSA_INSN_MAP_STRIDE +
                        XTENSA_SSA_INSN_OPERAND_OFFSET;
                    const uint8_t result_lo =
                        xtensa_nospill_map->ssa_insn_phys_maps[map_off];
                    const uint8_t result_hi =
                        xtensa_nospill_map->ssa_insn_phys_maps[map_off + 1u];
                    if (func_idx <= 6u) {
                        ESP_LOGI(TAG, "[SSA-END-MAP] func=%u bc=%u index=%u valid=%u spill=%u result=%u/%u result_slot=%u width=%u",
                                 (unsigned)func_idx, (unsigned)last_off,
                                 (unsigned)end_index,
                                 (unsigned)xtensa_nospill_map->ssa_current_valid,
                                 (unsigned)xtensa_nospill_map->ssa_current_spill,
                                 (unsigned)result_lo, (unsigned)result_hi,
                                 (unsigned)result_spill,
                                 (unsigned)function_return_width);
                    }
                    if (result_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                        const uint16_t spill_off =
                            (uint16_t)(64u + result_spill * 8u);
                        emit_l32i(&ctx, 2u, 1u, spill_off);
                        emit_s32i(&ctx, 2u, 6u, 0u);
                        if (function_return_width == 64u) {
                            emit_l32i(&ctx, 2u, 1u,
                                      (uint16_t)(spill_off + 4u));
                            emit_s32i(&ctx, 2u, 6u, 4u);
                        } else {
                            emit_movi_n(&ctx, 2u, 0u);
                            emit_s32i(&ctx, 2u, 6u, 4u);
                        }
                    } else if (result_lo != ESPB_XTENSA_SSA_NO_PHYS) {
                        emit_s32i(&ctx, result_lo, 6u, 0u);
                        if (function_return_width == 64u) {
                            if (result_hi == ESPB_XTENSA_SSA_NO_PHYS) {
                                ctx.error = true;
                            } else {
                                emit_s32i(&ctx, result_hi, 6u, 4u);
                            }
                        } else {
                            const uint8_t zero_reg =
                                xtensa_nospill_has_calls ? 8u : 2u;
                            emit_movi_n(&ctx, zero_reg, 0);
                            emit_s32i(&ctx, zero_reg, 6u, 4u);
                        }
                    } else {
                        ESP_LOGE(TAG, "[SSA-END-REJECT] missing final v0 location func=%u index=%u spill=%u",
                                 (unsigned)func_idx, (unsigned)end_index,
                                 (unsigned)result_spill);
                        ctx.error = true;
                    }
                }
                // END is a terminator for the *executed* path. We emit a jump to epilogue.
                // We must keep decoding subsequent bytes to resolve forward branch targets,
                // but execution must not fall through to the next opcode!
                
                // Record this END position for later - we'll patch it to jump to epilogue
                // For now, emit a placeholder j that we'll patch after we know epilogue location
                uint32_t end_j_pos = emit_j_placeholder(&ctx);
                
                // Store in fixups array with special marker (target_bc_off = code_size means epilogue)
                fixups[fixup_count++] = (XtensaBranchFixup){ 
                    .j_pos_native = end_j_pos, 
                    .target_bc_off = code_size  // Special: means "jump to epilogue"
                };
                
                break;
            }

            case 0x03: { // BR_IF reg(u8), offset(i16) -- branch if V_I32(reg) != 0
                // DEBUG: trace branch targets (helps verify loop back-edges)

                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t cond_reg = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                uint32_t source_bc = (uint32_t)last_off;
                int32_t target_bc_signed = (int32_t)source_bc + (int32_t)off16;
                if (target_bc_signed < 0 || target_bc_signed > (int32_t)code_size) {
                    ESP_LOGE(TAG, "BR_IF: bad target bc=%d (src=%u off=%d)", target_bc_signed, (unsigned)source_bc, (int)off16);
                    ctx.error = true;
                    break;
                }
                uint32_t target_bc = (uint32_t)target_bc_signed;
                // Prefer a whole-function NO_SPILL mapping; otherwise use the
                // existing block-local vreg cache and memory-backed fallback.
                uint8_t branch_reg = 8u;
                if (xtensa_nospill_fastpath) {
                    /*
                     * BR_IF consumes the exact SSA version selected for this
                     * instruction. The per-vreg view can name a different
                     * version at loop/merge boundaries, so prefer operand0's
                     * explicit per-instruction physical location.
                     */
                    const uint8_t mapped_cond = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, cond_reg);
                    if (mapped_cond != ESPB_XTENSA_SSA_NO_PHYS) {
                        branch_reg = mapped_cond;
                    } else {
                        emit_l32i(&ctx, 8, 6, (uint16_t)(cond_reg * 8u));
                        branch_reg = 8u;
                    }
                    if (branch_reg < 8u) {
                        /* BEQZ.N only encodes a8-a15; a8 is reserved for call-aware maps. */
                        emit_mov_n(&ctx, 8, branch_reg);
                        branch_reg = 8u;
                    }
                    if (branch_reg > 15u) {
                        ESP_LOGE(TAG, "BR_IF physical map missing func=%u bc=%u cond_vreg=%u phys=%u ssa_map=%u ssa_count=%u entry_phys=%u",
                                 (unsigned)func_idx, (unsigned)last_off,
                                 (unsigned)cond_reg, (unsigned)branch_reg,
                                 (unsigned)(xtensa_nospill_map->ssa_insn_phys_maps != NULL),
                                 (unsigned)xtensa_nospill_map->ssa_insn_count,
                                 (unsigned)xtensa_nospill_map->phys_lo[cond_reg]);
                        ctx.error = true;
                        break;
                    }
                } else {
                    int cond_slot;
                    XTENSA_VCACHE_FIND(cond_reg, cond_slot);
                    if (cond_slot >= 0) {
                        branch_reg = vcache[cond_slot].phys;
                        vcache_hits++;
                    } else {
                        emit_l32i(&ctx, 8, 6, (uint16_t)(cond_reg * 8));
                    }
                    XTENSA_VCACHE_FLUSH();
                }

                // Lower BR_IF using BEQZ.N (2-byte) + J:
                //   beqz.n branch_reg, L_after ; if cond==0 skip
                //   j <bytecode target>         ; taken when cond!=0
                // L_after:

                uint32_t beqz_pos = emit_beqz_n_reg_placeholder(&ctx, branch_reg);

                // The BEQZ skips this block when the branch is not taken.
                // Therefore the diagnostic helper observes only executed backward edges.
                // Emit jump to bytecode target (immediate if known else fixup)
                if (bc_to_native[target_bc] != XTENSA_BC_UNSET) {
                    uint32_t tgt_native = bc_to_native[target_bc];
                    bool backward = (tgt_native < (uint32_t)ctx.offset);
#if ESPB_JIT_TRACE_BACKEDGES
                    if (backward) emit_trace_backedge(&ctx, &litpool, source_bc, target_bc, 0x03);
#endif
                    emit_jump_to_target(&ctx, &litpool, tgt_native, backward);
                } else {
                    uint32_t j_pos = emit_j_placeholder(&ctx);
                    JIT_LOGW(TAG, "BR_IF fixup: bc_off=%u off16=%d -> target_bc=%u", (unsigned)source_bc, (int)off16, (unsigned)target_bc);
                    fixups[fixup_count++] = (XtensaBranchFixup){ .j_pos_native = j_pos, .target_bc_off = target_bc };
                }

                // IMPORTANT: Align to 4 bytes BEFORE computing after_pos!
                // beqz.n will jump to after_pos, so it must be properly aligned
                // for the next instruction. Without this, beqz.n may jump to an
                // unaligned address causing IllegalInstruction crash.
                emit_align4_with_nops(&ctx);
                
                uint32_t after_pos = (uint32_t)ctx.offset;

                // Flush any pending bytes before patching (RMW on EXEC memory)
                emit_flush_words(&ctx);

                // Patch local beqz -> after_pos
                {
                    uint32_t pc_after = beqz_pos + 2u;
                    int32_t delta = (int32_t)after_pos - (int32_t)pc_after;
                    
                    // Verify delta is within BEQZ.N range (0..33 bytes, imm = delta-2, 0..31)
                    if (delta < 2 || delta > 33) {
                        ESP_LOGE(TAG, "BR_IF: beqz.n delta out of range: %d (beqz_pos=%u after_pos=%u)",
                                 (int)delta, (unsigned)beqz_pos, (unsigned)after_pos);
                        ctx.error = true;
                        break;
                    }
                    
                    patch_beqz_n_reg_at(ctx.buffer, beqz_pos, branch_reg, delta);
                }

                break;
            }

            case 0x02: { // BR offset(i16) -- unconditional branch
                // DEBUG: trace branch targets (helps verify loop back-edges)

                if (pc + 2 > end) { ctx.error = true; break; }
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                if (xtensa_nospill_fastpath && xtensa_nospill_map->loop.enabled &&
                    (last_off == xtensa_nospill_map->loop.backedge_off ||
                     last_off == xtensa_nospill_map->loop.exit_stub_off)) {
                    break;
                }

                // IMPORTANT: BR offset is relative to the start of the BR instruction (opcode byte),
                // like in the interpreter and jit_riscv:
                //   source_bc = (pc_after_imm - 3)
                //   target_bc = source_bc + off16
                uint32_t source_bc = (uint32_t)last_off;
                int32_t target_bc_signed = (int32_t)source_bc + (int32_t)off16;
                if (target_bc_signed < 0 || target_bc_signed > (int32_t)code_size) {
                    ESP_LOGE(TAG, "BR: bad target bc=%d (src=%u off=%d)", target_bc_signed, (unsigned)source_bc, (int)off16);
                    ctx.error = true;
                    break;
                }
                uint32_t target_bc = (uint32_t)target_bc_signed;
                // If target already emitted -> immediate jump (possibly backward)
                if (bc_to_native[target_bc] != XTENSA_BC_UNSET) {
                    uint32_t target_native = bc_to_native[target_bc];
                    bool backward = (target_native < (uint32_t)ctx.offset);
#if ESPB_JIT_TRACE_BACKEDGES
                    if (backward) emit_trace_backedge(&ctx, &litpool, source_bc, target_bc, 0x02);
#endif
                    emit_jump_to_target(&ctx, &litpool, target_native, backward);
                } else {
                    // Forward branch: emit placeholder and patch later
                    uint32_t j_pos = emit_j_placeholder(&ctx);
                    JIT_LOGW(TAG, "BR fixup: bc_off=%u off16=%d -> target_bc=%u", (unsigned)source_bc, (int)off16, (unsigned)target_bc);
                    fixups[fixup_count++] = (XtensaBranchFixup){ .j_pos_native = j_pos, .target_bc_off = target_bc };
                }

                // BR is a terminator in bytecode, but for linear codegen we keep scanning
                // to ensure all forward targets are emitted and fixups can be resolved.
                break;
            }

            case 0x04: { // BR_TABLE - indirect branch (switch-case)
                // Format: [0x04] [Ridx:u8] [num_targets:u16] [target_offsets:i16 * num_targets] [default_offset:i16]
                if (pc + 1 + 2 > end) {
                    ESP_LOGE(TAG, "BR_TABLE: truncated header");
                    ctx.error = true;
                    break;
                }
                uint8_t ridx = *pc++;
                uint16_t num_targets;
                memcpy(&num_targets, pc, 2);
                pc += 2;

                // Check we have enough data for targets and default
                if (pc + num_targets * 2 + 2 > end) {
                    ESP_LOGE(TAG, "BR_TABLE: truncated targets");
                    ctx.error = true;
                    break;
                }

                // Read target offsets (relative to start of this instruction)
                const uint8_t* targets_ptr = pc;
                pc += num_targets * 2;

                int16_t default_off;
                memcpy(&default_off, pc, 2);
                pc += 2;

                // BR_TABLE is a switch-like control-flow op. Keep logging minimal by default.
#if ESPB_JIT_DEBUG_OPTOCODES
                ESP_LOGI(TAG, "BR_TABLE ridx=%u num_targets=%u default_off=%d src_bc=%u",
                         ridx, num_targets, (int)default_off, (unsigned)(pc - code));
#endif

                // Load index value from v_regs[ridx] into a10 (not a8, because emit_load_imm32 uses a8 internally)
                // v_regs base is in a11, but it may have been clobbered by previous helper calls
                // Restore a11 from stack [a1+8] where v_regs was saved in prologue
                // a6 keeps the v_regs base for the entire generated function, including loop back-edges.
                // Restore a11 for following opcodes that use it as their memory base.
                
                uint16_t ridx_off = (uint16_t)(ridx * 8);
                emit_l32i(&ctx, 10, 6, ridx_off); // a10 = v_regs[ridx].lo (a11 = v_regs base)

                // IMPORTANT: In the interpreter, target_offset is applied AFTER reading the entire BR_TABLE instruction.
                // So source_bc should be the bytecode offset AFTER the BR_TABLE, which is current pc position.
                uint32_t source_bc = (uint32_t)(pc - code);

                if (num_targets == 0) {
                    // No targets, always jump to default
                    int32_t default_target_signed = (int32_t)source_bc + (int32_t)default_off;
                    uint32_t default_target = (uint32_t)default_target_signed;
                    
                    if (bc_to_native[default_target] != XTENSA_BC_UNSET) {
                        uint32_t target_native = bc_to_native[default_target];
                        bool backward = (target_native < (uint32_t)ctx.offset);
                        emit_jump_to_target(&ctx, &litpool, target_native, backward);
                    } else {
                        uint32_t j_pos = emit_j_placeholder(&ctx);
                        fixups[fixup_count++] = (XtensaBranchFixup){ .j_pos_native = j_pos, .target_bc_off = default_target };
                    }
                } else {
                    // Generate comparison chain for each case
                    // For each case i:
                    //   load i into a9
                    //   BNE a8, a9, skip  (if index != i, skip J)
                    //   J target[i]
                    // skip:
                    // ...
                    // J default

                    for (uint16_t i = 0; i < num_targets; i++) {
                        int16_t tgt_off;
                        memcpy(&tgt_off, targets_ptr + i * 2, 2);
                        int32_t target_bc_signed = (int32_t)source_bc + (int32_t)tgt_off;
                        uint32_t target_bc_off = (uint32_t)target_bc_signed;

#if ESPB_JIT_DEBUG_OPTOCODES
                        ESP_LOGI(TAG, "BR_TABLE case %u: tgt_off=%d target_bc=%u native_off=%zu",
                                 i, (int)tgt_off, target_bc_off, ctx.offset);
#endif

                        // Load case index i into a9
                        emit_load_imm32(&ctx, &litpool, 9, (uint32_t)i);
                        
                        // Copy index from a10 to a8 for comparison (emit_load_imm32 may have clobbered a8)
                        emit_mov_n(&ctx, 8, 10);

                        // BNE a8, a9, skip (skip the J instruction if not equal)
                        // emit_bcc_a8_a9_placeholder returns position, 0x9 = BNE condition
                        uint32_t bne_pos = emit_bcc_a8_a9_placeholder(&ctx, 0x9);
#if ESPB_JIT_DEBUG_OPTOCODES
                        ESP_LOGI(TAG, "BR_TABLE case %u: BNE at %u", i, bne_pos);
#endif

                        // Emit J to target[i]
                        if (bc_to_native[target_bc_off] != XTENSA_BC_UNSET) {
                            uint32_t target_native = bc_to_native[target_bc_off];
                            bool backward = (target_native < (uint32_t)ctx.offset);
#if ESPB_JIT_DEBUG_OPTOCODES
                            ESP_LOGI(TAG, "BR_TABLE case %u: J (backward=%d) to native=%u at %zu",
                                     i, backward, target_native, ctx.offset);
#endif
                            emit_jump_to_target(&ctx, &litpool, target_native, backward);
                        } else {
                            uint32_t j_pos = emit_j_placeholder(&ctx);
#if ESPB_JIT_DEBUG_OPTOCODES
                            ESP_LOGI(TAG, "BR_TABLE case %u: J placeholder at %u -> bc=%u", i, j_pos, target_bc_off);
#endif
                            fixups[fixup_count++] = (XtensaBranchFixup){ .j_pos_native = j_pos, .target_bc_off = target_bc_off };
                        }

                        // Patch BNE to skip the J instruction (skip to current position)
#if ESPB_JIT_DEBUG_OPTOCODES
                        ESP_LOGI(TAG, "BR_TABLE case %u: patch BNE at %u to skip to %zu", i, bne_pos, ctx.offset);
#endif
                        patch_bcc_a8_a9_at(ctx.buffer, bne_pos, (int32_t)ctx.offset);
                    }

                    // Fall through to default
                    int32_t default_target_signed = (int32_t)source_bc + (int32_t)default_off;
                    uint32_t default_target = (uint32_t)default_target_signed;
                    
#if ESPB_JIT_DEBUG_OPTOCODES
                    ESP_LOGI(TAG, "BR_TABLE default: target_bc=%u native_off=%zu", default_target, ctx.offset);
#endif
                    if (bc_to_native[default_target] != XTENSA_BC_UNSET) {
                        uint32_t target_native = bc_to_native[default_target];
                        bool backward = (target_native < (uint32_t)ctx.offset);
#if ESPB_JIT_DEBUG_OPTOCODES
                        ESP_LOGI(TAG, "BR_TABLE default: J (backward=%d) to native=%u", backward, target_native);
#endif
                        emit_jump_to_target(&ctx, &litpool, target_native, backward);
                    } else {
                        uint32_t j_pos = emit_j_placeholder(&ctx);
#if ESPB_JIT_DEBUG_OPTOCODES
                        ESP_LOGI(TAG, "BR_TABLE default: J placeholder at %u -> bc=%u", j_pos, default_target);
#endif
                        fixups[fixup_count++] = (XtensaBranchFixup){ .j_pos_native = j_pos, .target_bc_off = default_target };
                    }
                }
                
                // NOTE: No hex dump here. It caused crashes on real hardware and isn't useful in normal builds.
                // If you need BR_TABLE codegen diagnostics, enable ESPB_JIT_DEBUG_OPTOCODES and add targeted logs.

                break;
            }

            case 0x18: { // LDC.I32.IMM
                if (pc + 5 > end) {  // 1 byte rd + 4 bytes imm32
                    ESP_LOGE(TAG, "LDC.I32: truncated");
                    ctx.error = true;
                    break;
                }
                uint8_t rd = *pc++;
                uint32_t imm32;
                memcpy(&imm32, pc, 4);
                pc += 4;

                if (xtensa_nospill_fastpath && xtensa_nospill_map->loop.enabled &&
                    last_off == xtensa_nospill_map->loop.init_off) {
                    const uint8_t counter = xtensa_nospill_map->loop.counter_reg;
                    const uint8_t bound = xtensa_nospill_map->loop.bound_reg;
                    if (rd != counter ||
                        (int32_t)imm32 != (1 - (int32_t)xtensa_nospill_map->loop.count_adjust)) {
                        ctx.error = true;
                        break;
                    }
                    emit_addi(&ctx, xtensa_nospill_map->phys_lo[counter],
                              xtensa_nospill_map->phys_lo[bound],
                              xtensa_nospill_map->loop.count_adjust);
                    if (counter < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << counter)))
                        emit_movi_n(&ctx, xtensa_nospill_map->phys_hi[counter], 0);
                    break;
                }

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x18 LDC.I32 imm32=%u", (unsigned)last_off, (unsigned)imm32);
                }

                JIT_LOGD(TAG, "LDC.I32 rd=%u imm32=%u", rd, imm32);

                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd)) {
                    const uint8_t pd = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    if (pd < 16u) {
                        /*
                         * L32R writes directly to the assigned destination GPR.
                         * Do not route large literals through the legacy a8/vcache
                         * path: that path is not coherent with per-value SSA maps.
                         */
                        emit_load_imm32(&ctx, &litpool, pd, imm32);
                        if (rd < 8u &&
                            (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                // Load imm32 into a8, keeping it in vcache when the next op consumes it.
                emit_load_imm32(&ctx, &litpool, 8, imm32);
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            case 0x1C: { // LDC.PTR.IMM
                if (pc + 5 > end) {  // 1 byte rd + 4 bytes imm32
                    ESP_LOGE(TAG, "LDC.PTR: truncated");
                    ctx.error = true;
                    break;
                }
                uint8_t rd = *pc++;
                uint32_t imm32;
                memcpy(&imm32, pc, 4);
                pc += 4;

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x1C LDC.PTR imm32=%u", (unsigned)last_off, (unsigned)imm32);
                }

                JIT_LOGD(TAG, "LDC.PTR rd=%u imm32=0x%08X", rd, imm32);

                // Load imm32 into a8, then store to v_regs[rd]
                emit_load_imm32(&ctx, &litpool, 8, imm32);
                emit_store_vreg(&ctx, 8, rd);
                break;
            }

            case 0x19: { // LDC.I64.IMM
                if (pc + 9 > end) {  // 1 byte rd + 8 bytes imm64
                    ESP_LOGE(TAG, "LDC.I64: truncated");
                    ctx.error = true;
                    break;
                }
                uint8_t rd = *pc++;
                uint64_t imm64;
                memcpy(&imm64, pc, 8);
                pc += 8;

                // Value is 8 bytes (union). We store imm64 as two 32-bit words.
                uint32_t lo = (uint32_t)(imm64 & 0xFFFFFFFFu);
                uint32_t hi = (uint32_t)((imm64 >> 32) & 0xFFFFFFFFu);

                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd)) {
                    const uint8_t pd_lo = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, true, rd);
                    if (pd_lo < 16u && pd_hi < 16u) {
                        emit_load_imm32(&ctx, &litpool, pd_lo, lo);
                        emit_load_imm32(&ctx, &litpool, pd_hi, hi);
                        break;
                    }
                }

                uint16_t off = (uint16_t)(rd * 8);

                // store low 32
                emit_load_u32_to_a8(&ctx, &litpool, lo);
                emit_s32i(&ctx, 8, 6, off);

                // store high 32
                emit_load_u32_to_a8(&ctx, &litpool, hi);
                emit_s32i(&ctx, 8, 6, (uint16_t)(off + 4));

                break;
            }

            case 0x10: // MOV.I8 - copies low 32 bits, same as generic MOV for JIT
            case 0x11: // MOV.I16 - copies full 64-bit Value
            case 0x12: // MOV.I32 / MOV (generic)
            case 0x13: // MOV.64 - same as MOV.I32, copies full 64-bit Value
            {
                // IMPORTANT: copy the full Value (8 bytes), not only low 32 bits.
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs)) {
                    /*
                     * The per-instruction SSA allocator may relocate either
                     * side of a MOV independently of the bytecode-register
                     * family map. Use this instruction's exact operand/result
                     * locations; the family phys_lo[] view is not authoritative
                     * on the native SSA path.
                     */
                    const uint8_t pd_lo = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, true, rd);
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, rs);
                    const uint8_t ps_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, true, rs);
                    const uint8_t index = xtensa_nospill_map->ssa_current_index;
                    /*
                     * The source high-word liveness may include a 32-bit
                     * Value's type tag. Only the destination's logical width
                     * determines whether this MOV needs a second native GPR.
                     * MOV.64 is explicitly pair-valued even if its destination
                     * vreg is outside the legacy low-register masks.
                     */
                    const bool copy_hi = op == 0x13u ||
                        (index < xtensa_nospill_map->ssa_insn_count &&
                         xtensa_nospill_map->ssa_insn_result_widths[index][0] == 64u);
                    const bool source_hi =
                        index < xtensa_nospill_map->ssa_insn_count &&
                        xtensa_nospill_map->ssa_insn_operand_widths[index][0] == 64u;
                    if (pd_lo >= 16u || ps_lo >= 16u ||
                        (copy_hi && (pd_hi >= 16u || (source_hi && ps_hi >= 16u)))) {
                        const uint8_t op_width =
                            index < xtensa_nospill_map->ssa_insn_count
                                ? xtensa_nospill_map->ssa_insn_operand_widths[index][0] : 0u;
                        const uint8_t result_width =
                            index < xtensa_nospill_map->ssa_insn_count
                                ? xtensa_nospill_map->ssa_insn_result_widths[index][0] : 0u;
                        const uint16_t spill_slot =
                            (xtensa_nospill_map->ssa_insn_spill_slots &&
                             index < xtensa_nospill_map->ssa_insn_count)
                                ? xtensa_nospill_map->ssa_insn_spill_slots[(size_t)index * 64u + rd]
                                : ESPB_XTENSA_SSA_NO_SPILL;
                        ESP_LOGE(TAG, "[SSA-MOV-REJECT] func=%u bc=%u insn=%u rd=%u rs=%u width64=%u widths=%u/%u regs=%u/%u map=%u/%u <- %u/%u spill=%u current_spill=%u",
                                 (unsigned)func_idx, (unsigned)last_off,
                                 (unsigned)index, (unsigned)rd, (unsigned)rs,
                                 (unsigned)copy_hi, (unsigned)op_width,
                                 (unsigned)result_width,
                                 (unsigned)xtensa_nospill_map->ssa_insn_operand_regs[index][0],
                                 (unsigned)xtensa_nospill_map->ssa_insn_result_regs[index][0],
                                 (unsigned)pd_lo, (unsigned)pd_hi,
                                 (unsigned)ps_lo, (unsigned)ps_hi,
                                 (unsigned)spill_slot,
                                 (unsigned)xtensa_nospill_map->ssa_current_spill);
                        ctx.error = true;
                    } else {
                        if (pd_lo != ps_lo) emit_mov_n(&ctx, pd_lo, ps_lo);
                        if (copy_hi) {
                            if (source_hi) {
                                if (pd_hi != ps_hi) emit_mov_n(&ctx, pd_hi, ps_hi);
                            } else {
                                emit_movi_n(&ctx, pd_hi, 0);
                            }
                        }
                    }
                    break;
                }

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x12 MOV rs=%u", (unsigned)last_off, (unsigned)rs);
                }

                uint16_t rs_off = (uint16_t)(rs * 8);
                uint16_t rd_off = (uint16_t)(rd * 8);

                // MOV from a register to itself is a true no-op: the full
                // 64-bit Value (including its type tag) is already in place.
                // Avoid four generated memory operations in this common case.
                if (rd != rs) {
                    // low 32
                    emit_l32i(&ctx, 8, 6, rs_off);
                    emit_s32i(&ctx, 8, 6, rd_off);

                    // high 32
                    emit_l32i(&ctx, 8, 6, (uint16_t)(rs_off + 4));
                    emit_s32i(&ctx, 8, 6, (uint16_t)(rd_off + 4));
                }
                break;
            }

            // ========== Arithmetic Operations I32 (0x20-0x27) ==========
            case 0x20: // ADD.I32 Rd, Rs1, Rs2
            case 0x21: // SUB.I32 Rd, Rs1, Rs2
            case 0x22: // MUL.I32 Rd, Rs1, Rs2
            case 0x23: // DIVS.I32 Rd, Rs1, Rs2 (signed division)
            case 0x24: // REMS.I32 Rd, Rs1, Rs2 (signed remainder)
            case 0x26: // DIVU.I32 Rd, Rs1, Rs2 (unsigned division)
            case 0x27: // REMU.I32 Rd, Rs1, Rs2 (unsigned remainder)
            {
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, rs1) && xtensa_nospill_reg_valid(xtensa_nospill_map, rs2) &&
                    (op == 0x20 || op == 0x21 || op == 0x22)) {
                    const uint8_t pd =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p2 =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2);
                    /*
                     * ADD.N encodes only a8-a15. The SSA allocator also uses
                     * a3-a7; emitting the narrow form for those physical
                     * registers silently generates a different instruction.
                     * Route those ADDs through the exact-operand bridge, whose
                     * fixed a8/a9 lowering is valid for every allocation.
                     */
                    bool direct_emitted = false;
                    if (op == 0x20 &&
                        pd >= 8u && pd <= 15u &&
                        p1 >= 8u && p1 <= 15u &&
                        p2 >= 8u && p2 <= 15u) {
                        // ADD.N supports a8-a15; destination in byte1 bits [7:4]
                        // (the r field): byte0 = (src2 << 4) | 0xA,
                        // byte1 = (dst << 4) | src1.
                        emit_u8(&ctx, (uint8_t)((p2 << 4) | 0x0Au));
                        emit_u8(&ctx, (uint8_t)((pd << 4) | p1));
                        direct_emitted = true;
                    } else if (op != 0x20) {
                        const uint8_t op2 = op == 0x21 ? 0xC0 : 0x82;
                        /*
                         * Xtensa SUB/MULL RRR encoding:
                         * byte0 = (source2 << 4) | op0
                         * byte1 = (destination << 4) | source1
                         * Keep the destination in the high nibble of byte1.
                         */
                        emit_u8(&ctx, (uint8_t)(p2 << 4));
                        emit_u8(&ctx, (uint8_t)((pd << 4) | p1));
                        emit_u8(&ctx, op2);
                        direct_emitted = true;
                    }
                    if (direct_emitted) {
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                            else ctx.error = true;
                        }
                        break;
                    }
                }

                /*
                 * Helper arithmetic is a Value[] boundary, but the explicit
                 * operands must come from their exact SSA generations. The
                 * compatibility vreg slot can describe an older definition
                 * after a spill or same-vreg redefinition.
                 */
                bool ssa_helper_operands = false;
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] >= 2u &&
                    xtensa_nospill_map->ssa_insn_operand_regs[
                        xtensa_nospill_map->ssa_current_index][0] == rs1 &&
                    xtensa_nospill_map->ssa_insn_operand_regs[
                        xtensa_nospill_map->ssa_current_index][1] == rs2) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    ssa_helper_operands =
                        xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, si, 0u, 8u, 0xFFu) &&
                        xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, si, 1u, 9u, 0xFFu);
                }
                if (!ssa_helper_operands) {
                    XTENSA_VCACHE_LOAD(rs1, 8);
                    if (rs1 == rs2) emit_mov_n(&ctx, 9, 8);
                    else XTENSA_VCACHE_LOAD(rs2, 9);
                }
                
                switch (op) {
                    case 0x20: // ADD.I32: a8 = a8 + a9
                        // add.n a8, a8, a9: destination in byte1 bits [7:4] (r).
                        // t = 9, s = 8, r = 8 => bytes 9A 88 => halfword 0x889A.
                        emit_u16(&ctx, 0x889A);  // add.n a8, a8, a9
                        break;
                        
                    case 0x21: // SUB.I32: a8 = a8 - a9
                        // sub ar, as, at: 3 bytes
                        // Verified by objdump: sub a8, a8, a9 => c08890
                        // As 24-bit in LE memory: bytes 90 88 C0
                        // Format: op2=0xC (sub), encoded as:
                        //   byte0 = (at << 4) | 0x00 = (9 << 4) | 0 = 0x90
                        //   byte1 = (as << 4) | ar = (8 << 4) | 8 = 0x88
                        //   byte2 = (op2 << 4) | 0x00 = (0xC << 4) | 0 = 0xC0
                        emit_u8(&ctx, 0x90);  // (at << 4) | 0
                        emit_u8(&ctx, 0x88);  // (as << 4) | ar
                        emit_u8(&ctx, 0xC0);  // (op2 << 4) | 0
                        break;
                        
                    case 0x22: // MUL.I32: a8 = a8 * a9
                        // mull ar, as, at: multiply low 32 bits
                        // Verified by objdump: mull a8, a8, a9 => 828890
                        // As 24-bit in LE memory: bytes 90 88 82
                        // Format: op2=0x8 (mull), encoded as:
                        //   byte0 = (at << 4) | 0x00 = (9 << 4) | 0 = 0x90
                        //   byte1 = (as << 4) | ar = (8 << 4) | 8 = 0x88
                        //   byte2 = (op2 << 4) | 0x02 = (0x8 << 4) | 2 = 0x82
                        emit_u8(&ctx, 0x90);  // (at << 4) | 0
                        emit_u8(&ctx, 0x88);  // (as << 4) | ar
                        emit_u8(&ctx, 0x82);  // (op2 << 4) | 2
                        break;
                        
                    case 0x23: // DIVS.I32 - signed division (no native Xtensa instruction)
                    case 0x24: // REMS.I32 - signed remainder
                    case 0x26: // DIVU.I32 - unsigned division
                    case 0x27: // REMU.I32 - unsigned remainder
                    {
                        // Xtensa doesn't have native division - call helper via windowed ABI
                        // Helper signature: uint32_t helper(uint32_t a, uint32_t b)
                        // Windowed ABI: callee a2, a3 <= caller a10, a11
                        
                        // Save v_regs pointer (a11) across windowed call.
                        // With CALLX8 window rotation, caller a6 becomes callee a14 (callee-saved), so it's safe.
                        
                        /*
                         * Legacy lowering expects its operands in a8/a9.
                         * Under the per-value SSA allocator the reaching
                         * definitions may live in any physical GPR, while
                         * their compatibility vreg copies can be stale.
                         * Stage the exact SSA operands into the helper scratch
                         * registers before forming the windowed-call arguments.
                         * a8 is reserved by the SSA pool at call boundaries,
                         * so these two moves cannot destroy another live value.
                         */
                        if (xtensa_nospill_fastpath &&
                            xtensa_nospill_map->ssa_current_valid) {
                            const uint8_t p0 = xtensa_ssa_operand_phys(
                                xtensa_nospill_map, 0u, false, rs1);
                            const uint8_t p1 = xtensa_ssa_operand_phys(
                                xtensa_nospill_map, 1u, false, rs2);
                            if (p0 < 16u && p0 != 8u)
                                emit_mov_n(&ctx, 8u, p0);
                            if (p1 < 16u && p1 != 9u)
                                emit_mov_n(&ctx, 9u, p1);
                        }
                        // Helper ABI arguments are passed in caller a10/a11.
                        emit_mov_n(&ctx, 10, 8);  // a10 = dividend
                        emit_mov_n(&ctx, 11, 9);  // a11 = divisor
                        
                        void* helper = NULL;
                        switch (op) {
                            case 0x23: helper = (void*)&jit_helper_divs32; break;
                            case 0x24: helper = (void*)&jit_helper_rems32; break;
                            case 0x26: helper = (void*)&jit_helper_divu32; break;
                            case 0x27: helper = (void*)&jit_helper_remu32; break;
                        }
                        
                        emit_call_helper(&ctx, &litpool, helper);
                        
                        // Result returned in a10, move to a8
                        emit_mov_n(&ctx, 8, 10);
                        
                        // Restore a11 after CALLX8 (a6 is pinned across the windowed call).
                        emit_mov_n(&ctx, 11, 6);
                        break;
                    }
                }
                
                if (op >= 0x20 && op <= 0x22) {
                    /*
                     * The compatibility ADD.N bridge computes in a8/a9.
                     * When it is selected for an SSA instruction because one
                     * assigned register is outside ADD.N's a8-a15 range, copy
                     * the result back to its allocated physical destination
                     * before updating the legacy vreg view.
                     */
                    if (xtensa_nospill_fastpath &&
                        xtensa_nospill_map->ssa_current_valid) {
                        const uint8_t pd = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, false, rd);
                        if (pd < 16u && pd != 8u)
                            emit_mov_n(&ctx, pd, 8u);
                    }
                    XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                    xtensa_ssa_publish_call_result_spill(
                        &ctx, xtensa_nospill_map, rd, 8u);
                    if (xtensa_nospill_fastpath &&
                        xtensa_nospill_map != NULL && rd < 8u &&
                        (xtensa_nospill_map->high_clear_mask &
                         (uint8_t)(1u << rd))) {
                        emit_movi_n(&ctx, 2u, 0);
                        emit_s32i(&ctx, 2u, 6,
                                  (uint16_t)(rd * 8u + 4u));
                    }
                } else {
                    /*
                     * Helper-backed I32 operations publish their compatibility
                     * Value[] result below, but the next native SSA instruction
                     * consumes the new generation from its assigned physical
                     * GPR. Bridge the helper return into that exact destination
                     * before storing the legacy vreg copy. Without this move,
                     * DIVS/REMS chains continue with the pre-helper SSA value.
                     */
                    if (xtensa_nospill_fastpath &&
                        xtensa_nospill_map->ssa_current_valid) {
                        const uint8_t pd = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, false, rd);
                        if (pd < 16u && pd != 8u)
                            emit_mov_n(&ctx, pd, 8u);
                    }
                    emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                    xtensa_ssa_publish_call_result_spill(
                        &ctx, xtensa_nospill_map, rd, 8u);
                }
                break;
            }

            // ========== Bitwise Operations I32 (0x28-0x2A, 0x2E) ==========
            case 0x28: // AND.I32 Rd, Rs1, Rs2
            case 0x29: // OR.I32 Rd, Rs1, Rs2
            case 0x2A: // XOR.I32 Rd, Rs1, Rs2
            {
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, rs1) && xtensa_nospill_reg_valid(xtensa_nospill_map, rs2)) {
                    /* Use the exact SSA locations for this instruction. A
                       bytecode vreg may have different physical locations at
                       different definitions/uses after linear-scan allocation. */
                    const uint8_t pd = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p2 = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 1u, false, rs2);
                    if (pd < 16u && p1 < 16u && p2 < 16u) {
                        const uint8_t op2 = op == 0x28 ? 0x10 : (op == 0x29 ? 0x20 : 0x30);
                        // AND/OR/XOR use the same Xtensa RRR register layout.
                        emit_u8(&ctx, (uint8_t)(p2 << 4));
                        emit_u8(&ctx, (uint8_t)((pd << 4) | p1));
                        emit_u8(&ctx, op2);
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                /*
                 * Spilled operands and results still execute in registers:
                 * the exact-operand bridge materializes both operands from
                 * their spill slots or physical registers into the reserved
                 * a8/a9 scratch pair and publishes the result straight to
                 * its spill slot or destination, with no Value[] traffic.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] >= 2u &&
                    xtensa_nospill_map->ssa_insn_operand_regs[
                        xtensa_nospill_map->ssa_current_index][0] == rs1 &&
                    xtensa_nospill_map->ssa_insn_operand_regs[
                        xtensa_nospill_map->ssa_current_index][1] == rs2) {
                    const uint8_t bridge_index =
                        xtensa_nospill_map->ssa_current_index;
                    if (xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, bridge_index,
                            0u, 8u, 0xFFu) &&
                        xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, bridge_index,
                            1u, 9u, 0xFFu)) {
                        const uint8_t bridge_op2 =
                            op == 0x28u ? 0x10u : (op == 0x29u ? 0x20u : 0x30u);
                        const uint8_t pd = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, false, rd);
                        const uint8_t bridge_res = pd < 16u ? pd : 8u;
                        if (pd < 16u) {
                            /* Compute straight into the destination. */
                            emit_u8(&ctx, (uint8_t)(9u << 4));
                            emit_u8(&ctx, (uint8_t)((pd << 4) | 8u));
                            emit_u8(&ctx, bridge_op2);
                        } else {
                            /* Spilled result: compute in a8, publish slot. */
                            emit_u8(&ctx, (uint8_t)(9u << 4));
                            emit_u8(&ctx, (uint8_t)(0x88u));
                            emit_u8(&ctx, bridge_op2);
                        }
                        xtensa_ssa_publish_call_result_spill(
                            &ctx, xtensa_nospill_map, rd, bridge_res);
                        if (rd < 8u &&
                            (xtensa_nospill_map->high_clear_mask &
                             (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                // Resolve operands from the block-local vreg cache when possible.
                XTENSA_VCACHE_LOAD(rs1, 8);
                if (rs1 == rs2) emit_mov_n(&ctx, 9, 8);
                else XTENSA_VCACHE_LOAD(rs2, 9);
                
                // Xtensa bitwise instructions (3 bytes each):
                // Format: RST with op2 field
                // Verified encoding pattern from SUB (op2=0xC): sub a8, a8, a9 => bytes 90 88 C0
                //   byte0 = (at << 4) | 0x0 = (9 << 4) | 0 = 0x90
                //   byte1 = (as << 4) | ar = (8 << 4) | 8 = 0x88
                //   byte2 = (op2 << 4) | 0x0
                // AND: op2=0x1, OR: op2=0x2, XOR: op2=0x3
                switch (op) {
                    case 0x28: // AND.I32: a8 = a8 & a9
                        // and a8, a8, a9 => bytes 90 88 10
                        emit_u8(&ctx, 0x90);  // (at << 4) | 0
                        emit_u8(&ctx, 0x88);  // (as << 4) | ar
                        emit_u8(&ctx, 0x10);  // (op2 << 4) | 0 where op2=1
                        break;
                        
                    case 0x29: // OR.I32: a8 = a8 | a9
                        // or a8, a8, a9 => bytes 90 88 20
                        emit_u8(&ctx, 0x90);  // (at << 4) | 0
                        emit_u8(&ctx, 0x88);  // (as << 4) | ar
                        emit_u8(&ctx, 0x20);  // (op2 << 4) | 0 where op2=2
                        break;
                        
                    case 0x2A: // XOR.I32: a8 = a8 ^ a9
                        // xor a8, a8, a9 => bytes 90 88 30
                        emit_u8(&ctx, 0x90);  // (at << 4) | 0
                        emit_u8(&ctx, 0x88);  // (as << 4) | ar
                        emit_u8(&ctx, 0x30);  // (op2 << 4) | 0 where op2=3
                        break;
                }
                
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            case 0x2E: // NOT.I32 Rd, Rs (bitwise NOT, 2 operands)
            {
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                /*
                 * Native SSA remains authoritative even when either endpoint
                 * is spilled. Materialize only this operand, compute in a8,
                 * then publish only this definition; never enter legacy vcache.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t ps =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs);
                    const uint8_t pd =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint16_t src_slot =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint16_t dst_slot =
                        xtensa_nospill_map->ssa_insn_result_spills[si][0];
                    if (src_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                        emit_l32i(&ctx, 8u, 1u,
                                  (uint16_t)(64u + src_slot * 8u));
                    } else if (ps < 16u) {
                        emit_mov_n(&ctx, 8u, ps);
                    } else {
                        ctx.error = true;
                        break;
                    }
                    emit_movi_n(&ctx, 9u, -1);
                    emit_u8(&ctx, 0x90u);
                    emit_u8(&ctx, 0x88u);
                    emit_u8(&ctx, 0x30u);
                    if (dst_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                        const uint16_t dst_off =
                            (uint16_t)(64u + dst_slot * 8u);
                        emit_s32i(&ctx, 8u, 1u, dst_off);
                        emit_movi_n(&ctx, 9u, 0u);
                        emit_s32i(&ctx, 9u, 1u, (uint16_t)(dst_off + 4u));
                    } else if (pd < 16u) {
                        if (pd != 8u) emit_mov_n(&ctx, pd, 8u);
                        const uint8_t pd_hi =
                            xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                        if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0u);
                    } else {
                        ctx.error = true;
                    }
                    break;
                }

                XTENSA_VCACHE_LOAD(rs, 8);
                emit_movi(&ctx, 9, -1);
                emit_u8(&ctx, 0x90);
                emit_u8(&ctx, 0x88);
                emit_u8(&ctx, 0x30);
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            // ========== Shift Operations I32 (0x2B-0x2D) ==========
            case 0x2B: // SHL.I32 Rd, Rs1, Rs2 (shift left logical)
            case 0x2C: // SHRS.I32 Rd, Rs1, Rs2 (shift right arithmetic/signed)
            case 0x2D: // SHRU.I32 Rd, Rs1, Rs2 (shift right logical/unsigned)
            {
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                // Keep both operands and the result in their allocated CPU
                // registers. SSL/SSR consume the shift-count register directly.
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs1) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs2)) {
                    const uint8_t pd =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p2 =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2);
                    if (pd < 16u && p1 < 16u && p2 < 16u) {
                        // SSL encodes its source in the low nibble and uses
                        // function 1; SSR uses function 0.
                        emit_u8(&ctx, 0x00);
                        emit_u8(&ctx, (uint8_t)((op == 0x2B ? 0x10u : 0x00u) | p2));
                        emit_u8(&ctx, 0x40);
                        // SLL/SRA/SRL encode destination in the high nibble
                        // and source in the low nibble of the second byte.
                        emit_u8(&ctx, 0x00);
                        emit_u8(&ctx, (uint8_t)((pd << 4) | p1));
                        emit_u8(&ctx, op == 0x2B ? 0xA1u :
                                         (op == 0x2C ? 0xB1u : 0x91u));
                        if (rd < 8u &&
                            (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi =
                                xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                /*
                 * Spilled operands and results still execute in registers:
                 * stage both operands into the reserved a8/a9 scratch pair
                 * and reuse the a8-based SSL/SSR+SLL/SRA/SRL sequences, then
                 * publish the result straight to its slot or destination.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] >= 2u &&
                    xtensa_nospill_map->ssa_insn_operand_regs[
                        xtensa_nospill_map->ssa_current_index][0] == rs1 &&
                    xtensa_nospill_map->ssa_insn_operand_regs[
                        xtensa_nospill_map->ssa_current_index][1] == rs2) {
                    const uint8_t bridge_index =
                        xtensa_nospill_map->ssa_current_index;
                    if (xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, bridge_index,
                            0u, 8u, 0xFFu) &&
                        xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, bridge_index,
                            1u, 9u, 0xFFu)) {
                        switch (op) {
                            case 0x2B: /* SSL a9 + SLL a8 */
                                emit_u8(&ctx, 0x00);
                                emit_u8(&ctx, 0x19);
                                emit_u8(&ctx, 0x40);
                                emit_u8(&ctx, 0x00);
                                emit_u8(&ctx, 0x88);
                                emit_u8(&ctx, 0xA1);
                                break;
                            case 0x2C: /* SSR a9 + SRA a8 */
                                emit_u8(&ctx, 0x00);
                                emit_u8(&ctx, 0x09);
                                emit_u8(&ctx, 0x40);
                                emit_u8(&ctx, 0x80);
                                emit_u8(&ctx, 0x80);
                                emit_u8(&ctx, 0xB1);
                                break;
                            default: /* 0x2D: SSR a9 + SRL a8 */
                                emit_u8(&ctx, 0x00);
                                emit_u8(&ctx, 0x09);
                                emit_u8(&ctx, 0x40);
                                emit_u8(&ctx, 0x80);
                                emit_u8(&ctx, 0x80);
                                emit_u8(&ctx, 0x91);
                                break;
                        }
                        const uint8_t pd = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, false, rd);
                        if (pd < 16u && pd != 8u)
                            emit_mov_n(&ctx, pd, 8u);
                        xtensa_ssa_publish_call_result_spill(
                            &ctx, xtensa_nospill_map, rd,
                            pd < 16u ? pd : 8u);
                        if (rd < 8u &&
                            (xtensa_nospill_map->high_clear_mask &
                             (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                // Fallback: resolve shift operands from the block-local cache.
                XTENSA_VCACHE_LOAD(rs1, 8);
                if (rs1 == rs2) emit_mov_n(&ctx, 9, 8);
                else XTENSA_VCACHE_LOAD(rs2, 9);

                // Xtensa variable shift uses SSL/SSR followed by SLL/SRA/SRL.
                switch (op) {
                    case 0x2B: // SHL.I32
                        emit_u8(&ctx, 0x00);
                        emit_u8(&ctx, 0x19);
                        emit_u8(&ctx, 0x40);
                        emit_u8(&ctx, 0x00);
                        emit_u8(&ctx, 0x88);
                        emit_u8(&ctx, 0xA1);
                        break;
                    case 0x2C: // SHRS.I32
                        emit_u8(&ctx, 0x00);
                        emit_u8(&ctx, 0x09);
                        emit_u8(&ctx, 0x40);
                        emit_u8(&ctx, 0x80);
                        emit_u8(&ctx, 0x80);
                        emit_u8(&ctx, 0xB1);
                        break;
                    case 0x2D: // SHRU.I32
                        emit_u8(&ctx, 0x00);
                        emit_u8(&ctx, 0x09);
                        emit_u8(&ctx, 0x40);
                        emit_u8(&ctx, 0x80);
                        emit_u8(&ctx, 0x80);
                        emit_u8(&ctx, 0x91);
                        break;
                }

                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            // ========== Extension Operations (0x97-0x9B, 0x9D, 0xA1) ==========
            case 0x98: { // ZEXT.I8.I64 Rd, Rs (zero-extend 8->64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Load 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Zero-extend 8-bit to 32-bit using EXTUI: extract 8 bits
                emit_extui(&ctx, 8, 8, 0, 8);

                // Store low32 to v_regs[rd]
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Zero high32
                emit_movi_n(&ctx, 9, 0);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                break;
            }

            case 0x99: { // ZEXT.I16.I32 Rd, Rs (zero-extend 16->32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // Load 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));
                
                // Zero-extend 16-bit to 32-bit using EXTUI: extract 16 bits from position 0
                // EXTUI aR, aS, shift, width - extracts bits and zero-extends
                // Verified by objdump: extui a8, a8, 0, 16 => 8080f4 => bytes: 80 80 f4
                // Encoding for extui a8, a8, 0, 16:
                //   byte0 = (ar << 4) | 0x0 = 0x80
                //   byte1 = (as << 4) | (shift & 0xF) = 0x80
                //   byte2 = ((width-1) << 4) | 0x04 = 0xF4
                emit_u8(&ctx, 0x80);  // (a8 << 4) | 0
                emit_u8(&ctx, 0x80);  // (a8 << 4) | 0 (shift=0)
                emit_u8(&ctx, 0xF4);  // ((16-1) << 4) | 0x04
                
                // Store to v_regs[rd]
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                
                // Clear high 32 bits (type field) - store 0 for I32 type
                // Use a9 to avoid clobbering a8 (result)
                emit_movi_n(&ctx, 9, 0);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));
                
                break;
            }

            case 0x9D: { // SEXT.I8.I32 Rd, Rs (sign-extend 8->32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Load 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Sign-extend 8-bit to 32-bit: (val << 24) >> 24
                emit_slli(&ctx, 8, 8, 24);
                emit_srai(&ctx, 8, 8, 24);

                // Store to v_regs[rd]
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Set type = ESPB_TYPE_I32 (value 1)
                emit_movi_n(&ctx, 9, 1);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                break;
            }

            case 0x9C: { // SEXT.I8.I16 Rd, Rs (sign-extend 8->16)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Load 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Sign-extend 8-bit to 32-bit: (val << 24) >> 24
                emit_slli(&ctx, 8, 8, 24);
                emit_srai(&ctx, 8, 8, 24);

                // Store to v_regs[rd]
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Set type = ESPB_TYPE_I16 (value 2)
                emit_movi_n(&ctx, 9, 2);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                break;
            }

            case 0x9E: { // SEXT.I8.I64 Rd, Rs (sign-extend 8->64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Load 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Sign-extend 8-bit to 32-bit: (val << 24) >> 24
                emit_slli(&ctx, 8, 8, 24);
                emit_srai(&ctx, 8, 8, 24);

                // Store low 32 bits to v_regs[rd]
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Sign-extend into high 32 bits: srai a9, a8, 31
                emit_u8(&ctx, 0x80);  // (as=8 << 4) | 0
                emit_u8(&ctx, 0x9F);  // (at=9 << 4) | 0xF
                emit_u8(&ctx, 0x31);  // opcode with sa=31
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                break;
            }

            case 0x9F: { // SEXT.I16.I32 Rd, Rs (sign-extend 16->32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Load 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Sign-extend 16-bit to 32-bit: (val << 16) >> 16
                emit_slli(&ctx, 8, 8, 16);
                emit_srai(&ctx, 8, 8, 16);

                // Store to v_regs[rd]
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Set type = ESPB_TYPE_I32 (value 1)
                emit_movi_n(&ctx, 9, 1);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                break;
            }

            case 0xA0: { // SEXT.I16.I64 Rd, Rs (sign-extend 16->64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Load 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Sign-extend 16-bit to 32-bit: (val << 16) >> 16
                emit_slli(&ctx, 8, 8, 16);
                emit_srai(&ctx, 8, 8, 16);

                // Store low 32 bits
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Sign-extend into high 32 bits: srai a9, a8, 31
                emit_u8(&ctx, 0x80);  // (as=8 << 4) | 0
                emit_u8(&ctx, 0x9F);  // (at=9 << 4) | 0xF
                emit_u8(&ctx, 0x31);  // opcode with sa=31
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                break;
            }
            
            case 0x9B: { // ZEXT.I32.I64 Rd, Rs (zero-extend 32->64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                /*
                 * Native execution at a spill instruction for ZEXT.I32.I64:
                 * the resident 32-bit operand low word moves into the
                 * result location with a zeroed high half, straight to its
                 * spill slot or physical registers plus the Value[] mirror,
                 * so the operand stage-in and result stage-out round trip
                 * are skipped. The predicate verified the map shape; any
                 * mismatch here is a defect.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_ssa_native_spill_exec) {
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, rs);
                    const uint8_t t_lo = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t t_hi = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, true, rd);
                    if (ps_lo >= 16u || t_lo >= 16u || t_hi >= 16u) {
                        ESP_LOGE(TAG, "SSA-ZEXT64-SPILL-REJECT bc=%u rd=%u t=%u/%u ps=%u",
                                 (unsigned)last_off, (unsigned)rd,
                                 (unsigned)t_lo, (unsigned)t_hi,
                                 (unsigned)ps_lo);
                        ctx.error = true;
                        break;
                    }
                    if (t_lo != ps_lo) emit_mov_n(&ctx, t_lo, ps_lo);
                    emit_movi_n(&ctx, t_hi, 0);
                    emit_s32i(&ctx, t_lo, 6, (uint16_t)(rd * 8));
                    emit_s32i(&ctx, t_hi, 6, (uint16_t)(rd * 8 + 4));
                    break;
                }

                /*
                 * SSA contract: the operand's reaching generation may live in
                 * a physical register or an SSA spill slot, and the result
                 * must be published to the mapped result location. Stage the
                 * operand into Value[] first and republish the result after;
                 * otherwise consumers reading the mapped location (or the
                 * barrier bridge copying Value[]) observe stale data.
                 */
                const bool ssa_live_zext =
                    xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u;
                if (ssa_live_zext) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_operand_stage_in(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index, 0u);
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, rs)) {
                    const uint8_t pd_lo = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs);
                    if (pd_lo < 16u && pd_hi < 16u && ps_lo < 16u) {
                        if (pd_lo != ps_lo) emit_mov_n(&ctx, pd_lo, ps_lo);
                        emit_movi_n(&ctx, pd_hi, 0);
                        emit_l32i(&ctx, 6u, 1u, 36u);
                        emit_s32i(&ctx, pd_lo, 6u, (uint16_t)(rd * 8u));
                        emit_s32i(&ctx, pd_hi, 6u, (uint16_t)(rd * 8u + 4u));
                        if (ssa_live_zext) {
                            xtensa_ssa_result_stage_out(
                                &ctx, xtensa_nospill_map,
                                xtensa_nospill_map->ssa_current_index);
                        }
                        break;
                    }
                }

                // Load low 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Store to low 32 bits of v_regs[rd]
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Zero out high 32 bits of v_regs[rd]
                // Use movi.n a8, 0 then s32i
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8 + 4));

                if (ssa_live_zext) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_result_stage_out(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }

                break;
            }
            
            case 0xA1: { // SEXT.I32.I64 Rd, Rs (sign-extend 32->64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                const bool ssa_live_sext =
                    xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u;
                if (ssa_live_sext) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_operand_stage_in(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index, 0u);
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, rs)) {
                    const uint8_t pd_lo = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs);
                    if (pd_lo < 16u && pd_hi < 16u && ps_lo < 16u) {
                        emit_srai(&ctx, pd_hi, ps_lo, 31);
                        if (pd_lo != ps_lo) emit_mov_n(&ctx, pd_lo, ps_lo);
                        emit_l32i(&ctx, 6u, 1u, 36u);
                        emit_s32i(&ctx, pd_lo, 6u, (uint16_t)(rd * 8u));
                        emit_s32i(&ctx, pd_hi, 6u, (uint16_t)(rd * 8u + 4u));
                        if (ssa_live_sext) {
                            xtensa_ssa_result_stage_out(
                                &ctx, xtensa_nospill_map,
                                xtensa_nospill_map->ssa_current_index);
                        }
                        break;
                    }
                }

                // Load low 32 bits from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Store to low 32 bits of v_regs[rd]
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Sign-extend: high 32 bits = (low32 >> 31) ? 0xFFFFFFFF : 0
                // srai a9, a8, 31 (arithmetic shift right by 31 gives all sign bits)
                // Verified by objdump: srai a9, a8, 31 => 319f80 (bytes: 80 9F 31 in memory)
                // Format: byte0 = (as << 4) | 0x00, byte1 = (at << 4) | 0x0F, byte2 = 0x31
                // For srai a9, a8, 31: as=8, at=9, sa=31
                //   byte0 = (8 << 4) | 0x00 = 0x80
                //   byte1 = (9 << 4) | 0x0F = 0x9F
                //   byte2 = 0x31 (encodes sa=31 and opcode)
                emit_u8(&ctx, 0x80);  // (as << 4) | 0
                emit_u8(&ctx, 0x9F);  // (at << 4) | 0xF
                emit_u8(&ctx, 0x31);  // opcode with sa encoded

                // Store sign-extended value to high 32 bits
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                if (ssa_live_sext) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_result_stage_out(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }

                break;
            }

            // ========== LDC.F32.IMM (0x1A) ==========
            case 0x1A: { // LDC.F32.IMM Rd, imm32 (float bits)
                if (pc + 1 + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;

                // Read raw 32-bit immediate bits (little-endian). For F32 we store bits as-is.
                uint32_t imm32 = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                pc += 4;

                // Store to low 32 bits of v_regs[rd]
                emit_load_u32_to_a8(&ctx, &litpool, imm32);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                break;
            }

            // ========== LDC.F64.IMM (0x1B) ==========
            case 0x1B: { // LDC.F64.IMM Rd, imm64 (double constant)
                if (pc + 1 + 8 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                
                // Read 64-bit double value from bytecode (little-endian)
                uint32_t lo32 = pc[0] | (pc[1] << 8) | (pc[2] << 16) | (pc[3] << 24);
                uint32_t hi32 = pc[4] | (pc[5] << 8) | (pc[6] << 16) | (pc[7] << 24);
                pc += 8;
                
                // Load lo32 into a8 via literal pool and store to v_regs[rd].lo
                emit_load_u32_to_a8(&ctx, &litpool, lo32);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                
                // Load hi32 into a8 via literal pool and store to v_regs[rd].hi
                emit_load_u32_to_a8(&ctx, &litpool, hi32);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8 + 4));
                
                break;
            }

            // ========== F32 arithmetic (0x60-0x67) ==========
            case 0x60: // ADD.F32
            case 0x61: // SUB.F32
            case 0x62: // MUL.F32
            case 0x63: // DIV.F32
            case 0x64: // MIN.F32
            case 0x65: // MAX.F32
            {
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                void* helper = NULL;
                switch (op) {
                    case 0x60: helper = (void*)jit_helper_fadd_f32_bits; break;
                    case 0x61: helper = (void*)jit_helper_fsub_f32_bits; break;
                    case 0x62: helper = (void*)jit_helper_fmul_f32_bits; break;
                    case 0x63: helper = (void*)jit_helper_fdiv_f32_bits; break;
                    case 0x64: helper = (void*)jit_helper_fmin_f32_bits; break;
                    case 0x65: helper = (void*)jit_helper_fmax_f32_bits; break;
                    default: ctx.error = true; break;
                }
                if (!helper) { ctx.error = true; break; }

                // a10 = r1 bits, a11 = r2 bits
                emit_l32i(&ctx, 10, 6, (uint16_t)(r1 * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(r2 * 8));

                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)helper);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result (a10) to rd.lo and clear rd.hi
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x66: // ABS.F32
            case 0x67: // SQRT.F32
            {
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;

                void* helper = (op == 0x66) ? (void*)jit_helper_fabs_f32_bits : (void*)jit_helper_fsqrt_f32_bits;
                emit_l32i(&ctx, 10, 6, (uint16_t)(r1 * 8));

                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)helper);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            // ========== CVT Operations (0xAC-0xB5) ==========
            case 0xA5: { // FPROMOTE Rd, Rs (F32 -> F64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10 = raw f32 bits (low32)
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // call helper, returns uint64 bits in a10:a11
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_fpromote_f32_to_f64_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] using a6 as base
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xA4: { // FPROUND Rd, Rs (F64 -> F32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10:a11 = raw f64 bits
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8 + 4));

                // call helper, returns uint32 f32 bits in a10
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_fpround_f64_to_f32_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low32 and clear high32
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xA6: { // CVT.F32.U32 Rd, Rs (F32 -> U32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10 = raw f32 bits
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // call helper, returns uint32 u32 value in a10
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_f32_u32_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low32 and clear high32
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xA7: { // CVT.F32.U64 Rd, Rs (F32 -> U64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10 = raw f32 bits
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // call helper, returns uint64 u64 value in a10:a11
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_f32_u64_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low/high
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xA8: { // CVT.F64.U32 Rd, Rs (F64 -> U32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10:a11 = raw f64 bits
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8 + 4));

                // call helper, returns u32 in a10
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_f64_u32);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low32 and clear high32
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xA9: { // CVT.F64.U64 Rd, Rs (F64 -> U64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10:a11 = raw f64 bits
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8 + 4));

                // call helper, returns u64 in a10:a11
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_f64_u64);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low/high
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xAC: { // CVT.F64.I32 Rd, Rs (F64 -> I32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer across call

                // Load raw f64 bits into a10:a11
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8 + 4));

                // Call helper -> returns int32 in a10
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_f64_i32_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // Store result to rd.lo and sign-extend rd.hi
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_srai(&ctx, 11, 10, 31);
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // Restore v_regs
                break;
            }

            case 0xAD: { // CVT.F64.I64 Rd, Rs (F64 -> I64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer across call

                // Load raw f64 bits into a10:a11
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8 + 4));

                // Call helper -> returns int64 in a10:a11
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_f64_i64);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // Store result to rd.lo/rd.hi
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // Restore v_regs
                break;
            }

            case 0xAA: { // CVT.F32.I32 Rd, Rs (F32 -> I32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10 = raw f32 bits
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // call helper, returns int32 in a10
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_f32_i32_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low32 and sign-extend high32
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_srai(&ctx, 11, 10, 31);
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xAB: { // CVT.F32.I64 Rd, Rs (F32 -> I64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10 = raw f32 bits
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // call helper, returns int64 in a10:a11
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_f32_i64_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low/high
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xAE: { // CVT.U32.F32 Rd, Rs (U32 -> F32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer in a6 across windowed call

                // a10 = raw u32 value
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // call helper, returns uint32 f32 bits in a10
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_u32_f32_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low32 and clear high32
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xAF: { // CVT.U32.F64 Rd, Rs (U32 -> F64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer across call

                // a10 = raw u32 value
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // call helper, returns uint64 f64 bits in a10:a11
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_u32_f64_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // store result to v_regs[rd] low/high
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // restore v_regs pointer
                break;
            }

            case 0xB0: { // CVT.U64.F32 Rd, Rs (U64 -> F32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer across call

                // a10:a11 = raw u64 value
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8 + 4));

                // Call helper -> returns f32 bits in a10
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_u64_f32_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // Store result to rd.lo and clear rd.hi
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // Restore v_regs
                break;
            }

            case 0xB2: { // CVT.I32.F32 Rd, Rs (I32 -> F32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer across call

                // a10 = raw i32 value
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // Call helper -> returns f32 bits in a10
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_i32_f32_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // Store result to rd.lo and clear rd.hi
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // Restore v_regs
                break;
            }

            case 0xB3: { // CVT.I32.F64 Rd, Rs (I32 -> F64)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Save v_regs pointer across call

                // a10 = raw i32 value
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));

                // Call helper -> returns f64 bits in a10:a11
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_i32_f64_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // Store result to rd.lo/rd.hi
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;

                // Restore v_regs
                break;
            }
            
            // I64/U64 -> F32 conversions (result is 32-bit float)
            case 0xB4: // CVT.I64.F32 Rd, Rs (signed i64 -> f32)
            {
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // Save v_regs pointer (a11) to a6
                
                // Load rs (64-bit) into a10:a11
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));      // a10 = v_regs[rs].lo
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8 + 4));  // a11 = v_regs[rs].hi
                
                // Load helper address into a8 and call
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_cvt_i64_f32_bits);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);
                
                // Result is 32-bit in a10 only (F32)
                // Store only low 32 bits to rd, clear high 32 bits
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));       // v_regs[rd].lo = a10 (f32 bits)
                emit_movi(&ctx, 10, 0);                           // a10 = 0
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));   // v_regs[rd].hi = 0
                xtensa_ssa_vcache_wrote_value = true;
                
                // Restore v_regs pointer to a11
                break;
            }
            
            // I64/U64 -> F64 conversions (result is 64-bit double)
            case 0xB1: // CVT.U64.F64 Rd, Rs (unsigned u64 -> f64)
            case 0xB5: // CVT.I64.F64 Rd, Rs (signed i64 -> f64)
            {
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // Select helper function (returns uint64_t with double bits)
                void* helper = (op == 0xB1) ? (void*)jit_helper_cvt_u64_f64_bits 
                                            : (void*)jit_helper_cvt_i64_f64_bits;
                
                // Save v_regs pointer (a11) to a6
                
                // Load rs (64-bit) into a10:a11
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8));      // a10 = v_regs[rs].lo
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8 + 4));  // a11 = v_regs[rs].hi
                
                // Load helper address into a8 and call
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)helper);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);
                
                // Result is 64-bit in a10:a11
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));       // v_regs[rd].lo = a10
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));   // v_regs[rd].hi = a11
                xtensa_ssa_vcache_wrote_value = true;
                
                // Restore v_regs pointer to a11
                break;
            }

            // ========== I64 Arithmetic Operations (0x30-0x3F) ==========
            case 0x30: // ADD.I64 Rd, Rs1, Rs2
            case 0x31: // SUB.I64 Rd, Rs1, Rs2
            case 0x32: // MUL.I64 Rd, Rs1, Rs2
            case 0x33: // DIV.I64.S Rd, Rs1, Rs2 (signed)
            case 0x34: // REM.I64.S Rd, Rs1, Rs2 (signed)
            case 0x35: // DIV.I64.S (legacy opcode)
            case 0x36: // DIV.I64.U Rd, Rs1, Rs2 (unsigned)
            case 0x37: // REM.I64.U Rd, Rs1, Rs2 (unsigned)
            case 0x38: // AND.I64 Rd, Rs1, Rs2
            case 0x39: // OR.I64 Rd, Rs1, Rs2
            case 0x3A: // XOR.I64 Rd, Rs1, Rs2
            case 0x3B: // SHL.I64 Rd, Rs1, Rs2 (shift left)
            case 0x3C: // SHR.I64 Rd, Rs1, Rs2 (arithmetic shift right)
            case 0x3D: // USHR.I64 Rd, Rs1, Rs2 (logical shift right)
            case 0x3E: // NOT.I64 Rd, Rs
            {
                const uint32_t operand_bytes = (op == 0x3E) ? 2u : 3u;
                if ((uint32_t)(end - pc) < operand_bytes) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = (op == 0x3E) ? 0u : *pc++;

                /*
                 * Native execution at a spill instruction: when both operand
                 * pairs and the result pair are resident physical registers,
                 * the two RRR triplets run in place and both Value[] staging
                 * sides are skipped. No scratch register is needed: RRR is
                 * three-address, and no helper call is involved.
                 */
                if (xtensa_nospill_fastpath && (op == 0x38 || op == 0x39 || op == 0x3A) &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 1u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_lo =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t result_hi =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t p1_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p1_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1);
                    const uint8_t p2_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2);
                    const uint8_t p2_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, rs2);
                    if (result_lo < 16u && result_hi < 16u &&
                        p1_lo < 16u && p1_hi < 16u &&
                        p2_lo < 16u && p2_hi < 16u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][0] == rs1 &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][1] == rs2 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][1] == 64u &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 64u) {
                        if (op == 0x39) {
                            emit_or(&ctx, result_lo, p1_lo, p2_lo);
                            emit_or(&ctx, result_hi, p1_hi, p2_hi);
                        } else {
                            const uint8_t op2 = (op == 0x38) ? 0x10u : 0x30u;
                            emit_u8(&ctx, (uint8_t)((p2_lo << 4) | 0x00u));
                            emit_u8(&ctx, (uint8_t)((result_lo << 4) | p1_lo));
                            emit_u8(&ctx, op2);
                            emit_u8(&ctx, (uint8_t)((p2_hi << 4) | 0x00u));
                            emit_u8(&ctx, (uint8_t)((result_hi << 4) | p1_hi));
                            emit_u8(&ctx, op2);
                        }
                        emit_s32i(&ctx, result_lo, 6u,
                            (uint16_t)(rd * 8u));
                        emit_s32i(&ctx, result_hi, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        break;
                    }
                }

                /* XOR.I64 uses the same direct SSA lowering as AND/OR: the
                   per-half XOR triplets read both sources and write the
                   destination in one instruction, so coalesced destinations
                   alias safely. The allocator-side barrier for 0x3A is
                   lifted together with this path; the paired call-pressure
                   corpus in CI guards the regression that once justified it
                   (the recorded 08d1670a CI runs were green on both targets;
                   see the allocator-side comment above). */
                if (xtensa_nospill_fastpath && (op == 0x38 || op == 0x39 || op == 0x3A) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs1) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs2)) {
                    const uint8_t pd_lo =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t p1_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p1_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1);
                    const uint8_t p2_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2);
                    const uint8_t p2_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, rs2);
                    if (op == 0x39) {
                        emit_or(&ctx, pd_lo, p1_lo, p2_lo);
                        emit_or(&ctx, pd_hi, p1_hi, p2_hi);
                    } else {
                        const uint8_t op2 = (op == 0x38) ? 0x10u : 0x30u;
                        emit_u8(&ctx, (uint8_t)((p2_lo << 4) | 0x00u));
                        emit_u8(&ctx, (uint8_t)((pd_lo << 4) | p1_lo));
                        emit_u8(&ctx, op2);
                        emit_u8(&ctx, (uint8_t)((p2_hi << 4) | 0x00u));
                        emit_u8(&ctx, (uint8_t)((pd_hi << 4) | p1_hi));
                        emit_u8(&ctx, op2);
                    }
                    break;
                }

                /*
                 * Native ADD.I64 execution at a spill instruction: both
                 * operand pairs and the result pair are resident a8-a15
                 * registers, so the ADD.N carry sequence runs in place and
                 * both Value[] staging sides are skipped. a2 is an
                 * allocator-reserved scratch for this opcode.
                 */
                if (xtensa_nospill_fastpath && op == 0x30 &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 1u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_lo =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t result_hi =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t p1_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p1_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1);
                    const uint8_t p2_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2);
                    const uint8_t p2_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, rs2);
                    if (result_lo >= 8u && result_lo <= 15u &&
                        result_hi >= 8u && result_hi <= 15u &&
                        p1_lo >= 8u && p1_lo <= 15u &&
                        p1_hi >= 8u && p1_hi <= 15u &&
                        p2_lo >= 8u && p2_lo <= 15u &&
                        p2_hi >= 8u && p2_hi <= 15u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][0] == rs1 &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][1] == rs2 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][1] == 64u &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL &&
                        xtensa_nospill_map->ssa_insn_operand_spills[si][1] ==
                            ESPB_XTENSA_SSA_NO_SPILL &&
                        xtensa_nospill_map->ssa_insn_result_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL) {
                        uint8_t carry_src = p1_lo;
                        if (result_lo == p1_lo) {
                            emit_or(&ctx, 2, p1_lo, p1_lo);
                            carry_src = 2;
                        }
                        emit_add_n(&ctx, result_lo, p1_lo, p2_lo);
                        emit_add_n(&ctx, result_hi, p1_hi, p2_hi);
                        const uint32_t no_carry =
                            emit_bgeu_placeholder(&ctx, result_lo, carry_src);
                        emit_addi(&ctx, result_hi, result_hi, 1);
                        const uint32_t after_carry = no_carry + 6u;
                        if (ctx.offset != after_carry) {
                            ESP_LOGE(TAG, "ADD.I64 spill carry emission mismatch branch=%u offset=%u expected=%u",
                                     (unsigned)no_carry, (unsigned)ctx.offset,
                                     (unsigned)after_carry);
                            ctx.error = true;
                            break;
                        }
                        emit_flush_words(&ctx);
                        patch_bgeu_at(ctx.buffer, no_carry,
                                      (int32_t)after_carry);
                        emit_s32i(&ctx, result_lo, 6u,
                            (uint16_t)(rd * 8u));
                        emit_s32i(&ctx, result_hi, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        break;
                    }
                }

                if (xtensa_nospill_fastpath && op == 0x30 &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs1) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs2)) {
                    const uint8_t pd_lo =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t p1_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p1_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1);
                    const uint8_t p2_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2);
                    const uint8_t p2_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, rs2);
                    /*
                     * ADD.N is restricted to a8-a15. The allocator also uses
                     * a3-a7, so only use this inline carry sequence when every
                     * half-word is encodable by ADD.N. Otherwise the existing
                     * helper bridge below materializes exact SSA operands in
                     * Value[] and calls the ABI-safe I64 add helper.
                     */
                    if (pd_lo >= 8u && pd_lo <= 15u &&
                        pd_hi >= 8u && pd_hi <= 15u &&
                        p1_lo >= 8u && p1_lo <= 15u &&
                        p1_hi >= 8u && p1_hi <= 15u &&
                        p2_lo >= 8u && p2_lo <= 15u &&
                        p2_hi >= 8u && p2_hi <= 15u) {
                        // Keep the original first low word for carry detection.
                        // A scratch copy is needed only when the destination aliases it.
                        uint8_t carry_src = p1_lo;
                        if (pd_lo == p1_lo) {
                            emit_or(&ctx, 2, p1_lo, p1_lo); /* or a2,p1_lo,p1_lo */
                            carry_src = 2;
                        }
                        emit_add_n(&ctx, pd_lo, p1_lo, p2_lo);
                        emit_add_n(&ctx, pd_hi, p1_hi, p2_hi);
                        const uint32_t before_branch = (uint32_t)ctx.offset;
                        const bool error_before_branch = ctx.error;
                        const uint32_t no_carry = emit_bgeu_placeholder(&ctx, pd_lo, carry_src);
                        const uint32_t after_branch = (uint32_t)ctx.offset;
                        const bool error_after_branch = ctx.error;
                        emit_addi(&ctx, pd_hi, pd_hi, 1);
                        const uint32_t after_carry = no_carry + 6u;
                        if (ctx.offset != after_carry) {
                            ESP_LOGE(TAG, "ADD.I64 carry emission mismatch branch=%u before=%u after_branch=%u offset=%u expected=%u err=%u/%u fill=%u cap=%u regs=%u,%u,%u",
                                     (unsigned)no_carry, (unsigned)before_branch,
                                     (unsigned)after_branch, (unsigned)ctx.offset,
                                     (unsigned)after_carry, (unsigned)error_before_branch,
                                     (unsigned)error_after_branch, (unsigned)ctx.word_fill,
                                     (unsigned)ctx.capacity, (unsigned)pd_lo,
                                     (unsigned)pd_hi, (unsigned)carry_src);
                            ctx.error = true;
                            break;
                        }
                        emit_flush_words(&ctx);
                        patch_bgeu_at(ctx.buffer, no_carry, (int32_t)after_carry);
                        break;
                    }
                }

                /*
                 * Native NOT.I64 execution at a spill instruction: the
                 * operand pair reloads from its spill slot (or moves from
                 * its resident registers), the XOR pair runs in place and
                 * the resident result pair is published to Value[]. a9 is
                 * an allocator-reserved scratch for this opcode.
                 */
                if (xtensa_nospill_fastpath && op == 0x3E &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_lo =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t result_hi =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint16_t src_slot =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    if (result_lo < 16u && result_hi < 16u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][0] == rs1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_result_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL) {
                        if (src_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_lo, 1u,
                                      (uint16_t)(64u + src_slot * 8u));
                            emit_l32i(&ctx, result_hi, 1u,
                                      (uint16_t)(64u + src_slot * 8u + 4u));
                        } else {
                            const uint8_t ps_lo =
                                xtensa_ssa_operand_phys(
                                    xtensa_nospill_map, 0u, false, rs1);
                            const uint8_t ps_hi =
                                xtensa_ssa_operand_phys(
                                    xtensa_nospill_map, 0u, true, rs1);
                            if (ps_lo < 16u && ps_hi < 16u) {
                                if (ps_lo != result_lo)
                                    emit_mov_n(&ctx, result_lo, ps_lo);
                                if (ps_hi != result_hi)
                                    emit_mov_n(&ctx, result_hi, ps_hi);
                            } else {
                                ESP_LOGE(TAG, "SSA-NOT64-SPILL-REJECT func-staging operand not resident rs1=%u slot=%u ps_lo=%u ps_hi=%u",
                                         (unsigned)rs1, (unsigned)src_slot,
                                         (unsigned)ps_lo, (unsigned)ps_hi);
                                ctx.error = true;
                                break;
                            }
                        }
                        emit_movi_n(&ctx, 9u, -1);
                        emit_u8(&ctx, (uint8_t)(9u << 4));
                        emit_u8(&ctx, (uint8_t)((result_lo << 4) | result_lo));
                        emit_u8(&ctx, 0x30u);
                        emit_u8(&ctx, (uint8_t)(9u << 4));
                        emit_u8(&ctx, (uint8_t)((result_hi << 4) | result_hi));
                        emit_u8(&ctx, 0x30u);
                        emit_s32i(&ctx, result_lo, 6u,
                                  (uint16_t)(rd * 8u));
                        emit_s32i(&ctx, result_hi, 6u,
                                  (uint16_t)(rd * 8u + 4u));
                        break;
                    }
                }

                // NOT.I64 operates on the SSA pair directly; a9 is the
                // allocator-reserved constant scratch used by NOT.I32 too.
                if (op == 0x3E && xtensa_nospill_fastpath &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs1)) {
                    const uint8_t pd_lo =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t ps_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t ps_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1);
                    if (pd_lo < 16u && pd_hi < 16u &&
                        ps_lo < 16u && ps_hi < 16u) {
                        emit_movi_n(&ctx, 9u, -1);
                        emit_u8(&ctx, (uint8_t)(9u << 4));
                        emit_u8(&ctx, (uint8_t)((pd_lo << 4) | ps_lo));
                        emit_u8(&ctx, 0x30u);
                        emit_u8(&ctx, (uint8_t)(9u << 4));
                        emit_u8(&ctx, (uint8_t)((pd_hi << 4) | ps_hi));
                        emit_u8(&ctx, 0x30u);
                        break;
                    }
                }

                // Legacy fallback: inline NOT.I64 through v_regs.
                if (op == 0x3E) {
                    // Use a6 as base for v_regs

                    // Load src
                    emit_l32i(&ctx, 8, 6, (uint16_t)(rs1 * 8));
                    emit_l32i(&ctx, 9, 6, (uint16_t)(rs1 * 8 + 4));

                    // a10 = -1
                    emit_movi(&ctx, 10, -1);

                    // lo: xor a8, a8, a10
                    emit_u8(&ctx, (uint8_t)((10u << 4) | 0x00));
                    emit_u8(&ctx, 0x88);
                    emit_u8(&ctx, 0x30);

                    // hi: xor a9, a9, a10
                    emit_u8(&ctx, (uint8_t)((10u << 4) | 0x00));
                    emit_u8(&ctx, 0x99);
                    emit_u8(&ctx, 0x30);

                    // Store
                    emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                    emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                    // Restore v_regs pointer
                    break;
                }

                /*
                 * Native SUB.I64 execution at a spill instruction: both
                 * operand pairs and the result pair are resident, so the
                 * borrow sequence runs in place with the preserved low words
                 * in the reserved scratch registers a8/a9 and both Value[]
                 * staging sides are skipped.
                 */
                if (xtensa_nospill_fastpath && op == 0x31 &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 1u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_lo =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t result_hi =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t p1_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p1_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1);
                    const uint8_t p2_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2);
                    const uint8_t p2_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, rs2);
                    if (result_lo < 16u && result_hi < 16u &&
                        p1_lo < 16u && p1_hi < 16u &&
                        p2_lo < 16u && p2_hi < 16u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][0] == rs1 &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][1] == rs2 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][1] == 64u &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL &&
                        xtensa_nospill_map->ssa_insn_operand_spills[si][1] ==
                            ESPB_XTENSA_SSA_NO_SPILL &&
                        xtensa_nospill_map->ssa_insn_result_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL) {
                        emit_mov_n(&ctx, 8u, p1_lo);
                        emit_mov_n(&ctx, 9u, p2_lo);
                        emit_u8(&ctx, (uint8_t)((p2_lo << 4) | 0x00u));
                        emit_u8(&ctx, (uint8_t)((result_lo << 4) | p1_lo));
                        emit_u8(&ctx, 0xC0);
                        emit_u8(&ctx, (uint8_t)((p2_hi << 4) | 0x00u));
                        emit_u8(&ctx, (uint8_t)((result_hi << 4) | p1_hi));
                        emit_u8(&ctx, 0xC0);
                        const uint32_t no_borrow =
                            emit_bgeu_placeholder(&ctx, 8u, 9u);
                        emit_addi(&ctx, result_hi, result_hi, -1);
                        const uint32_t done = no_borrow + 6u;
                        if (ctx.offset != done) {
                            ESP_LOGE(TAG, "SUB.I64 spill borrow emission mismatch branch=%u offset=%u expected=%u",
                                     (unsigned)no_borrow, (unsigned)ctx.offset,
                                     (unsigned)done);
                            ctx.error = true;
                            break;
                        }
                        emit_flush_words(&ctx);
                        patch_bgeu_at(ctx.buffer, no_borrow, (int32_t)done);
                        emit_s32i(&ctx, result_lo, 6u,
                            (uint16_t)(rd * 8u));
                        emit_s32i(&ctx, result_hi, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        break;
                    }
                }

                if (xtensa_nospill_fastpath && op == 0x31 &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs1) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rs2)) {
                    const uint8_t pd_lo =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi =
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t p1_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p1_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, rs1);
                    const uint8_t p2_lo =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, rs2);
                    const uint8_t p2_hi =
                        xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, rs2);
                    // Preserve both low operands in scratch registers so
                    // in-place destinations cannot destroy the borrow inputs.
                    const uint8_t scratch_a = 8u;
                    const uint8_t scratch_b = 9u;
                    emit_mov_n(&ctx, scratch_a, p1_lo);
                    emit_mov_n(&ctx, scratch_b, p2_lo);
                    emit_u8(&ctx, (uint8_t)((p2_lo << 4) | 0x00u));
                    emit_u8(&ctx, (uint8_t)((pd_lo << 4) | p1_lo));
                    emit_u8(&ctx, 0xC0);
                    emit_u8(&ctx, (uint8_t)((p2_hi << 4) | 0x00u));
                    emit_u8(&ctx, (uint8_t)((pd_hi << 4) | p1_hi));
                    emit_u8(&ctx, 0xC0);
                    const uint32_t no_borrow = emit_bgeu_placeholder(&ctx, scratch_a, scratch_b);
                    emit_addi(&ctx, pd_hi, pd_hi, -1);
                    const uint32_t done = no_borrow + 6u;
                    if (ctx.offset != done) {
                        ESP_LOGE(TAG, "SUB.I64 borrow emission mismatch branch=%u offset=%u expected=%u",
                                 (unsigned)no_borrow, (unsigned)ctx.offset, (unsigned)done);
                        ctx.error = true;
                        break;
                    }
                    emit_flush_words(&ctx);
                    patch_bgeu_at(ctx.buffer, no_borrow, (int32_t)done);
                    break;
                }

                // Fast path: inline ADD.I64 (critical for Fibonacci hot loop)
                // OPTIMIZED: use a11 directly as v_regs base (no mov a6,a11 / mov a11,a6)
                if (op == 0x30) {
                    /*
                     * The SSA map describes operand and result locations per
                     * instruction. Materialize the exact operand locations in
                     * Value[] before the inline math and republish the result
                     * into its mapped physical pair afterwards; otherwise the
                     * next mapped read of rd consumes stale registers.
                     */
                    const bool ssa_live_add =
                        xtensa_nospill_fastpath &&
                        xtensa_nospill_map->ssa_current_valid;
                    if (ssa_live_add) {
                        emit_l32i(&ctx, 6u, 1u, 36u);
                        xtensa_ssa_operand_stage_in(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index, 0u);
                        xtensa_ssa_operand_stage_in(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index, 1u);
                    }
                    // Load operands directly from a11 (v_regs base):
                    // rs1 -> a8(lo), a9(hi)
                    // rs2 -> a10(lo), a12(hi)
                    emit_l32i(&ctx, 8,  6, (uint16_t)(rs1 * 8));
                    emit_l32i(&ctx, 9,  6, (uint16_t)(rs1 * 8 + 4));
                    emit_l32i(&ctx, 10, 6, (uint16_t)(rs2 * 8));
                    emit_l32i(&ctx, 12, 6, (uint16_t)(rs2 * 8 + 4));

                    // Preserve rs1.lo for carry check
                    emit_mov_n(&ctx, 13, 8); // a13 = rs1.lo

                    // lo = rs1.lo + rs2.lo
                    emit_add_n(&ctx, 8, 8, 10); // a8 = a8 + a10

                    // hi = rs1.hi + rs2.hi
                    emit_add_n(&ctx, 9, 9, 12); // a9 = a9 + a12

                    // if (lo >= old_lo) goto no_carry
                    uint32_t bgeu_pos = emit_bgeu_placeholder(&ctx, 8, 13);

                    // carry path: hi += 1
                    const uint32_t before_carry_addi = (uint32_t)ctx.offset;
                    const bool error_before_carry_addi = ctx.error;
                    emit_addi(&ctx, 9, 9, 1);

                    // no_carry label is exactly one 3-byte ADDI after the
                    // 3-byte BGEU placeholder; ctx.offset must agree.
                    uint32_t no_carry_target = bgeu_pos + 6u;
                    if (ctx.offset != no_carry_target) {
                        ESP_LOGE(TAG, "ADD.I64 fallback carry mismatch branch=%u before_addi=%u offset=%u expected=%u err=%u fill=%u cap=%u",
                                 (unsigned)bgeu_pos, (unsigned)before_carry_addi,
                                 (unsigned)ctx.offset, (unsigned)no_carry_target,
                                 (unsigned)error_before_carry_addi,
                                 (unsigned)ctx.word_fill, (unsigned)ctx.capacity);
                        ctx.error = true;
                        break;
                    }

                    // Store result directly via a11
                    emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                    emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                    // Patch branch (flush first)
                    emit_flush_words(&ctx);
                    patch_bgeu_at(ctx.buffer, bgeu_pos, (int32_t)no_carry_target);

                    if (ssa_live_add) {
                        emit_l32i(&ctx, 6u, 1u, 36u);
                        xtensa_ssa_result_stage_out(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index);
                    }

                    break;
                }

                // Fast path: inline SUB.I64 (used in math test)
                // OPTIMIZED: use a11 directly as v_regs base (no mov a6,a11 / mov a11,a6)
                if (op == 0x31) {
                    const bool ssa_live_sub =
                        xtensa_nospill_fastpath &&
                        xtensa_nospill_map->ssa_current_valid;
                    if (ssa_live_sub) {
                        emit_l32i(&ctx, 6u, 1u, 36u);
                        xtensa_ssa_operand_stage_in(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index, 0u);
                        xtensa_ssa_operand_stage_in(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index, 1u);
                    }
                    // Load operands directly from a11 (v_regs base):
                    // rs1 -> a8(lo), a9(hi)
                    // rs2 -> a10(lo), a12(hi)
                    emit_l32i(&ctx, 8,  6, (uint16_t)(rs1 * 8));
                    emit_l32i(&ctx, 9,  6, (uint16_t)(rs1 * 8 + 4));
                    emit_l32i(&ctx, 10, 6, (uint16_t)(rs2 * 8));
                    emit_l32i(&ctx, 12, 6, (uint16_t)(rs2 * 8 + 4));

                    // Preserve rs1.lo for borrow check
                    emit_mov_n(&ctx, 13, 8); // a13 = rs1.lo

                    // lo = rs1.lo - rs2.lo : sub a8, a8, a10
                    emit_u8(&ctx, (10u << 4) | 0x00); // 0xA0
                    emit_u8(&ctx, (8u << 4)  | 8u);   // 0x88
                    emit_u8(&ctx, 0xC0);

                    // hi = rs1.hi - rs2.hi : sub a9, a9, a12
                    emit_u8(&ctx, (12u << 4) | 0x00); // 0xC0
                    emit_u8(&ctx, (9u << 4)  | 9u);   // 0x99
                    emit_u8(&ctx, 0xC0);

                    // if (old_lo >= rs2.lo) goto no_borrow
                    uint32_t bgeu_pos = emit_bgeu_placeholder(&ctx, 13, 10);

                    // borrow path: hi -= 1
                    emit_addi(&ctx, 9, 9, -1);

                    // no_borrow label follows one 3-byte ADDI after BGEU.
                    uint32_t no_borrow_target = bgeu_pos + 6u;
                    if (ctx.offset != no_borrow_target) {
                        ESP_LOGE(TAG, "SUB.I64 borrow emission mismatch branch=%u offset=%u expected=%u",
                                 (unsigned)bgeu_pos, (unsigned)ctx.offset,
                                 (unsigned)no_borrow_target);
                        ctx.error = true;
                        break;
                    }

                    // Store result directly via a11
                    emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                    emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));

                    // Patch branch (flush first)
                    emit_flush_words(&ctx);
                    patch_bgeu_at(ctx.buffer, bgeu_pos, (int32_t)no_borrow_target);

                    if (ssa_live_sub) {
                        emit_l32i(&ctx, 6u, 1u, 36u);
                        xtensa_ssa_result_stage_out(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index);
                    }

                    break;
                }

                // Fast path: inline AND/OR/XOR.I64 (common in bitwise tests)
                // OPTIMIZED: use a11 directly as v_regs base
                if (op == 0x38 || op == 0x39 || op == 0x3A) {
                    const bool ssa_live_bitwise =
                        xtensa_nospill_fastpath &&
                        xtensa_nospill_map->ssa_current_valid;
                    if (ssa_live_bitwise) {
                        emit_l32i(&ctx, 6u, 1u, 36u);
                        xtensa_ssa_operand_stage_in(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index, 0u);
                        xtensa_ssa_operand_stage_in(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index, 1u);
                    }
                    // lo
                    emit_l32i(&ctx, 8, 6, (uint16_t)(rs1 * 8));      // a8 = rs1.lo
                    emit_l32i(&ctx, 9, 6, (uint16_t)(rs2 * 8));      // a9 = rs2.lo
                    if (op == 0x38) {
                        // and a8, a8, a9 => bytes 90 88 10
                        emit_u8(&ctx, 0x90);
                        emit_u8(&ctx, 0x88);
                        emit_u8(&ctx, 0x10);
                    } else if (op == 0x39) {
                        // or a8, a8, a9 => bytes 90 88 20
                        emit_u8(&ctx, 0x90);
                        emit_u8(&ctx, 0x88);
                        emit_u8(&ctx, 0x20);
                    } else {
                        // xor a8, a8, a9 => bytes 90 88 30
                        emit_u8(&ctx, 0x90);
                        emit_u8(&ctx, 0x88);
                        emit_u8(&ctx, 0x30);
                    }
                    emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                    // hi
                    emit_l32i(&ctx, 8, 6, (uint16_t)(rs1 * 8 + 4));  // a8 = rs1.hi
                    emit_l32i(&ctx, 9, 6, (uint16_t)(rs2 * 8 + 4));  // a9 = rs2.hi
                    if (op == 0x38) {
                        emit_u8(&ctx, 0x90);
                        emit_u8(&ctx, 0x88);
                        emit_u8(&ctx, 0x10);
                    } else if (op == 0x39) {
                        emit_u8(&ctx, 0x90);
                        emit_u8(&ctx, 0x88);
                        emit_u8(&ctx, 0x20);
                    } else {
                        emit_u8(&ctx, 0x90);
                        emit_u8(&ctx, 0x88);
                        emit_u8(&ctx, 0x30);
                    }
                    emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8 + 4));

                    if (ssa_live_bitwise) {
                        emit_l32i(&ctx, 6u, 1u, 36u);
                        xtensa_ssa_result_stage_out(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index);
                    }

                    break;
                }

                // NOTE: Duplicate ADD.I64 block removed - it was dead code (XOR instead of ADD)
                // The real ADD.I64 fast path is above (lines 3088-3125)

                /*
                 * Native execution at a spill instruction for the register
                 * form helper class: both operand pairs are resident, so the
                 * value-ABI helper receives them in a10-a13 directly and the
                 * result pair publishes straight to its location plus the
                 * Value[] mirror. Spilled operands keep the staged path
                 * below: barrier_save skips spilled exact operands, so
                 * skipping stage-in would leave a stale Value[] copy for a
                 * live-through reload.
                 */
                if (xtensa_nospill_fastpath &&
                    (op == 0x32u || op == 0x33u || op == 0x34u ||
                     op == 0x35u || op == 0x37u || op == 0x3Bu ||
                     op == 0x3Cu || op == 0x3Du) &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t p1_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, rs1);
                    const uint8_t p1_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, true, rs1);
                    const uint8_t p2_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 1u, false, rs2);
                    const uint8_t p2_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 1u, true, rs2);
                    if (p1_lo < 16u && p1_hi < 16u &&
                        p2_lo < 16u && p2_hi < 16u &&
                        xtensa_nospill_map->ssa_insn_operand_count[si] > 1u &&
                        xtensa_nospill_map->ssa_insn_result_count[si] > 0u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][0] == rs1 &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][1] == rs2 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][1] == 64u &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL &&
                        xtensa_nospill_map->ssa_insn_operand_spills[si][1] ==
                            ESPB_XTENSA_SSA_NO_SPILL &&
                        !((p1_lo == 12u || p1_hi == 12u ||
                           p1_lo == 13u || p1_hi == 13u) &&
                          (p2_lo == 10u || p2_hi == 10u ||
                           p2_lo == 11u || p2_hi == 11u))) {
                        void* value_helper =
                            (op == 0x32u) ? (void*)jit_helper_mulu64 :
                            (op == 0x33u || op == 0x35u) ?
                                (void*)jit_helper_divs64 :
                            (op == 0x34u) ? (void*)jit_helper_rems64 :
                            (op == 0x37u) ? (void*)jit_helper_remu64 :
                            (op == 0x3Bu) ? (void*)jit_helper_shl64 :
                            (op == 0x3Cu) ? (void*)jit_helper_shr64 :
                                            (void*)jit_helper_ushr64;
                        /* Two-pass parallel copy: the predicate rejects the
                         * cycle where each pass would destroy an unread
                         * source, so the pass that frees a10/a11 runs first
                         * whenever operand 2 occupies them. */
                        if (p2_lo == 10u || p2_hi == 10u ||
                            p2_lo == 11u || p2_hi == 11u) {
                            if (p2_lo != 12u) emit_mov_n(&ctx, 12, p2_lo);
                            if (p2_hi != 13u) emit_mov_n(&ctx, 13, p2_hi);
                            if (p1_lo != 10u) emit_mov_n(&ctx, 10, p1_lo);
                            if (p1_hi != 11u) emit_mov_n(&ctx, 11, p1_hi);
                        } else {
                            if (p1_lo != 10u) emit_mov_n(&ctx, 10, p1_lo);
                            if (p1_hi != 11u) emit_mov_n(&ctx, 11, p1_hi);
                            if (p2_lo != 12u) emit_mov_n(&ctx, 12, p2_lo);
                            if (p2_hi != 13u) emit_mov_n(&ctx, 13, p2_hi);
                        }
                        emit_load_u32_to_a8(&ctx, &litpool,
                            (uint32_t)(uintptr_t)value_helper);
                        emit_callx8_a8(&ctx);
                        emit_l32i(&ctx, 6, 1, 36);
                        const uint16_t dst_slot =
                            xtensa_nospill_map->ssa_insn_result_spills[si][0];
                        if (dst_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_s32i(&ctx, 10, 1,
                                      (uint16_t)(64 + dst_slot * 8));
                            emit_s32i(&ctx, 11, 1,
                                      (uint16_t)(64 + dst_slot * 8 + 4));
                        } else {
                            const uint8_t pd_lo = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, false, rd);
                            const uint8_t pd_hi = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, true, rd);
                            if (pd_lo < 16u && pd_hi < 16u &&
                                !(pd_lo == 11u && pd_hi == 10u)) {
                                if (pd_lo != 10u) emit_mov_n(&ctx, pd_lo, 10);
                                if (pd_hi != 11u) emit_mov_n(&ctx, pd_hi, 11);
                            } else {
                                ESP_LOGE(TAG, "SSA-I64HELPER-SPILL-REJECT bc=%u op=0x%02x rd=%u slot=%u pd_lo=%u pd_hi=%u",
                                         (unsigned)last_off, (unsigned)op,
                                         (unsigned)rd, (unsigned)dst_slot,
                                         (unsigned)pd_lo, (unsigned)pd_hi);
                                ctx.error = true;
                                break;
                            }
                        }
                        emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                        emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                        break;
                    }
                }


                // For other I64 operations on 32-bit Xtensa, we call helper functions.
                // Windowed ABI with callx8: window rotates by 8.
                // Caller's a10:a11 -> Callee's a2:a3 (first u64 arg)
                // Caller's a12:a13 -> Callee's a4:a5 (second u64 arg)
                // Return: Callee's a2:a3 -> Caller's a10:a11
                
                // Select helper function
                void* helper = NULL;
                switch (op) {
                    case 0x30: helper = (void*)jit_helper_addu64; break;
                    // case 0x31: helper = (void*)jit_helper_subu64; break; // SUB.I64 is inlined (fast-path)
                    case 0x32: helper = (void*)jit_helper_mulu64; break;
                    case 0x33: helper = (void*)jit_helper_divs64; break;  // DIVS.I64
                    case 0x34: helper = (void*)jit_helper_rems64; break;  // REMS.I64
                    case 0x35: helper = (void*)jit_helper_divs64; break;  // DIVS.I64 (legacy opcode)
                    case 0x36: helper = (void*)jit_helper_divu64; break;
                    case 0x37: helper = (void*)jit_helper_remu64; break;  // REMU.I64
                    case 0x3B: helper = (void*)jit_helper_shl64; break;  // SHL.I64
                    case 0x3C: helper = (void*)jit_helper_shr64; break;  // SHR.I64 (arithmetic)
                    case 0x3D: helper = (void*)jit_helper_ushr64; break; // USHR.I64 (logical)
                    default: ctx.error = true; break;
                }
                if (!helper) { ctx.error = true; break; }
                
                /*
                 * Register-form I64 helpers consume both operands from Value[].
                 * The generic barrier save mask contains live-through values,
                 * not necessarily operands that die at this instruction. Stage
                 * the exact reaching SSA generations before loading the helper
                 * ABI arguments, just as the I64 IMM8 boundary does.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_operand_stage_in(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index, 0u);
                    xtensa_ssa_operand_stage_in(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index, 1u);
                }

                // Save v_regs pointer (a11) to a6 (maps to callee a14, callee-saved)

                // Load rs1 into a10:a11 (64-bit value, lo in a10, hi in a11)
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs1 * 8));      // a10 = v_regs[rs1].lo
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs1 * 8 + 4));  // a11 = v_regs[rs1].hi
                
                // Load rs2 into a12:a13
                emit_l32i(&ctx, 12, 6, (uint16_t)(rs2 * 8));      // a12 = v_regs[rs2].lo
                emit_l32i(&ctx, 13, 6, (uint16_t)(rs2 * 8 + 4));  // a13 = v_regs[rs2].hi
                
                // Load helper address into a8 and call
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)helper);
                
                // callx8 a8 - windowed call through register (E0 08 00)
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);
                
                // After windowed call returns:
                // - Result is in caller's a10:a11
                // - v_regs pointer is still in a6
                
                // Store result (a10:a11) to rd using a6 as v_regs base
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));       // v_regs[rd].lo = a10
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));   // v_regs[rd].hi = a11
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid) {
                    xtensa_ssa_result_stage_out(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }
                emit_l32i(&ctx, 11, 1, 36); // restore v_regs after CALLX8

                
                break;
            }

            // ========== I64 IMM8 Operations (0x51-0x56) ==========
            case 0x51: // SUB.I64.IMM8 rd(u8), r1(u8), imm8(i8)
            case 0x52: // MUL.I64.IMM8 rd(u8), r1(u8), imm8(i8)
            case 0x53: // DIVS.I64.IMM8 rd(u8), r1(u8), imm8(i8)
            case 0x54: // DIVU.I64.IMM8 rd(u8), r1(u8), imm8(u8)
            case 0x55: // REMS.I64.IMM8 rd(u8), r1(u8), imm8(i8)
            case 0x56: // REMU.I64.IMM8 rd(u8), r1(u8), imm8(u8)
            {
                // Call a simple helper that takes v_regs and writes result to v_regs[rd].
                // Windowed ABI mapping: callee a2..a7 <= caller a10..a15
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t imm_u8 = *pc++;

                if (op == 0x51 && xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const int8_t imm = (int8_t)imm_u8;
                    const uint8_t pd_lo = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    const uint8_t ps_hi = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, r1);
                    const uint8_t imm_reg = 8u;
                    const uint8_t sign_reg = 9u;
                    emit_mov_n(&ctx, 2, ps_lo);                 // preserve old low word
                    emit_movi(&ctx, imm_reg, (int16_t)imm);     // sign-extended immediate
                    emit_movi_n(&ctx, sign_reg, (imm < 0) ? -1 : 0); // high-word sign extension
                    emit_u8(&ctx, (uint8_t)((imm_reg << 4) | 0x00u));
                    emit_u8(&ctx, (uint8_t)((pd_lo << 4) | ps_lo));
                    emit_u8(&ctx, 0xC0);                         // low = source - immediate
                    emit_u8(&ctx, (uint8_t)((sign_reg << 4) | 0x00u));
                    emit_u8(&ctx, (uint8_t)((pd_hi << 4) | ps_hi));
                    emit_u8(&ctx, 0xC0);                         // high -= sign extension
                    const uint32_t no_borrow = emit_bgeu_placeholder(&ctx, 2, imm_reg);
                    emit_addi(&ctx, pd_hi, pd_hi, -1);
                    const uint32_t done = no_borrow + 6u;
                    if (ctx.offset != done) {
                        ESP_LOGE(TAG, "SUB.I64 immediate borrow emission mismatch branch=%u offset=%u expected=%u",
                                 (unsigned)no_borrow, (unsigned)ctx.offset, (unsigned)done);
                        ctx.error = true;
                        break;
                    }
                    emit_flush_words(&ctx);
                    patch_bgeu_at(ctx.buffer, no_borrow, (int32_t)done);
                    break;
                }

                /*
                 * Native execution at a spill instruction for SUB.I64.IMM8:
                 * the inline borrow chain computes both halves from the
                 * resident operand pair and publishes the result straight
                 * to its spill slot or physical registers plus the Value[]
                 * mirror, so both staging sides and the v_regs-ABI helper
                 * call are skipped. It clobbers only a2 plus the reserved
                 * a8/a9, so no call window is entered. The predicate
                 * verified the map shape; any mismatch here is a defect.
                 */
                if (xtensa_nospill_fastpath && op == 0x51u &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_ssa_native_spill_exec) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const int8_t imm = (int8_t)imm_u8;
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint8_t ps_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, true, r1);
                    const uint16_t dst_slot =
                        xtensa_nospill_map->ssa_insn_result_spills[si][0];
                    uint8_t t_lo = 8u;
                    uint8_t t_hi = 9u;
                    if (dst_slot == ESPB_XTENSA_SSA_NO_SPILL) {
                        t_lo = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, false, rd);
                        t_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                    }
                    if (ps_lo >= 16u || ps_hi >= 16u || t_lo >= 16u ||
                        t_hi >= 16u || t_lo == ps_hi) {
                        ESP_LOGE(TAG, "SSA-ADDSUB64IMM-SPILL-REJECT bc=%u op=0x%02x rd=%u slot=%u t=%u/%u ps=%u/%u",
                                 (unsigned)last_off, (unsigned)op,
                                 (unsigned)rd, (unsigned)dst_slot,
                                 (unsigned)t_lo, (unsigned)t_hi,
                                 (unsigned)ps_lo, (unsigned)ps_hi);
                        ctx.error = true;
                        break;
                    }
                    emit_mov_n(&ctx, 2, ps_lo);                 // preserve old low word
                    emit_movi(&ctx, 8, (int16_t)imm);           // sign-extended immediate
                    emit_movi_n(&ctx, 9, (imm < 0) ? -1 : 0);   // high-word sign extension
                    emit_u8(&ctx, (uint8_t)((8u << 4) | 0x00u));
                    emit_u8(&ctx, (uint8_t)((t_lo << 4) | ps_lo));
                    emit_u8(&ctx, 0xC0);                         // low = source - immediate
                    emit_u8(&ctx, (uint8_t)((9u << 4) | 0x00u));
                    emit_u8(&ctx, (uint8_t)((t_hi << 4) | ps_hi));
                    emit_u8(&ctx, 0xC0);                         // high -= sign extension
                    const uint32_t no_borrow = emit_bgeu_placeholder(&ctx, 2, 8);
                    emit_addi(&ctx, t_hi, t_hi, -1);
                    const uint32_t done = no_borrow + 6u;
                    if (ctx.offset != done) {
                        ESP_LOGE(TAG, "SUB.I64 spill borrow emission mismatch branch=%u offset=%u expected=%u",
                                 (unsigned)no_borrow, (unsigned)ctx.offset,
                                 (unsigned)done);
                        ctx.error = true;
                        break;
                    }
                    emit_flush_words(&ctx);
                    patch_bgeu_at(ctx.buffer, no_borrow, (int32_t)done);
                    if (dst_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                        emit_s32i(&ctx, t_lo, 1,
                                  (uint16_t)(64 + dst_slot * 8));
                        emit_s32i(&ctx, t_hi, 1,
                                  (uint16_t)(64 + dst_slot * 8 + 4));
                    }
                    emit_s32i(&ctx, t_lo, 6, (uint16_t)(rd * 8));
                    emit_s32i(&ctx, t_hi, 6, (uint16_t)(rd * 8 + 4));
                    break;
                }

                /*
                 * Native execution at a spill instruction for the I64 IMM8
                 * helper class (0x52-0x56): the value-ABI helper receives
                 * the resident operand pair in a10:a11 and the raw imm8 in
                 * a12, and the returned pair publishes straight to the
                 * result's location plus the Value[] mirror, so both
                 * staging sides and the v_regs-ABI argument round trip are
                 * skipped. A spilled operand keeps the staged path below
                 * (same barrier_save reasoning as div32imm). 0x51 keeps
                 * its inline resident fastpath above.
                 */
                if (xtensa_nospill_fastpath && op >= 0x52u && op <= 0x56u &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint8_t ps_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, true, r1);
                    if (ps_lo < 16u && ps_hi < 16u &&
                        !(ps_lo == 11u && ps_hi == 10u) &&
                        xtensa_nospill_map->ssa_insn_operand_count[si] > 0u &&
                        xtensa_nospill_map->ssa_insn_result_count[si] > 0u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 64u &&
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL) {
                        void* value_helper =
                            (op == 0x52u) ? (void*)jit_helper_muli64_imm8 :
                            (op == 0x53u) ? (void*)jit_helper_divsi64_imm8 :
                            (op == 0x54u) ? (void*)jit_helper_divui64_imm8 :
                            (op == 0x55u) ? (void*)jit_helper_remsi64_imm8 :
                                            (void*)jit_helper_remui64_imm8;
                        if (ps_lo != 10u) emit_mov_n(&ctx, 10, ps_lo);
                        if (ps_hi != 11u) emit_mov_n(&ctx, 11, ps_hi);
                        if (op == 0x54u || op == 0x56u) {
                            emit_movi(&ctx, 12, (int16_t)(uint8_t)imm_u8);
                        } else {
                            emit_movi(&ctx, 12, (int16_t)imm_u8);
                        }
                        emit_load_u32_to_a8(&ctx, &litpool,
                            (uint32_t)(uintptr_t)value_helper);
                        emit_callx8_a8(&ctx);
                        emit_l32i(&ctx, 6, 1, 36);
                        const uint16_t dst_slot =
                            xtensa_nospill_map->ssa_insn_result_spills[si][0];
                        if (dst_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_s32i(&ctx, 10, 1,
                                      (uint16_t)(64 + dst_slot * 8));
                            emit_s32i(&ctx, 11, 1,
                                      (uint16_t)(64 + dst_slot * 8 + 4));
                        } else {
                            const uint8_t pd_lo = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, false, rd);
                            const uint8_t pd_hi = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, true, rd);
                            if (pd_lo < 16u && pd_hi < 16u &&
                                !(pd_lo == 11u && pd_hi == 10u)) {
                                if (pd_lo != 10u) emit_mov_n(&ctx, pd_lo, 10);
                                if (pd_hi != 11u) emit_mov_n(&ctx, pd_hi, 11);
                            } else {
                                ESP_LOGE(TAG, "SSA-I64IMM8-SPILL-REJECT bc=%u op=0x%02x rd=%u slot=%u pd_lo=%u pd_hi=%u",
                                         (unsigned)last_off, (unsigned)op,
                                         (unsigned)rd, (unsigned)dst_slot,
                                         (unsigned)pd_lo, (unsigned)pd_hi);
                                ctx.error = true;
                                break;
                            }
                        }
                        emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                        emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                        break;
                    }
                }

                void* helper = NULL;
                switch (op) {
                    case 0x51: helper = (void*)&espb_jit_xtensa_sub_i64_imm8; break;
                    case 0x52: helper = (void*)&espb_jit_xtensa_mul_i64_imm8; break;
                    case 0x53: helper = (void*)&espb_jit_xtensa_divs_i64_imm8; break;
                    case 0x54: helper = (void*)&espb_jit_xtensa_divu_i64_imm8; break;
                    case 0x55: helper = (void*)&espb_jit_xtensa_rems_i64_imm8; break;
                    case 0x56: helper = (void*)&espb_jit_xtensa_remu_i64_imm8; break;
                    default: ctx.error = true; break;
                }
                if (ctx.error) break;

                /*
                 * The helper consumes Value[r1], not an SSA register. The
                 * generic barrier save mask can omit high vregs and must not
                 * be treated as an operand-materialization guarantee.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_operand_stage_in(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index, 0u);
                }

                // a10 = v_regs
                emit_l32i(&ctx, 10, 1, 36);

                // a11 = rd
                if (rd <= 15) emit_movi_n(&ctx, 11, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 11, 8); }

                // a12 = r1
                if (r1 <= 15) emit_movi_n(&ctx, 12, (int8_t)r1);
                else { emit_load_u32_to_a8(&ctx, &litpool, r1); emit_mov_n(&ctx, 12, 8); }

                // a13 = imm8 (sign-extended i8 for signed ops, zero-extended for unsigned)
                if (op == 0x51 || op == 0x53 || op == 0x55) {
                    int8_t imm_s8 = (int8_t)imm_u8;
                    emit_movi(&ctx, 13, (int16_t)imm_s8);
                } else {
                    emit_movi(&ctx, 13, (int16_t)imm_u8);
                }

                // Re-load v_regs and set up args (callee a2..a7 <= caller a10..a15)
                // NOTE: a8 is used as scratch in this sequence, so load helper address into a8 *after* args are ready.
                emit_l32i(&ctx, 10, 1, 36); // a10 = v_regs

                // a11 = rd
                if (rd <= 15) emit_movi_n(&ctx, 11, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 11, 8); }

                // a12 = r1
                if (r1 <= 15) emit_movi_n(&ctx, 12, (int8_t)r1);
                else { emit_load_u32_to_a8(&ctx, &litpool, r1); emit_mov_n(&ctx, 12, 8); }

                // Load helper address into a8 just before the call (a8 is scratch while preparing args)
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)helper);

                // Re-emit a13 right before call (helper address load may clobber a13 on some sequences)
                if (op == 0x51 || op == 0x53 || op == 0x55) {
                    int8_t imm_s8 = (int8_t)imm_u8;
                    emit_movi(&ctx, 13, (int16_t)imm_s8);
                } else {
                    emit_movi(&ctx, 13, (int16_t)imm_u8);
                }

                // Call helper through a8
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // Restore a11 back to v_regs pointer (ABI for rest of JIT assumes a11=v_regs)
                emit_l32i(&ctx, 11, 1, 36);

                /*
                 * All 64-bit IMM8 helpers write their result through Value[].
                 * Publish that exact definition into its SSA physical register
                 * or spill slot before the next instruction consumes it.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid) {
                    xtensa_ssa_result_stage_out(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }

                break;
            }

            case 0x58: { // SHRU.I64.IMM8 Rd, R1, imm8 (Logical Shift Right Unsigned)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t imm = *pc++;

                uint8_t sh = imm & 63;

                /*
                 * Native execution at a spill instruction for
                 * SHRU.I64.IMM8: the inline shift chain computes both
                 * halves from the resident operand pair and publishes the
                 * result straight to its spill slot or physical registers
                 * plus the Value[] mirror, so the operand stage-in and the
                 * result stage-out round trip are skipped. It clobbers only
                 * a2 (reserved), so no call window is entered. The predicate
                 * verified the map shape; any mismatch here is a defect.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_ssa_native_spill_exec) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint8_t ps_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, true, r1);
                    const uint16_t dst_slot =
                        xtensa_nospill_map->ssa_insn_result_spills[si][0];
                    uint8_t t_lo = 8u;
                    uint8_t t_hi = 9u;
                    if (dst_slot == ESPB_XTENSA_SSA_NO_SPILL) {
                        t_lo = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, false, rd);
                        t_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                    }
                    if (ps_lo >= 16u || ps_hi >= 16u || t_lo >= 16u ||
                        t_hi >= 16u || (sh < 32u && t_lo == ps_hi)) {
                        ESP_LOGE(TAG, "SSA-SHRU64IMM-SPILL-REJECT bc=%u rd=%u slot=%u t=%u/%u ps=%u/%u sh=%u",
                                 (unsigned)last_off, (unsigned)rd,
                                 (unsigned)dst_slot,
                                 (unsigned)t_lo, (unsigned)t_hi,
                                 (unsigned)ps_lo, (unsigned)ps_hi,
                                 (unsigned)sh);
                        ctx.error = true;
                        break;
                    }
                    if (sh == 0) {
                        emit_mov_n(&ctx, t_lo, ps_lo);
                        emit_mov_n(&ctx, t_hi, ps_hi);
                    } else if (sh < 32) {
                        const uint8_t left = (uint8_t)(32u - sh);
                        emit_slli(&ctx, 2u, ps_hi, left);
                        emit_srli(&ctx, t_lo, ps_lo, sh);
                        emit_or(&ctx, t_lo, t_lo, 2u);
                        emit_srli(&ctx, t_hi, ps_hi, sh);
                    } else if (sh == 32) {
                        emit_mov_n(&ctx, t_lo, ps_hi);
                        emit_movi_n(&ctx, t_hi, 0);
                    } else {
                        const uint8_t s = (uint8_t)(sh - 32u);
                        emit_srli(&ctx, t_lo, ps_hi, s);
                        emit_movi_n(&ctx, t_hi, 0);
                    }
                    if (dst_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                        emit_s32i(&ctx, t_lo, 1,
                                  (uint16_t)(64 + dst_slot * 8));
                        emit_s32i(&ctx, t_hi, 1,
                                  (uint16_t)(64 + dst_slot * 8 + 4));
                    }
                    emit_s32i(&ctx, t_lo, 6, (uint16_t)(rd * 8));
                    emit_s32i(&ctx, t_hi, 6, (uint16_t)(rd * 8 + 4));
                    break;
                }

                const bool ssa_live_shru =
                    xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u;
                if (ssa_live_shru) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_operand_stage_in(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index, 0u);
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd_lo = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    const uint8_t ps_hi = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, r1);
                    if (sh == 0) {
                        emit_mov_n(&ctx, pd_lo, ps_lo);
                        emit_mov_n(&ctx, pd_hi, ps_hi);
                    } else if (sh < 32) {
                        const uint8_t left = (uint8_t)(32u - sh);
                        // Form (hi << (32-sh)) in a2 before overwriting either source.
                        emit_slli(&ctx, 2u, ps_hi, left);
                        emit_srli(&ctx, pd_lo, ps_lo, sh);
                        emit_or(&ctx, pd_lo, pd_lo, 2u);
                        emit_srli(&ctx, pd_hi, ps_hi, sh);
                    } else if (sh == 32) {
                        emit_mov_n(&ctx, pd_lo, ps_hi);
                        emit_movi_n(&ctx, pd_hi, 0);
                    } else {
                        const uint8_t s = (uint8_t)(sh - 32u);
                        emit_srli(&ctx, pd_lo, ps_hi, s);
                        emit_movi_n(&ctx, pd_hi, 0);
                    }
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    emit_s32i(&ctx, pd_lo, 6u, (uint16_t)(rd * 8u));
                    emit_s32i(&ctx, pd_hi, 6u, (uint16_t)(rd * 8u + 4u));
                    if (ssa_live_shru) {
                        xtensa_ssa_result_stage_out(
                            &ctx, xtensa_nospill_map,
                            xtensa_nospill_map->ssa_current_index);
                    }
                    break;
                }

                // Load source 64-bit value: a8 = lo, a9 = hi
                emit_l32i(&ctx, 8, 6, (uint16_t)(r1 * 8));      // a8 = v_regs[r1].lo
                emit_l32i(&ctx, 9, 6, (uint16_t)(r1 * 8 + 4));  // a9 = v_regs[r1].hi
                
                if (sh == 0) {
                    // No shift - just copy
                    // Result already in a8, a9
                } else if (sh < 32) {
                    // new_lo = (lo >> sh) | (hi << (32-sh))
                    // new_hi = hi >> sh (logical)
                    uint8_t left = 32 - sh;

                    // Step 1: srli a8, a8, sh (a8 = lo >> sh)
                    emit_srli(&ctx, 8, 8, sh);

                    // Step 2: slli a10, a9, (32-sh) (a10 = hi << left)
                    emit_slli(&ctx, 10, 9, left);

                    // Step 3: or a8, a8, a10 (a8 = (lo >> sh) | (hi << left))
                    emit_or(&ctx, 8, 8, 10);

                    // Step 4: srli a9, a9, sh (a9 = hi >> sh) - new high word
                    emit_srli(&ctx, 9, 9, sh);
                } else if (sh == 32) {
                    // new_lo = hi, new_hi = 0
                    // mov.n a8, a9 => 098d (bytes: 8D 09)
                    emit_u8(&ctx, 0x8D);
                    emit_u8(&ctx, 0x09);
                    // movi.n a9, 0
                    emit_movi_n(&ctx, 9, 0);
                } else {
                    // sh in 33..63: new_lo = hi >> (sh-32), new_hi = 0
                    uint8_t s = sh - 32;

                    // srli a8, a9, s  (a8 = hi >> s)
                    emit_srli(&ctx, 8, 9, s);

                    // movi.n a9, 0
                    emit_movi_n(&ctx, 9, 0);
                }
                
                // Store result
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));      // v_regs[rd].lo = a8
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));  // v_regs[rd].hi = a9

                if (ssa_live_shru) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_result_stage_out(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }

                break;
            }

            case 0x40: { // ADD.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (xtensa_nospill_fastpath && xtensa_nospill_map->loop.enabled &&
                    last_off == xtensa_nospill_map->loop.inc_off) {
                    if (rd != xtensa_nospill_map->loop.counter_reg ||
                        r1 != xtensa_nospill_map->loop.counter_reg || imm8 != 1)
                        ctx.error = true;
                    break;
                }

                /*
                 * Mixed SSA location case: the exact input generation may be
                 * spilled while this instruction's new definition is resident
                 * in a physical register. Do not route this through Value[] and
                 * the legacy scratch-register lowering: that path uses a8 and
                 * can overwrite an unrelated live SSA value. Load the exact
                 * operand spill directly into the result register instead.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_phys = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t operand_phys = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint16_t operand_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint8_t operand_width =
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0];
                    if (xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        operand_width == 32u && result_phys < 16u &&
                        (operand_spill != ESPB_XTENSA_SSA_NO_SPILL ||
                         operand_phys < 16u)) {
                        if (operand_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_phys, 1u,
                                (uint16_t)(64u + operand_spill * 8u));
                        } else if (operand_phys != result_phys) {
                            emit_mov_n(&ctx, result_phys, operand_phys);
                        }
                        emit_addi(&ctx, result_phys, result_phys, imm8);
                        /* Keep the boundary Value[] mirror coherent for the
                         * generic spill-stage-out bridge; the authoritative
                         * live definition remains in result_phys. */
                        emit_s32i(&ctx, result_phys, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t result_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (result_hi < 16u) emit_movi_n(&ctx, result_hi, 0);
                        break;
                    }
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    if (pd < 16u && p1 < 16u) {
                        emit_addi(&ctx, pd, p1, imm8);
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x40 ADD.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                // If this is an in-place update, operate directly on the
                // cached physical register: avoid cache->a8 and a8->cache moves.
                int vcache_inplace_slot;
                XTENSA_VCACHE_FIND(r1, vcache_inplace_slot);
                if (rd == r1 && vcache_inplace_slot >= 0) {
                    const uint8_t vcache_inplace_phys = vcache[vcache_inplace_slot].phys;
                    emit_addi(&ctx, vcache_inplace_phys, vcache_inplace_phys, imm8);
                    XTENSA_VCACHE_FINISH(rd, vcache_inplace_phys, vcache_next);
                    break;
                }

                XTENSA_VCACHE_LOAD(r1, 8);
                emit_addi(&ctx, 8, 8, imm8);
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }            case 0x41: { // SUB.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x41 SUB.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                /*
                 * Mixed SSA location case, mirroring ADD.I32.IMM8: the exact
                 * operand generation may be spilled while the new definition
                 * is resident. Load the exact operand location into the
                 * result register and subtract in place; imm8 == -128 cannot
                 * be negated into the ADDI range and stays on the legacy path.
                 */
                if (imm8 != (-128) &&
                    xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_phys = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t operand_phys = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint16_t operand_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint8_t operand_width =
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0];
                    if (xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        operand_width == 32u && result_phys < 16u &&
                        (operand_spill != ESPB_XTENSA_SSA_NO_SPILL ||
                         operand_phys < 16u)) {
                        if (operand_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_phys, 1u,
                                (uint16_t)(64u + operand_spill * 8u));
                        } else if (operand_phys != result_phys) {
                            emit_mov_n(&ctx, result_phys, operand_phys);
                        }
                        emit_addi(&ctx, result_phys, result_phys,
                                  (int8_t)(-imm8));
                        emit_s32i(&ctx, result_phys, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t result_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (result_hi < 16u) emit_movi_n(&ctx, result_hi, 0);
                        break;
                    }
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    if (pd < 16u && p1 < 16u) {
                        emit_addi(&ctx, pd, p1, (int8_t)(-imm8));
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                // Same in-place fast path for subtraction by an immediate.
                int vcache_inplace_slot;
                XTENSA_VCACHE_FIND(r1, vcache_inplace_slot);
                if (rd == r1 && vcache_inplace_slot >= 0) {
                    const uint8_t vcache_inplace_phys = vcache[vcache_inplace_slot].phys;
                    emit_addi(&ctx, vcache_inplace_phys, vcache_inplace_phys, (int8_t)(-imm8));
                    XTENSA_VCACHE_FINISH(rd, vcache_inplace_phys, vcache_next);
                    break;
                }

                XTENSA_VCACHE_LOAD(r1, 8);
                emit_addi(&ctx, 8, 8, (int8_t)(-imm8));
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }            case 0x42: { // MUL.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x42 MUL.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                /*
                 * Mixed SSA location case, mirroring ADD.I32.IMM8: the exact
                 * operand generation may be spilled while the new definition
                 * is resident. Load the exact operand location into the
                 * result register and apply the multiply lowering in place;
                 * no helper call is involved, so no callee window is touched.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_phys = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t operand_phys = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint16_t operand_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint8_t operand_width =
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0];
                    if (xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        operand_width == 32u && result_phys < 16u &&
                        (operand_spill != ESPB_XTENSA_SSA_NO_SPILL ||
                         operand_phys < 16u)) {
                        if (operand_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_phys, 1u,
                                (uint16_t)(64u + operand_spill * 8u));
                        } else if (operand_phys != result_phys) {
                            emit_mov_n(&ctx, result_phys, operand_phys);
                        }
                        if (imm8 == 0) {
                            emit_movi_n(&ctx, result_phys, 0);
                        } else if (imm8 == -1) {
                            emit_u8(&ctx, 0x00u);
                            emit_u8(&ctx, (uint8_t)((result_phys << 4) | result_phys));
                            emit_u8(&ctx, 0x60u); /* neg result, result */
                        } else if (imm8 > 1 && (((uint8_t)imm8 & ((uint8_t)imm8 - 1u)) == 0u)) {
                            uint8_t k = 0;
                            uint8_t v = (uint8_t)imm8;
                            while ((v >>= 1u) != 0u) ++k;
                            emit_slli(&ctx, result_phys, result_phys, k);
                        } else if (imm8 != 1) {
                            emit_movi(&ctx, 9, (int16_t)imm8);
                            /* MULL result, result, a9. */
                            emit_u8(&ctx, 0x90u);
                            emit_u8(&ctx, (uint8_t)((result_phys << 4) | result_phys));
                            emit_u8(&ctx, 0x82u);
                        }
                        emit_s32i(&ctx, result_phys, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t result_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (result_hi < 16u) emit_movi_n(&ctx, result_hi, 0);
                        break;
                    }
                }
                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    if (pd < 16u && p1 < 16u) {
                        if (imm8 == 0) {
                            emit_movi_n(&ctx, pd, 0);
                        } else if (imm8 == 1) {
                            if (pd != p1) emit_mov_n(&ctx, pd, p1);
                        } else if (imm8 == -1) {
                            emit_u8(&ctx, (uint8_t)((p1 << 4) | 0x00u));
                            emit_u8(&ctx, (uint8_t)((pd << 4) | 0x00u));
                            emit_u8(&ctx, 0x60u); /* neg pd, p1 */
                        } else if (imm8 > 1 && (((uint8_t)imm8 & ((uint8_t)imm8 - 1u)) == 0u)) {
                            uint8_t k = 0;
                            uint8_t v = (uint8_t)imm8;
                            while ((v >>= 1u) != 0u) ++k;
                            emit_slli(&ctx, pd, p1, k);
                        } else {
                            emit_movi(&ctx, 9, (int16_t)imm8);
                            /* mull pd, p1, a9: byte0=(a9<<4), byte1=(p1<<4)|pd. */
                            /* MULL RRR: byte2=0x82, byte1=(ar<<4)|as,
                               byte0=(at<<4)|op0. Encode MULL pd,p1,a9. */
                            emit_u8(&ctx, (uint8_t)(9u << 4));
                            emit_u8(&ctx, (uint8_t)((pd << 4) | p1));
                            emit_u8(&ctx, 0x82u);
                        }
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                // In-place multiply can update the cached register directly,
                // avoiding both cache->a8 and a8->cache register moves.
                int vcache_inplace_slot;
                XTENSA_VCACHE_FIND(r1, vcache_inplace_slot);
                if (rd == r1 && vcache_inplace_slot >= 0) {
                    const uint8_t vcache_inplace_phys = vcache[vcache_inplace_slot].phys;
                    emit_movi(&ctx, 9, (int16_t)imm8);
                    // MULL vcache_inplace_phys, vcache_inplace_phys, a9.
                    emit_u8(&ctx, (uint8_t)(9u << 4));
                    emit_u8(&ctx, (uint8_t)((vcache_inplace_phys << 4) | vcache_inplace_phys));
                    emit_u8(&ctx, 0x82u);
                    XTENSA_VCACHE_FINISH(rd, vcache_inplace_phys, vcache_next);
                    break;
                }

                XTENSA_VCACHE_LOAD(r1, 8);

                // a9 = sign-extended immediate; keep the multiply result in the
                // block-local vreg cache instead of storing/reloading v_regs.
                emit_movi(&ctx, 9, (int16_t)imm8);

                // MULL a8, a8, a9 (r=a8, s=a8, t=a9).
                emit_u8(&ctx, 0x90u);  // (t << 4) | op0
                emit_u8(&ctx, 0x88u);  // (r << 4) | s
                emit_u8(&ctx, 0x82u);  // MULL RRR opcode

                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            case 0x43: // DIVS.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
            case 0x44: // DIVU.I32.IMM8
            case 0x45: // REMS.I32.IMM8
            case 0x46: // REMU.I32.IMM8
            {
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x%02x DIV/REM.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)op, (unsigned)r1, (int)imm8);
                }

                /*
                 * Native execution at a spill instruction (div32imm class):
                 * the helper reads the operand straight from its resident
                 * register and the result publishes to its spill slot or
                 * physical register plus the Value[] mirror, so both staging
                 * sides are skipped. A spilled operand stays on the legacy
                 * Value[] path: barrier_save skips spilled exact operands,
                 * so skipping stage-in would leave a stale Value[] copy for
                 * a live-through reload.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t p0 = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    if (p0 < 16u &&
                        xtensa_nospill_map->ssa_insn_operand_count[si] > 0u &&
                        xtensa_nospill_map->ssa_insn_result_count[si] > 0u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0] == 32u &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL) {
                        void* helper = (op == 0x43u) ? (void*)&jit_helper_divs32
                                     : (op == 0x44u) ? (void*)&jit_helper_divu32
                                     : (op == 0x45u) ? (void*)&jit_helper_rems32
                                     : (void*)&jit_helper_remu32;
                        if (p0 != 10u) emit_mov_n(&ctx, 10, p0);
                        if (op == 0x44u || op == 0x46u) {
                            emit_movi(&ctx, 11, (int16_t)(uint8_t)imm8);
                        } else {
                            emit_movi(&ctx, 11, (int16_t)imm8);
                        }
                        emit_call_helper(&ctx, &litpool, helper);
                        const uint16_t dst_slot =
                            xtensa_nospill_map->ssa_insn_result_spills[si][0];
                        if (dst_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_s32i(&ctx, 10, 1, (uint16_t)(64 + dst_slot * 8));
                        } else {
                            const uint8_t pd = xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, false, rd);
                            if (pd < 16u) {
                                if (pd != 10u) emit_mov_n(&ctx, pd, 10);
                            } else {
                                ESP_LOGE(TAG, "SSA-DIV32IMM-SPILL-REJECT bc=%u op=0x%02x rd=%u r1=%u slot=%u pd=%u",
                                         (unsigned)last_off, (unsigned)op,
                                         (unsigned)rd, (unsigned)r1,
                                         (unsigned)dst_slot, (unsigned)pd);
                                ctx.error = true;
                                break;
                            }
                        }
                        emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                        break;
                    }
                }

                uint16_t r1_off = (uint16_t)(r1 * 8);
                uint16_t rd_off = (uint16_t)(rd * 8);

                // a8 = v_regs[r1].low32
                emit_l32i(&ctx, 8, 6, r1_off);
                // a9 = imm32 (zero-extended from imm8 for DIVU/REMU)
                if (op == 0x44u || op == 0x46u) {
                    emit_movi(&ctx, 9, (int16_t)(uint8_t)imm8);
                } else {
                    emit_movi(&ctx, 9, (int16_t)imm8);
                }

                // Save v_regs pointer across helper call

                // Move args into a10/a11
                emit_mov_n(&ctx, 10, 8);
                emit_mov_n(&ctx, 11, 9);

                void* legacy_helper = (op == 0x43u) ? (void*)&jit_helper_divs32
                                    : (op == 0x44u) ? (void*)&jit_helper_divu32
                                    : (op == 0x45u) ? (void*)&jit_helper_rems32
                                    : (void*)&jit_helper_remu32;
                emit_call_helper(&ctx, &litpool, legacy_helper);

                // Result in a10 -> a8
                emit_mov_n(&ctx, 8, 10);

                // Restore a11 after CALLX8 (a6 is pinned across the windowed call).
                emit_mov_n(&ctx, 11, 6);

                // store result low32
                emit_s32i(&ctx, 8, 6, rd_off);
                // clear high32
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd_off + 4));
                break;
            }

            case 0x47: { // SHRS.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    if (pd < 16u && p1 < 16u) {
                        emit_srai(&ctx, pd, p1, (uint8_t)(imm8 & 0x1F));
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x47 SHRS.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                /*
                 * Mixed SSA location case, mirroring ADD.I32.IMM8: the exact
                 * operand generation may be spilled while the new definition
                 * is resident. Load the exact operand location into the
                 * result register and shift in place.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_phys = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t operand_phys = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint16_t operand_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint8_t operand_width =
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0];
                    if (xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        operand_width == 32u && result_phys < 16u &&
                        (operand_spill != ESPB_XTENSA_SSA_NO_SPILL ||
                         operand_phys < 16u)) {
                        if (operand_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_phys, 1u,
                                (uint16_t)(64u + operand_spill * 8u));
                        } else if (operand_phys != result_phys) {
                            emit_mov_n(&ctx, result_phys, operand_phys);
                        }
                        emit_srai(&ctx, result_phys, result_phys,
                                  (uint8_t)(imm8 & 0x1F));
                        emit_s32i(&ctx, result_phys, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t result_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (result_hi < 16u) emit_movi_n(&ctx, result_hi, 0);
                        break;
                    }
                }

                // In-place shifts can update a cached value directly.
                int vcache_inplace_slot;
                XTENSA_VCACHE_FIND(r1, vcache_inplace_slot);
                if (rd == r1 && vcache_inplace_slot >= 0) {
                    const uint8_t vcache_inplace_phys = vcache[vcache_inplace_slot].phys;
                    emit_srai(&ctx, vcache_inplace_phys, vcache_inplace_phys,
                              (uint8_t)(imm8 & 0x1F));
                    XTENSA_VCACHE_FINISH(rd, vcache_inplace_phys, vcache_next);
                    break;
                }

                XTENSA_VCACHE_LOAD(r1, 8);
                emit_srai(&ctx, 8, 8, (uint8_t)(imm8 & 0x1F));
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            case 0x48: { // SHRU.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    if (pd < 16u && p1 < 16u) {
                        emit_srli(&ctx, pd, p1, (uint8_t)(imm8 & 0x1F));
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x48 SHRU.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                /*
                 * Mixed SSA location case, mirroring ADD.I32.IMM8: the exact
                 * operand generation may be spilled while the new definition
                 * is resident. Load the exact operand location into the
                 * result register and shift in place.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_phys = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t operand_phys = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint16_t operand_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint8_t operand_width =
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0];
                    if (xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        operand_width == 32u && result_phys < 16u &&
                        (operand_spill != ESPB_XTENSA_SSA_NO_SPILL ||
                         operand_phys < 16u)) {
                        if (operand_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_phys, 1u,
                                (uint16_t)(64u + operand_spill * 8u));
                        } else if (operand_phys != result_phys) {
                            emit_mov_n(&ctx, result_phys, operand_phys);
                        }
                        emit_srli(&ctx, result_phys, result_phys,
                                  (uint8_t)(imm8 & 0x1F));
                        emit_s32i(&ctx, result_phys, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t result_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (result_hi < 16u) emit_movi_n(&ctx, result_hi, 0);
                        break;
                    }
                }

                // In-place shifts can update a cached value directly.
                int vcache_inplace_slot;
                XTENSA_VCACHE_FIND(r1, vcache_inplace_slot);
                if (rd == r1 && vcache_inplace_slot >= 0) {
                    const uint8_t vcache_inplace_phys = vcache[vcache_inplace_slot].phys;
                    emit_srli(&ctx, vcache_inplace_phys, vcache_inplace_phys,
                              (uint8_t)(imm8 & 0x1F));
                    XTENSA_VCACHE_FINISH(rd, vcache_inplace_phys, vcache_next);
                    break;
                }

                XTENSA_VCACHE_LOAD(r1, 8);
                emit_srli(&ctx, 8, 8, (uint8_t)(imm8 & 0x1F));
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            case 0x49: { // AND.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x49 AND.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                /*
                 * Mixed SSA location case, mirroring ADD.I32.IMM8: the exact
                 * operand generation may be spilled while the new definition
                 * is resident. Load the exact operand location into the
                 * result register, materialize the immediate in the scratch
                 * register a9 and apply the bitwise operation in place.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_phys = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t operand_phys = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint16_t operand_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint8_t operand_width =
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0];
                    if (xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        operand_width == 32u && result_phys < 16u &&
                        (operand_spill != ESPB_XTENSA_SSA_NO_SPILL ||
                         operand_phys < 16u)) {
                        if (operand_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_phys, 1u,
                                (uint16_t)(64u + operand_spill * 8u));
                        } else if (operand_phys != result_phys) {
                            emit_mov_n(&ctx, result_phys, operand_phys);
                        }
                        emit_movi(&ctx, 9, (int16_t)imm8);
                        emit_u8(&ctx, 0x90); /* immediate scratch a9 */
                        emit_u8(&ctx, (uint8_t)((result_phys << 4) | result_phys));
                        emit_u8(&ctx, 0x10);
                        emit_s32i(&ctx, result_phys, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t result_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (result_hi < 16u) emit_movi_n(&ctx, result_hi, 0);
                        break;
                    }
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t ps = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    if (pd < 16u && ps < 16u) {
                        emit_movi(&ctx, 9, (int16_t)imm8);
                        emit_u8(&ctx, (uint8_t)(9u << 4));
                        emit_u8(&ctx, (uint8_t)((pd << 4) | ps));
                        emit_u8(&ctx, 0x10);
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                // Reuse the cached source register for in-place updates.
                int vcache_inplace_slot;
                XTENSA_VCACHE_FIND(r1, vcache_inplace_slot);
                if (rd == r1 && vcache_inplace_slot >= 0) {
                    const uint8_t vcache_inplace_phys = vcache[vcache_inplace_slot].phys;
                    emit_movi(&ctx, 9, (int16_t)imm8);
                    emit_u8(&ctx, 0x90); /* immediate scratch a9 */
                    emit_u8(&ctx, (uint8_t)((vcache_inplace_phys << 4) | vcache_inplace_phys));
                    emit_u8(&ctx, 0x10);
                    XTENSA_VCACHE_FINISH(rd, vcache_inplace_phys, vcache_next);
                    break;
                }

                XTENSA_VCACHE_LOAD(r1, 8);
                emit_movi(&ctx, 9, (int16_t)imm8);
                emit_u8(&ctx, 0x90);
                emit_u8(&ctx, 0x88);
                emit_u8(&ctx, 0x10);
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            case 0x4A: { // OR.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x4A OR.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                /*
                 * Mixed SSA location case, mirroring ADD.I32.IMM8: the exact
                 * operand generation may be spilled while the new definition
                 * is resident. Load the exact operand location into the
                 * result register, materialize the immediate in the scratch
                 * register a9 and apply the bitwise operation in place.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_phys = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t operand_phys = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint16_t operand_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint8_t operand_width =
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0];
                    if (xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        operand_width == 32u && result_phys < 16u &&
                        (operand_spill != ESPB_XTENSA_SSA_NO_SPILL ||
                         operand_phys < 16u)) {
                        if (operand_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_phys, 1u,
                                (uint16_t)(64u + operand_spill * 8u));
                        } else if (operand_phys != result_phys) {
                            emit_mov_n(&ctx, result_phys, operand_phys);
                        }
                        emit_movi(&ctx, 9, (int16_t)imm8);
                        emit_u8(&ctx, 0x90); /* immediate scratch a9 */
                        emit_u8(&ctx, (uint8_t)((result_phys << 4) | result_phys));
                        emit_u8(&ctx, 0x20);
                        emit_s32i(&ctx, result_phys, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t result_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (result_hi < 16u) emit_movi_n(&ctx, result_hi, 0);
                        break;
                    }
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t ps = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    if (pd < 16u && ps < 16u) {
                        emit_movi(&ctx, 9, (int16_t)imm8);
                        emit_u8(&ctx, (uint8_t)(9u << 4));
                        emit_u8(&ctx, (uint8_t)((pd << 4) | ps));
                        emit_u8(&ctx, 0x20);
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                // Reuse the cached source register for in-place updates.
                int vcache_inplace_slot;
                XTENSA_VCACHE_FIND(r1, vcache_inplace_slot);
                if (rd == r1 && vcache_inplace_slot >= 0) {
                    const uint8_t vcache_inplace_phys = vcache[vcache_inplace_slot].phys;
                    emit_movi(&ctx, 9, (int16_t)imm8);
                    emit_u8(&ctx, 0x90); /* immediate scratch a9 */
                    emit_u8(&ctx, (uint8_t)((vcache_inplace_phys << 4) | vcache_inplace_phys));
                    emit_u8(&ctx, 0x20);
                    XTENSA_VCACHE_FINISH(rd, vcache_inplace_phys, vcache_next);
                    break;
                }

                XTENSA_VCACHE_LOAD(r1, 8);
                emit_movi(&ctx, 9, (int16_t)imm8);
                emit_u8(&ctx, 0x90);
                emit_u8(&ctx, 0x88);
                emit_u8(&ctx, 0x20);
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            case 0x4B: { // XOR.I32.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x4B XOR.I32.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                /*
                 * Mixed SSA location case, mirroring ADD.I32.IMM8: the exact
                 * operand generation may be spilled while the new definition
                 * is resident. Load the exact operand location into the
                 * result register, materialize the immediate in the scratch
                 * register a9 and apply the bitwise operation in place.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t result_phys = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t operand_phys = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint16_t operand_spill =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0];
                    const uint8_t operand_width =
                        xtensa_nospill_map->ssa_insn_operand_widths[si][0];
                    if (xtensa_nospill_map->ssa_insn_operand_regs[si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_result_regs[si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_result_widths[si][0] == 32u &&
                        operand_width == 32u && result_phys < 16u &&
                        (operand_spill != ESPB_XTENSA_SSA_NO_SPILL ||
                         operand_phys < 16u)) {
                        if (operand_spill != ESPB_XTENSA_SSA_NO_SPILL) {
                            emit_l32i(&ctx, result_phys, 1u,
                                (uint16_t)(64u + operand_spill * 8u));
                        } else if (operand_phys != result_phys) {
                            emit_mov_n(&ctx, result_phys, operand_phys);
                        }
                        emit_movi(&ctx, 9, (int16_t)imm8);
                        emit_u8(&ctx, 0x90); /* immediate scratch a9 */
                        emit_u8(&ctx, (uint8_t)((result_phys << 4) | result_phys));
                        emit_u8(&ctx, 0x30);
                        emit_s32i(&ctx, result_phys, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t result_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (result_hi < 16u) emit_movi_n(&ctx, result_hi, 0);
                        break;
                    }
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t ps = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    if (pd < 16u && ps < 16u) {
                        emit_movi(&ctx, 9, (int16_t)imm8);
                        emit_u8(&ctx, (uint8_t)(9u << 4));
                        emit_u8(&ctx, (uint8_t)((pd << 4) | ps));
                        emit_u8(&ctx, 0x30);
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                            const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                            if (pd_hi < 16u) emit_movi_n(&ctx, pd_hi, 0);
                        }
                        break;
                    }
                }

                // Reuse the cached source register for in-place updates.
                int vcache_inplace_slot;
                XTENSA_VCACHE_FIND(r1, vcache_inplace_slot);
                if (rd == r1 && vcache_inplace_slot >= 0) {
                    const uint8_t vcache_inplace_phys = vcache[vcache_inplace_slot].phys;
                    emit_movi(&ctx, 9, (int16_t)imm8);
                    emit_u8(&ctx, 0x90); /* immediate scratch a9 */
                    emit_u8(&ctx, (uint8_t)((vcache_inplace_phys << 4) | vcache_inplace_phys));
                    emit_u8(&ctx, 0x30);
                    XTENSA_VCACHE_FINISH(rd, vcache_inplace_phys, vcache_next);
                    break;
                }

                XTENSA_VCACHE_LOAD(r1, 8);
                emit_movi(&ctx, 9, (int16_t)imm8);
                emit_u8(&ctx, 0x90);
                emit_u8(&ctx, 0x88);
                emit_u8(&ctx, 0x30);
                XTENSA_VCACHE_FINISH(rd, 8, vcache_next);
                break;
            }

            case 0x50: { // ADD.I64.IMM8 Rd(u8), R1(u8), imm8(i8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                int8_t imm8 = *(int8_t*)pc; pc++;

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0x50 ADD.I64.IMM8 r1=%u imm=%d", (unsigned)last_off, (unsigned)r1, (int)imm8);
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1)) {
                    const uint8_t pd_lo = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    const uint8_t ps_hi = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, r1);
                    if (pd_lo >= 8u && pd_lo <= 15u &&
                        pd_hi >= 8u && pd_hi <= 15u &&
                        ps_lo >= 8u && ps_lo <= 15u &&
                        ps_hi >= 8u && ps_hi <= 15u) {
                        const uint8_t imm_reg = 8u;
                        const uint8_t sign_reg = 9u;
                        emit_mov_n(&ctx, 2, ps_lo);
                        emit_movi(&ctx, imm_reg, (int16_t)imm8);
                        emit_movi_n(&ctx, sign_reg, (imm8 < 0) ? -1 : 0);
                        emit_add_n(&ctx, pd_lo, ps_lo, imm_reg);
                        emit_add_n(&ctx, pd_hi, ps_hi, sign_reg);
                        const uint32_t no_carry = emit_bgeu_placeholder(&ctx, pd_lo, 2);
                        emit_addi(&ctx, pd_hi, pd_hi, 1);
                        const uint32_t done = no_carry + 6u;
                        if (ctx.offset != done) {
                            ESP_LOGE(TAG, "ADD.I64 immediate carry emission mismatch branch=%u offset=%u expected=%u",
                                     (unsigned)no_carry, (unsigned)ctx.offset, (unsigned)done);
                            ctx.error = true;
                            break;
                        }
                        emit_flush_words(&ctx);
                        patch_bgeu_at(ctx.buffer, no_carry, (int32_t)done);
                        break;
                    }
                }

                /*
                 * Native execution at a spill instruction for ADD.I64.IMM8:
                 * the inline carry chain computes both halves from the
                 * resident operand pair (ADDI handles the full imm8 range
                 * on arbitrary registers) and publishes the result straight
                 * to its spill slot or physical registers plus the Value[]
                 * mirror, so the Value[] staging round trip is skipped. It
                 * clobbers only a2 plus the reserved a8/a9. The predicate
                 * verified the map shape; any mismatch here is a defect.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_ssa_native_spill_exec) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t ps_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint8_t ps_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, true, r1);
                    const uint16_t dst_slot =
                        xtensa_nospill_map->ssa_insn_result_spills[si][0];
                    uint8_t t_lo = 8u;
                    uint8_t t_hi = 9u;
                    if (dst_slot == ESPB_XTENSA_SSA_NO_SPILL) {
                        t_lo = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, false, rd);
                        t_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                    }
                    if (ps_lo >= 16u || ps_hi >= 16u || t_lo >= 16u ||
                        t_hi >= 16u || t_lo == ps_hi) {
                        ESP_LOGE(TAG, "SSA-ADDSUB64IMM-SPILL-REJECT bc=%u op=0x%02x rd=%u slot=%u t=%u/%u ps=%u/%u",
                                 (unsigned)last_off, (unsigned)op,
                                 (unsigned)rd, (unsigned)dst_slot,
                                 (unsigned)t_lo, (unsigned)t_hi,
                                 (unsigned)ps_lo, (unsigned)ps_hi);
                        ctx.error = true;
                        break;
                    }
                    emit_mov_n(&ctx, 2, ps_lo);                 // preserve old low word
                    emit_addi(&ctx, t_lo, ps_lo, imm8);         // low = source + imm8
                    emit_addi(&ctx, t_hi, ps_hi, (imm8 < 0) ? -1 : 0); // high += sign extension
                    const uint32_t no_carry = emit_bgeu_placeholder(&ctx, t_lo, 2);
                    emit_addi(&ctx, t_hi, t_hi, 1);
                    const uint32_t done = no_carry + 6u;
                    if (ctx.offset != done) {
                        ESP_LOGE(TAG, "ADD.I64 spill carry emission mismatch branch=%u offset=%u expected=%u",
                                 (unsigned)no_carry, (unsigned)ctx.offset,
                                 (unsigned)done);
                        ctx.error = true;
                        break;
                    }
                    emit_flush_words(&ctx);
                    patch_bgeu_at(ctx.buffer, no_carry, (int32_t)done);
                    if (dst_slot != ESPB_XTENSA_SSA_NO_SPILL) {
                        emit_s32i(&ctx, t_lo, 1,
                                  (uint16_t)(64 + dst_slot * 8));
                        emit_s32i(&ctx, t_hi, 1,
                                  (uint16_t)(64 + dst_slot * 8 + 4));
                    }
                    emit_s32i(&ctx, t_lo, 6, (uint16_t)(rd * 8));
                    emit_s32i(&ctx, t_hi, 6, (uint16_t)(rd * 8 + 4));
                    break;
                }

                uint16_t r1_off = (uint16_t)(r1 * 8);
                uint16_t rd_off = (uint16_t)(rd * 8);

                // rs -> a8(lo), a9(hi)
                emit_l32i(&ctx, 8, 6, r1_off);
                emit_l32i(&ctx, 9, 6, (uint16_t)(r1_off + 4));

                // a10 = imm8 (sign-extended), a13 = imm_hi (sign bit)
                emit_movi(&ctx, 10, (int)imm8);
                emit_movi(&ctx, 13, (imm8 < 0) ? -1 : 0);

                // preserve old lo for carry check
                emit_mov_n(&ctx, 12, 8);

                // lo += imm_lo
                emit_add_n(&ctx, 8, 8, 10);
                // hi += imm_hi
                emit_add_n(&ctx, 9, 9, 13);

                // if (lo >= old_lo) skip carry
                uint32_t bgeu_pos = emit_bgeu_placeholder(&ctx, 8, 12);
                emit_addi(&ctx, 9, 9, 1);
                uint32_t no_carry_target = bgeu_pos + 6u;
                if (ctx.offset != no_carry_target) {
                    ESP_LOGE(TAG, "ADD.I64 immediate carry emission mismatch branch=%u offset=%u expected=%u",
                             (unsigned)bgeu_pos, (unsigned)ctx.offset,
                             (unsigned)no_carry_target);
                    ctx.error = true;
                    break;
                }

                // store result
                emit_s32i(&ctx, 8, 6, rd_off);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd_off + 4));
                emit_flush_words(&ctx);
                patch_bgeu_at(ctx.buffer, bgeu_pos, (int32_t)no_carry_target);
                break;
            }

            case 0xC0: { // CMP.EQ.I32 Rd(u8), R1(u8), R2(u8)  (R1 == R2)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                if (xtensa_nospill_fastpath && xtensa_nospill_map->loop.enabled &&
                    last_off == xtensa_nospill_map->loop.cmp_off) {
                    const uint16_t br_off = xtensa_nospill_map->loop.br_if_off;
                    if (pc + 4u > end || pc[0] != 0x03u || pc[1] != rd ||
                        br_off != (uint16_t)(last_off + 4u)) {
                        ctx.error = true;
                        break;
                    }
                    pc += 4u;
                    bc_to_native[br_off] = (uint32_t)ctx.offset;
                    break;
                }

                if (xtensa_nospill_fastpath && last_off < code_size &&
                    (xtensa_nospill_map->fused_cmp_bits[last_off >> 3] &
                     (uint8_t)(1u << (last_off & 7u))) != 0u) {
                    const uint16_t br_off = (uint16_t)(last_off + 4u);
                    if (pc + 4u > end || pc[0] != 0x03u || pc[1] != rd) { ctx.error = true; break; }
                    int16_t br_rel;
                    memcpy(&br_rel, pc + 2u, sizeof(br_rel));
                    pc += 4u;
                    const int32_t target_signed = (int32_t)br_off + (int32_t)br_rel;
                    if (target_signed < 0 || target_signed > (int32_t)code_size) { ctx.error = true; break; }
                    const uint32_t target_bc = (uint32_t)target_signed;
                    const uint8_t cmp_index =
                        xtensa_nospill_map->ssa_current_index;
                    if (!xtensa_ssa_emit_i32_operand(
                            &ctx, xtensa_nospill_map, cmp_index, 0u, 2u) ||
                        !xtensa_ssa_emit_i32_operand(
                            &ctx, xtensa_nospill_map, cmp_index, 1u, 8u)) {
                        ESP_LOGE(TAG, "[SSA-CMP-BRIDGE-REJECT] func=%u bc=%u index=%u",
                                 (unsigned)func_idx, (unsigned)last_off,
                                 (unsigned)cmp_index);
                        ctx.error = true;
                        break;
                    }
                    const uint32_t false_branch =
                        emit_bcc_reg_placeholder(&ctx, 0x9u, 2u, 8u);
                    bc_to_native[br_off] = false_branch;
                    if (bc_to_native[target_bc] != XTENSA_BC_UNSET) {
                        const uint32_t target_native = bc_to_native[target_bc];
                        emit_jump_to_target(&ctx, &litpool, target_native,
                                            target_native < (uint32_t)ctx.offset);
                    } else {
                        const uint32_t j_pos = emit_j_placeholder(&ctx);
                        fixups[fixup_count++] = (XtensaBranchFixup){
                            .j_pos_native = j_pos, .target_bc_off = target_bc
                        };
                    }
                    emit_align4_with_nops(&ctx);
                    const uint32_t after_pos = (uint32_t)ctx.offset;
                    emit_flush_words(&ctx);
                    patch_bcc_reg_at(ctx.buffer, false_branch, (int32_t)after_pos);
                    break;
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1) && xtensa_nospill_reg_valid(xtensa_nospill_map, r2)) {
                    const uint8_t pd = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r1);
                    const uint8_t p2 = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 1u, false, r2);
                    if (pd != p1 && pd != p2) {
                        emit_movi_n(&ctx, pd, 0);
                        const uint32_t br = emit_bcc_reg_placeholder(&ctx, 0x9, p1, p2); /* bne -> done */
                        emit_movi_n(&ctx, pd, 1);
                        const uint32_t done = (uint32_t)ctx.offset;
                        patch_bcc_reg_at(ctx.buffer, br, (int32_t)done);
                    } else {
                        const uint32_t br_true = emit_bcc_reg_placeholder(&ctx, 0x1, p1, p2); /* beq -> true */
                        emit_movi_n(&ctx, pd, 0);
                        const uint32_t j_done = emit_j_placeholder(&ctx);
                        const uint32_t true_pos = (uint32_t)ctx.offset;
                        emit_movi_n(&ctx, pd, 1);
                        const uint32_t done = (uint32_t)ctx.offset;
                        patch_bcc_reg_at(ctx.buffer, br_true, (int32_t)true_pos);
                        patch_j_at(ctx.buffer, j_done, (int32_t)(done - (j_done + 3u)));
                    }
                    if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd)) &&
                        xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd) != ESPB_XTENSA_SSA_NO_PHYS)
                        emit_movi_n(&ctx, xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd), 0);
                    if (rd == 0) {
                        emit_s32i(&ctx, pd, 6, 0);
                        const uint8_t zero_reg = xtensa_nospill_has_calls ? 8u : 2u;
                        emit_movi_n(&ctx, zero_reg, 0);
                        emit_s32i(&ctx, zero_reg, 6, 4);
                    }
                    emit_flush_words(&ctx);
                    break;
                }

                /*
                 * Mixed SSA location case: the compare operands may be
                 * spilled while the boolean result is resident. Materialize
                 * the exact operands in the reserved scratch a2/a8 and
                 * compute the 0/1 result directly in the destination
                 * register; both Value[] staging sides are skipped.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 1u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t cmp_si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t cmp_pd = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    if (cmp_pd < 16u && cmp_pd != 2u && cmp_pd != 8u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[cmp_si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_operand_regs[cmp_si][1] == r2 &&
                        xtensa_nospill_map->ssa_insn_result_regs[cmp_si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[cmp_si][0] == 32u &&
                        xtensa_nospill_map->ssa_insn_operand_widths[cmp_si][1] == 32u &&
                        xtensa_nospill_map->ssa_insn_result_widths[cmp_si][0] == 32u) {
                        if (!xtensa_ssa_emit_i32_operand(
                                &ctx, xtensa_nospill_map, cmp_si, 0u, 2u) ||
                            !xtensa_ssa_emit_i32_operand(
                                &ctx, xtensa_nospill_map, cmp_si, 1u, 8u)) {
                            ESP_LOGE(TAG, "[SSA-CMP-SPILL-REJECT] func=%u bc=%u",
                                     (unsigned)func_idx, (unsigned)last_off);
                            ctx.error = true;
                            break;
                        }
                        emit_movi_n(&ctx, cmp_pd, 0);
                        const uint32_t cmp_br = emit_bcc_reg_placeholder(
                            &ctx, 0x9, 2u, 8u);
                        emit_movi_n(&ctx, cmp_pd, 1);
                        const uint32_t cmp_done = (uint32_t)ctx.offset;
                        emit_flush_words(&ctx);
                        patch_bcc_reg_at(ctx.buffer, cmp_br,
                                         (int32_t)cmp_done);
                        emit_s32i(&ctx, cmp_pd, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t cmp_pd_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (cmp_pd_hi < 16u) emit_movi_n(&ctx, cmp_pd_hi, 0);
                        break;
                    }
                }

                if (rd == 0) {
                    JIT_LOGW(TAG, "[wr0] bc_off=%u op=0xC0 CMP.EQ.I32 r1=%u r2=%u", (unsigned)last_off, (unsigned)r1, (unsigned)r2);
                }

                uint16_t rd_off = (uint16_t)(rd * 8);

                // Inline compare using a8/a9 branch forms (same style as 0xC1..0xC9)

                XTENSA_VCACHE_LOAD(r1, 8);
                XTENSA_VCACHE_LOAD(r2, 9);

                // Default result = 0; branch around setting 1 when not equal
                emit_movi_n(&ctx, 10, 0);
                uint32_t br_pos = emit_bcc_reg_placeholder(&ctx, 0x9, 8, 9); /* bne a8, a9 -> end */
                emit_movi_n(&ctx, 10, 1);
                uint32_t end_pos = (uint32_t)ctx.offset;

                // Keep the comparison result in the vreg cache when the next
                // instruction can consume it (including a BR_IF condition).
                XTENSA_VCACHE_FINISH(rd, 10, vcache_next);
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd_off + 4));

                emit_flush_words(&ctx);
                patch_bcc_reg_at(ctx.buffer, br_pos, (int32_t)end_pos);
                break;
            }

            case 0xC1: // CMP.NE.I32
            case 0xC2: // CMP.LT.I32S
            case 0xC3: // CMP.GT.I32S
            case 0xC4: // CMP.LE.I32S
            case 0xC5: // CMP.GE.I32S
            case 0xC6: // CMP.LT.I32U
            case 0xC7: // CMP.GT.I32U
            case 0xC8: // CMP.LE.I32U
            case 0xC9: { // CMP.GE.I32U
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                // Branch condition to skip setting 1 (i.e. false condition) without operand clobbering.
                uint8_t false_cond = 0;
                bool swap = false;
                switch (op) {
                    case 0xC1: false_cond = 0x1; swap = false; break; // !NE => beq  lhs, rhs
                    case 0xC2: false_cond = 0xA; swap = false; break; // !LT => bge  lhs, rhs
                    case 0xC3: false_cond = 0xA; swap = true;  break; // !GT => bge  rhs, lhs
                    case 0xC4: false_cond = 0x2; swap = true;  break; // !LE => blt  rhs, lhs
                    case 0xC5: false_cond = 0x2; swap = false; break; // !GE => blt  lhs, rhs
                    case 0xC6: false_cond = 0xB; swap = false; break; // !LTU => bgeu lhs, rhs
                    case 0xC7: false_cond = 0xB; swap = true;  break; // !GTU => bgeu rhs, lhs
                    case 0xC8: false_cond = 0x3; swap = true;  break; // !LEU => bltu rhs, lhs
                    case 0xC9: false_cond = 0x3; swap = false; break; // !GEU => bltu lhs, rhs
                    default: ctx.error = true; break;
                }
                if (ctx.error) break;

                if (xtensa_nospill_fastpath && last_off < code_size &&
                    (xtensa_nospill_map->fused_cmp_bits[last_off >> 3] &
                     (uint8_t)(1u << (last_off & 7u))) != 0u) {
                    const uint16_t br_off = (uint16_t)(last_off + 4u);
                    if (pc + 4u > end || pc[0] != 0x03u || pc[1] != rd) { ctx.error = true; break; }
                    int16_t br_rel;
                    memcpy(&br_rel, pc + 2u, sizeof(br_rel));
                    pc += 4u;
                    const int32_t target_signed = (int32_t)br_off + (int32_t)br_rel;
                    if (target_signed < 0 || target_signed > (int32_t)code_size) { ctx.error = true; break; }
                    const uint32_t target_bc = (uint32_t)target_signed;
                    const uint8_t cmp_index =
                        xtensa_nospill_map->ssa_current_index;
                    if (!xtensa_ssa_emit_i32_operand(
                            &ctx, xtensa_nospill_map, cmp_index, 0u, 2u) ||
                        !xtensa_ssa_emit_i32_operand(
                            &ctx, xtensa_nospill_map, cmp_index, 1u, 8u)) {
                        ESP_LOGE(TAG, "[SSA-CMP-BRIDGE-REJECT] func=%u bc=%u index=%u op=%02x",
                                 (unsigned)func_idx, (unsigned)last_off,
                                 (unsigned)cmp_index, (unsigned)op);
                        ctx.error = true;
                        break;
                    }
                    const uint8_t lhs = swap ? 8u : 2u;
                    const uint8_t rhs = swap ? 2u : 8u;
                    const uint32_t false_branch =
                        emit_bcc_reg_placeholder(&ctx, false_cond, lhs, rhs);
                    bc_to_native[br_off] = false_branch;
                    if (bc_to_native[target_bc] != XTENSA_BC_UNSET) {
                        const uint32_t target_native = bc_to_native[target_bc];
                        emit_jump_to_target(&ctx, &litpool, target_native,
                                            target_native < (uint32_t)ctx.offset);
                    } else {
                        const uint32_t j_pos = emit_j_placeholder(&ctx);
                        fixups[fixup_count++] = (XtensaBranchFixup){
                            .j_pos_native = j_pos, .target_bc_off = target_bc
                        };
                    }
                    emit_align4_with_nops(&ctx);
                    const uint32_t after_pos = (uint32_t)ctx.offset;
                    emit_flush_words(&ctx);
                    patch_bcc_reg_at(ctx.buffer, false_branch, (int32_t)after_pos);
                    break;
                }

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1) && xtensa_nospill_reg_valid(xtensa_nospill_map, r2)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t p1 = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                    const uint8_t p2 = xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, r2);
                    const uint8_t lhs = swap ? p2 : p1;
                    const uint8_t rhs = swap ? p1 : p2;
                    if (pd != p1 && pd != p2) {
                        emit_movi_n(&ctx, pd, 0);
                        const uint32_t br = emit_bcc_reg_placeholder(&ctx, false_cond, lhs, rhs);
                        emit_movi_n(&ctx, pd, 1);
                        const uint32_t done = (uint32_t)ctx.offset;
                        patch_bcc_reg_at(ctx.buffer, br, (int32_t)done);
                    } else {
                        const uint8_t true_cond = (uint8_t)(false_cond ^ 0x8u);
                        const uint32_t br_true = emit_bcc_reg_placeholder(&ctx, true_cond, lhs, rhs);
                        emit_movi_n(&ctx, pd, 0);
                        const uint32_t j_done = emit_j_placeholder(&ctx);
                        const uint32_t true_pos = (uint32_t)ctx.offset;
                        emit_movi_n(&ctx, pd, 1);
                        const uint32_t done = (uint32_t)ctx.offset;
                        patch_bcc_reg_at(ctx.buffer, br_true, (int32_t)true_pos);
                        patch_j_at(ctx.buffer, j_done, (int32_t)(done - (j_done + 3u)));
                    }
                    if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd))) {
                        const uint8_t pd_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (pd_hi != ESPB_XTENSA_SSA_NO_PHYS)
                            emit_movi_n(&ctx, pd_hi, 0);
                    }
                    emit_flush_words(&ctx);
                    break;
                }

                /*
                 * Mixed SSA location case, mirroring CMP.EQ: the compare
                 * operands may be spilled while the boolean result is
                 * resident. Materialize the exact operands in the reserved
                 * scratch a2/a8 and compute the 0/1 result directly in the
                 * destination register; both Value[] staging sides are
                 * skipped.
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 1u &&
                    xtensa_nospill_map->ssa_insn_result_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    const uint8_t cmp_si = xtensa_nospill_map->ssa_current_index;
                    const uint8_t cmp_pd = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    if (cmp_pd < 16u && cmp_pd != 2u && cmp_pd != 8u &&
                        xtensa_nospill_map->ssa_insn_operand_regs[cmp_si][0] == r1 &&
                        xtensa_nospill_map->ssa_insn_operand_regs[cmp_si][1] == r2 &&
                        xtensa_nospill_map->ssa_insn_result_regs[cmp_si][0] == rd &&
                        xtensa_nospill_map->ssa_insn_operand_widths[cmp_si][0] == 32u &&
                        xtensa_nospill_map->ssa_insn_operand_widths[cmp_si][1] == 32u &&
                        xtensa_nospill_map->ssa_insn_result_widths[cmp_si][0] == 32u) {
                        if (!xtensa_ssa_emit_i32_operand(
                                &ctx, xtensa_nospill_map, cmp_si, 0u, 2u) ||
                            !xtensa_ssa_emit_i32_operand(
                                &ctx, xtensa_nospill_map, cmp_si, 1u, 8u)) {
                            ESP_LOGE(TAG, "[SSA-CMP-SPILL-REJECT] func=%u bc=%u op=%02x",
                                     (unsigned)func_idx, (unsigned)last_off,
                                     (unsigned)op);
                            ctx.error = true;
                            break;
                        }
                        const uint8_t cmp_lhs = swap ? 8u : 2u;
                        const uint8_t cmp_rhs = swap ? 2u : 8u;
                        emit_movi_n(&ctx, cmp_pd, 0);
                        const uint32_t cmp_br = emit_bcc_reg_placeholder(
                            &ctx, false_cond, cmp_lhs, cmp_rhs);
                        emit_movi_n(&ctx, cmp_pd, 1);
                        const uint32_t cmp_done = (uint32_t)ctx.offset;
                        emit_flush_words(&ctx);
                        patch_bcc_reg_at(ctx.buffer, cmp_br,
                                         (int32_t)cmp_done);
                        emit_s32i(&ctx, cmp_pd, 6u,
                            (uint16_t)(rd * 8u));
                        emit_movi_n(&ctx, 2u, 0u);
                        emit_s32i(&ctx, 2u, 6u,
                            (uint16_t)(rd * 8u + 4u));
                        const uint8_t cmp_pd_hi = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, true, rd);
                        if (cmp_pd_hi < 16u) emit_movi_n(&ctx, cmp_pd_hi, 0);
                        break;
                    }
                }

                uint16_t rd_off = (uint16_t)(rd * 8);

                XTENSA_VCACHE_LOAD(r1, 8);
                XTENSA_VCACHE_LOAD(r2, 9);

                // Direct branch on a8/a9 (swapped operands handled via reg order, never clobbering a12).
                const uint8_t lhs = swap ? 9u : 8u;
                const uint8_t rhs = swap ? 8u : 9u;
                emit_movi_n(&ctx, 10, 0);
                uint32_t br_pos = emit_bcc_reg_placeholder(&ctx, false_cond, lhs, rhs);
                emit_movi_n(&ctx, 10, 1);
                uint32_t end_pos = (uint32_t)ctx.offset;

                // Keep the comparison result in the vreg cache when the next
                // instruction can consume it (including a BR_IF condition).
                XTENSA_VCACHE_FINISH(rd, 10, vcache_next);
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd_off + 4));

                emit_flush_words(&ctx);
                patch_bcc_reg_at(ctx.buffer, br_pos, (int32_t)end_pos);
                break;
            }

            case 0x74: { // STORE.I32 Rs(u8), Ra(u8), offset(i16)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Fast inline path for aligned 32-bit store.
                // NOTE: interpreter uses memcpy (supports unaligned). Xtensa s32i requires word alignment.
                // Keep helper fallback for unaligned offsets.
                if ((off16 & 3) == 0) {
                    // a6 = v_regs (save for restore)

                    // a8 = base pointer (low32) from v_regs[ra]
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                    // a8 += off16
                    if (off16 != 0) {
                        if (off16 >= -128 && off16 <= 127) {
                            emit_addi(&ctx, 8, 8, (int8_t)off16);
                        } else {
                            // FIX: save base address before loading offset
                            emit_mov_n(&ctx, 7, 8);  // preserve base in a7
                            emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                            emit_mov_n(&ctx, 10, 8);    // offset -> ADD.N register
                            emit_mov_n(&ctx, 8, 7);     // base -> ADD.N register
                            emit_add_n(&ctx, 8, 8, 10); // a8 = base + offset
                        }
                    }

                    // value = v_regs[rs].lo
                    emit_l32i(&ctx, 9, 6, (uint16_t)(rs * 8));

                    // *(uint32_t*)a8 = value
                    emit_s32i(&ctx, 9, 8, 0);

                    // restore v_regs pointer
                    break;
                }

                // Fallback: unaligned offset -> helper (memcpy semantics)
                // Call helper: espb_jit_xtensa_store_i32(v_regs, rs, ra, offset)
                // Windowed ABI mapping: callee a2..a7 <= caller a10..a15
                // a10 = v_regs
                emit_l32i(&ctx, 10, 1, 36);

                // a11 = rs
                if (rs <= 15) emit_movi_n(&ctx, 11, (int8_t)rs);
                else { emit_load_u32_to_a8(&ctx, &litpool, rs); emit_mov_n(&ctx, 11, 8); }

                // a12 = ra
                if (ra <= 15) emit_movi_n(&ctx, 12, (int8_t)ra);
                else { emit_load_u32_to_a8(&ctx, &litpool, ra); emit_mov_n(&ctx, 12, 8); }

                // a13 = offset (sign-extended i16)
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                emit_mov_n(&ctx, 13, 8);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_store_i32);

                // Restore a11 back to v_regs pointer (ABI for rest of JIT assumes a11=v_regs)
                emit_l32i(&ctx, 11, 1, 36);
                break;
            }

            case 0x78: { // STORE.F32 Rs(u8), Ra(u8), offset(i16) (store raw f32 bits)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Same implementation strategy as STORE.I32:
                // - aligned => inline s32i
                // - unaligned => helper memcpy semantics
                if ((off16 & 3) == 0) {

                    // a8 = base pointer from v_regs[ra]
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                    // a8 += off16
                    if (off16 != 0) {
                        if (off16 >= -128 && off16 <= 127) {
                            emit_addi(&ctx, 8, 8, (int8_t)off16);
                        } else {
                            // FIX: save base address before loading offset
                            emit_mov_n(&ctx, 7, 8);  // preserve base in a7
                            emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                            emit_mov_n(&ctx, 10, 8);    // offset -> ADD.N register
                            emit_mov_n(&ctx, 8, 7);     // base -> ADD.N register
                            emit_add_n(&ctx, 8, 8, 10); // a8 = base + offset
                        }
                    }

                    // f32 is stored in low 32 bits of v_regs[rs]
                    emit_l32i(&ctx, 9, 6, (uint16_t)(rs * 8));
                    emit_s32i(&ctx, 9, 8, 0);
                    break;
                }

                // Unaligned -> same helper as STORE.I32
                emit_l32i(&ctx, 10, 1, 36);

                if (rs <= 15) emit_movi_n(&ctx, 11, (int8_t)rs);
                else { emit_load_u32_to_a8(&ctx, &litpool, rs); emit_mov_n(&ctx, 11, 8); }

                if (ra <= 15) emit_movi_n(&ctx, 12, (int8_t)ra);
                else { emit_load_u32_to_a8(&ctx, &litpool, ra); emit_mov_n(&ctx, 12, 8); }

                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                emit_mov_n(&ctx, 13, 8);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_store_i32);

                emit_l32i(&ctx, 11, 1, 36);
                break;
            }

            case 0x79: { // STORE.F64 Rs(u8), Ra(u8), offset(i16) (store raw f64 bits)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Same strategy as STORE.I64:
                // - aligned => inline two s32i
                // - unaligned => helper memcpy semantics (reuse store_i64)
                if ((off16 & 3) == 0) {

                    // a8 = base pointer
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                    // a8 += off16
                    if (off16 != 0) {
                        if (off16 >= -128 && off16 <= 127) {
                            emit_addi(&ctx, 8, 8, (int8_t)off16);
                        } else {
                            // FIX: save base address before loading offset
                            emit_mov_n(&ctx, 7, 8);  // preserve base in a7
                            emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                            emit_mov_n(&ctx, 10, 8);    // offset -> ADD.N register
                            emit_mov_n(&ctx, 8, 7);     // base -> ADD.N register
                            emit_add_n(&ctx, 8, 8, 10); // a8 = base + offset
                        }
                    }

                    // load raw f64 bits (lo/hi)
                    emit_l32i(&ctx, 9, 6, (uint16_t)(rs * 8));
                    emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8 + 4));

                    // store two words
                    emit_s32i(&ctx, 9, 8, 0);
                    emit_s32i(&ctx, 10, 8, 4);
                    break;
                }

                // Fallback to memcpy semantics via store_i64 helper
                emit_l32i(&ctx, 10, 1, 36);

                if (rs <= 15) emit_movi_n(&ctx, 11, (int8_t)rs);
                else { emit_load_u32_to_a8(&ctx, &litpool, rs); emit_mov_n(&ctx, 11, 8); }

                if (ra <= 15) emit_movi_n(&ctx, 12, (int8_t)ra);
                else { emit_load_u32_to_a8(&ctx, &litpool, ra); emit_mov_n(&ctx, 12, 8); }

                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                emit_mov_n(&ctx, 13, 8);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_store_i64);

                emit_l32i(&ctx, 11, 1, 36);
                break;
            }

            case 0x7A: { // STORE.PTR Rs(u8), Ra(u8), offset(i16) - INLINE (same as I32 on 32-bit)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // PTR is 4 bytes on 32-bit architecture, same as I32
                // For aligned offsets, use inline s32i
                // For unaligned, use byte-by-byte store via helper or memcpy approach

                // a8 = base pointer from v_regs[ra].ptr
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                // a8 += off16
                if (off16 != 0) {
                    if (off16 >= -128 && off16 <= 127) {
                        emit_addi(&ctx, 8, 8, (int8_t)off16);
                    } else {
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                        emit_mov_n(&ctx, 10, 8);
                        emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));
                        emit_add_n(&ctx, 8, 8, 10);
                    }
                }

                // a9 = v_regs[rs].ptr (value to store)
                emit_l32i(&ctx, 9, 6, (uint16_t)(rs * 8));

                // Check alignment for optimal code path
                if ((off16 & 3) == 0) {
                    // Aligned: use s32i directly
                    emit_s32i(&ctx, 9, 8, 0);
                } else {
                    // Unaligned: use byte-by-byte store
                    emit_s8i(&ctx, 9, 8, 0);
                    emit_srli(&ctx, 10, 9, 8);
                    emit_s8i(&ctx, 10, 8, 1);
                    emit_srli(&ctx, 10, 9, 16);
                    emit_s8i(&ctx, 10, 8, 2);
                    emit_srli(&ctx, 10, 9, 24);
                    emit_s8i(&ctx, 10, 8, 3);
                }
                break;
            }

            case 0x80: { // LOAD.I8S Rd(u8), Ra(u8), offset(i16) - INLINE load signed byte
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Inline load signed byte
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));  // a8 = v_regs[ra].ptr (base address)

                // Add offset to base address
                if (off16 == 0) {
                    // No offset needed
                } else if (off16 >= -128 && off16 <= 127) {
                    emit_addi(&ctx, 8, 8, (int8_t)off16);
                } else {
                    // Load large offset to a10, then add
                    emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                    emit_mov_n(&ctx, 10, 8);
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));  // reload base
                    emit_add_n(&ctx, 8, 8, 10);
                }

                // Load unsigned byte
                emit_l8ui(&ctx, 9, 8, 0);  // a9 = *(uint8_t*)(a8)

                // Sign-extend from 8 to 32 bit: slli 24, then srai 24
                emit_sext_i8(&ctx, 9, 9);  // a9 = sign-extended 8-bit value

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8));

                // Store type (high word = 0 for i32)
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x81: { // LOAD.I8U Rd(u8), Ra(u8), offset(i16) - INLINE
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Inline load unsigned byte (no sign-extend needed)
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));  // a8 = v_regs[ra].ptr

                if (off16 != 0) {
                    if (off16 >= -128 && off16 <= 127) {
                        emit_addi(&ctx, 8, 8, (int8_t)off16);
                    } else {
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                        emit_mov_n(&ctx, 10, 8);
                        emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));
                        emit_add_n(&ctx, 8, 8, 10);
                    }
                }

                // Load unsigned byte (already zero-extended by L8UI)
                emit_l8ui(&ctx, 9, 8, 0);  // a9 = *(uint8_t*)(a8)

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8));

                // Store type ESPB_TYPE_I32
                emit_movi_n(&ctx, 10, 1);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x82: { // LOAD.I16S Rd(u8), Ra(u8), offset(i16) - INLINE
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Inline load signed 16-bit
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));  // a8 = v_regs[ra].ptr

                if (off16 != 0) {
                    if (off16 >= -128 && off16 <= 127) {
                        emit_addi(&ctx, 8, 8, (int8_t)off16);
                    } else {
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                        emit_mov_n(&ctx, 10, 8);
                        emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));
                        emit_add_n(&ctx, 8, 8, 10);
                    }
                }

                // Load signed 16-bit using byte loads (unaligned-safe)
                // l8ui a9, a8, 0   - load low byte (unsigned)
                emit_l8ui(&ctx, 9, 8, 0);
                // l8ui a10, a8, 1  - load high byte (unsigned)
                emit_l8ui(&ctx, 10, 8, 1);
                // slli a10, a10, 8 - shift high byte
                emit_slli(&ctx, 10, 10, 8);
                // or a9, a9, a10   - combine bytes
                emit_or(&ctx, 9, 9, 10);
                // Sign-extend from 16 to 32 bit: slli then srai
                emit_slli(&ctx, 9, 9, 16);
                emit_srai(&ctx, 9, 9, 16);  // a9 = sign-extended 16-bit value

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8));

                // Store type ESPB_TYPE_I32
                emit_movi_n(&ctx, 10, 1);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x83: { // LOAD.I16U Rd(u8), Ra(u8), offset(i16) - INLINE (unaligned-safe)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Inline load unsigned 16-bit
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));  // a8 = v_regs[ra].ptr

                if (off16 != 0) {
                    if (off16 >= -128 && off16 <= 127) {
                        emit_addi(&ctx, 8, 8, (int8_t)off16);
                    } else {
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                        emit_mov_n(&ctx, 10, 8);
                        emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));
                        emit_add_n(&ctx, 8, 8, 10);
                    }
                }

                // Load unsigned 16-bit using byte loads (unaligned-safe)
                // l8ui a9, a8, 0   - load low byte (unsigned)
                emit_l8ui(&ctx, 9, 8, 0);
                // l8ui a10, a8, 1  - load high byte (unsigned)
                emit_l8ui(&ctx, 10, 8, 1);
                // slli a10, a10, 8 - shift high byte
                emit_slli(&ctx, 10, 10, 8);
                // or a9, a9, a10   - combine bytes (already zero-extended)
                emit_or(&ctx, 9, 9, 10);

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8));

                // Store type ESPB_TYPE_I32
                emit_movi_n(&ctx, 10, 1);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x89: { // LOAD.BOOL Rd(u8), Ra(u8), offset(i16) - INLINE loads byte and normalizes to 0/1
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Inline load bool (load byte and normalize to 0/1)
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));  // a8 = v_regs[ra].ptr (base address)

                // Add offset to base address
                if (off16 == 0) {
                    // No offset needed
                } else if (off16 >= -128 && off16 <= 127) {
                    emit_addi(&ctx, 8, 8, (int8_t)off16);
                } else {
                    // Load large offset to a10, then add
                    emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                    emit_mov_n(&ctx, 10, 8);
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));  // reload base
                    emit_add_n(&ctx, 8, 8, 10);
                }

                // Load unsigned byte
                emit_l8ui(&ctx, 9, 8, 0);  // a9 = *(uint8_t*)(a8)

                // Normalize to 0/1: if (a9 != 0) a9 = 1
                // Use movi.n a10, 1; moveqz a10, a9, a9; (if a9==0, a10=a9=0, else a10=1)
                // Simpler: use comparison - MOVI a10, 0; BEQ a9, a10, skip; MOVI a9, 1; skip:
                // Or even simpler: use SNE (set if not equal) - but Xtensa may not have it
                // Simplest portable way: compare with 0 and set result
                emit_movi_n(&ctx, 10, 0);      // a10 = 0
                emit_movi_n(&ctx, 9, 1);       // a9 = 1 (assume non-zero)
                // Now need to check if original byte was 0
                // Reload byte and check
                emit_l8ui(&ctx, 7, 8, 0);      // a7 = original byte
                // MOVNEZ: if (a7 != 0) a9 = a9 (stays 1), else need to set to 0
                // Actually use MOVEQZ: if (a7 == 0) a9 = a10 (which is 0)
                emit_moveqz(&ctx, 9, 10, 7);   // if (a7 == 0) a9 = a10 (0)

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8));

                // Store type (high word = 0 for bool/i32)
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x76: { // STORE.I64 Rs(u8), Ra(u8), offset(i16)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Fast inline path for aligned 64-bit store.
                // NOTE: interpreter uses memcpy (supports unaligned). Xtensa s32i requires word alignment.
                // Keep helper fallback for unaligned offsets.
                if ((off16 & 3) == 0) {
                    // a6 = v_regs (save for restore)

                    // a8 = base pointer (low32) from v_regs[ra]
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                    // a8 += off16
                    if (off16 != 0) {
                        if (off16 >= -128 && off16 <= 127) {
                            emit_addi(&ctx, 8, 8, (int8_t)off16);
                        } else {
                            // FIX: save base address before loading offset
                            emit_mov_n(&ctx, 7, 8);  // preserve base in a7
                            emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                            emit_mov_n(&ctx, 10, 8);    // offset -> ADD.N register
                            emit_mov_n(&ctx, 8, 7);     // base -> ADD.N register
                            emit_add_n(&ctx, 8, 8, 10); // a8 = base + offset
                        }
                    }

                    // load value lo/hi from v_regs[rs]
                    emit_l32i(&ctx, 9, 6, (uint16_t)(rs * 8));
                    emit_l32i(&ctx, 10, 6, (uint16_t)(rs * 8 + 4));

                    // store to *(uint64_t*)a8 as two words
                    emit_s32i(&ctx, 9, 8, 0);
                    emit_s32i(&ctx, 10, 8, 4);

                    // restore v_regs pointer
                    break;
                }

                // Fallback: unaligned offset -> helper (memcpy semantics)
                // Call helper: espb_jit_xtensa_store_i64(v_regs, rs, ra, offset)
                // Windowed ABI mapping: callee a2..a7 <= caller a10..a15
                // a10 = v_regs
                emit_l32i(&ctx, 10, 1, 36);

                // a11 = rs
                if (rs <= 15) emit_movi_n(&ctx, 11, (int8_t)rs);
                else { emit_load_u32_to_a8(&ctx, &litpool, rs); emit_mov_n(&ctx, 11, 8); }

                // a12 = ra
                if (ra <= 15) emit_movi_n(&ctx, 12, (int8_t)ra);
                else { emit_load_u32_to_a8(&ctx, &litpool, ra); emit_mov_n(&ctx, 12, 8); }

                // a13 = offset (sign-extended i16)
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                emit_mov_n(&ctx, 13, 8);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_store_i64);

                // Restore a11 back to v_regs pointer (ABI for rest of JIT assumes a11=v_regs)
                emit_l32i(&ctx, 11, 1, 36);
                break;
            }

            case 0x84: { // LOAD.I32 Rd(u8), Ra(u8), offset(i16)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Fast inline path (aligned 32-bit load). NOTE: interpreter uses memcpy (supports unaligned),
                // but Xtensa l32i requires word alignment. Keep helper fallback for unaligned offsets.
                if ((off16 & 3) == 0) {
                    // a6 = v_regs (callee-saved across windowed calls)

                    // a8 = V_PTR(v_regs[ra]) (low32)
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                    // a8 = a8 + off16
                    if (off16 != 0) {
                        if (off16 >= -128 && off16 <= 127) {
                            emit_addi(&ctx, 8, 8, (int8_t)off16);
                        } else {
                            // a10 = (int32)off16
                            emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                            emit_mov_n(&ctx, 10, 8);
                            emit_add_n(&ctx, 8, 8, 10);
                        }
                    }

                    // a9 = *(int32_t*)a8
                    emit_l32i(&ctx, 9, 8, 0);

                    // v_regs[rd].lo = a9; v_regs[rd].hi = 0
                    uint16_t rd_off = (uint16_t)(rd * 8);
                    emit_s32i(&ctx, 9, 6, rd_off);
                    emit_movi_n(&ctx, 9, 0);
                    emit_s32i(&ctx, 9, 6, (uint16_t)(rd_off + 4));

                    // restore v_regs pointer
                    if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                    break;
                }

                // Fallback: unaligned offset -> helper (memcpy semantics)
                // Call helper: espb_jit_xtensa_load_i32(v_regs, rd, ra, offset)
                // Windowed ABI mapping: callee a2..a7 <= caller a10..a15
                // a10 = v_regs
                emit_l32i(&ctx, 10, 1, 36);

                // a11 = rd
                if (rd <= 15) emit_movi_n(&ctx, 11, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 11, 8); }

                // a12 = ra
                if (ra <= 15) emit_movi_n(&ctx, 12, (int8_t)ra);
                else { emit_load_u32_to_a8(&ctx, &litpool, ra); emit_mov_n(&ctx, 12, 8); }

                // a13 = offset (sign-extended i16)
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                emit_mov_n(&ctx, 13, 8);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_load_i32);

                // Restore a11 back to v_regs pointer (ABI for rest of JIT assumes a11=v_regs)
                emit_l32i(&ctx, 11, 1, 36);
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x86: { // LOAD.F32 Rd(u8), Ra(u8), offset(i16) (load raw f32 bits)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Same strategy as LOAD.I32:
                // - aligned => inline l32i
                // - unaligned => helper memcpy semantics
                if ((off16 & 3) == 0) {
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8)); // a8 = base pointer

                    if (off16 != 0) {
                        if (off16 >= -128 && off16 <= 127) {
                            emit_addi(&ctx, 8, 8, (int8_t)off16);
                        } else {
                            emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                            emit_mov_n(&ctx, 10, 8);
                            emit_add_n(&ctx, 8, 8, 10);
                        }
                    }

                    emit_l32i(&ctx, 9, 8, 0); // raw bits

                    uint16_t rd_off = (uint16_t)(rd * 8);
                    emit_s32i(&ctx, 9, 6, rd_off); // store to low32
                    emit_movi_n(&ctx, 9, 0);
                    emit_s32i(&ctx, 9, 6, (uint16_t)(rd_off + 4));
                    if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                    break;
                }

                // Unaligned => reuse the same helper as LOAD.I32
                emit_l32i(&ctx, 10, 1, 36);

                if (rd <= 15) emit_movi_n(&ctx, 11, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 11, 8); }

                if (ra <= 15) emit_movi_n(&ctx, 12, (int8_t)ra);
                else { emit_load_u32_to_a8(&ctx, &litpool, ra); emit_mov_n(&ctx, 12, 8); }

                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                emit_mov_n(&ctx, 13, 8);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_load_i32);

                emit_l32i(&ctx, 11, 1, 36);
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x85: { // LOAD.I64 Rd(u8), Ra(u8), offset(i16)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Fast inline path for aligned 64-bit load.
                // NOTE: interpreter uses memcpy (supports unaligned). Xtensa l32i requires word alignment.
                // We keep helper fallback for unaligned offsets.
                if ((off16 & 3) == 0) {
                    // a6 = v_regs

                    // a8 = base pointer (low32) from v_regs[ra]
                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                    // a8 += off16
                    if (off16 != 0) {
                        if (off16 >= -128 && off16 <= 127) {
                            emit_addi(&ctx, 8, 8, (int8_t)off16);
                        } else {
                            emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                            emit_mov_n(&ctx, 10, 8);
                            emit_add_n(&ctx, 8, 8, 10);
                        }
                    }

                    // load lo/hi
                    emit_l32i(&ctx, 9, 8, 0);
                    emit_l32i(&ctx, 10, 8, 4);

                    // store into v_regs[rd]
                    uint16_t rd_off = (uint16_t)(rd * 8);
                    emit_s32i(&ctx, 9, 6, rd_off);
                    emit_s32i(&ctx, 10, 6, (uint16_t)(rd_off + 4));

                    // restore v_regs pointer
                    if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                    break;
                }

                // Fallback: unaligned offset -> helper (memcpy semantics)
                // Call helper: espb_jit_xtensa_load_i64(v_regs, rd, ra, offset)
                // Windowed ABI mapping: callee a2..a7 <= caller a10..a15
                // a10 = v_regs
                emit_l32i(&ctx, 10, 1, 36);

                // a11 = rd
                if (rd <= 15) emit_movi_n(&ctx, 11, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 11, 8); }

                // a12 = ra
                if (ra <= 15) emit_movi_n(&ctx, 12, (int8_t)ra);
                else { emit_load_u32_to_a8(&ctx, &litpool, ra); emit_mov_n(&ctx, 12, 8); }

                // a13 = offset (sign-extended i16)
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                emit_mov_n(&ctx, 13, 8);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_load_i64);

                // Restore a11 back to v_regs pointer (ABI for rest of JIT assumes a11=v_regs)
                emit_l32i(&ctx, 11, 1, 36);
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0x87: { // LOAD.F64 Rd(u8), Ra(u8), offset(i16) (load raw f64 bits)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // Same strategy as LOAD.I64:
                // - aligned => inline two l32i
                // - unaligned => helper memcpy semantics (reuse load_i64)
                if ((off16 & 3) == 0) {

                    emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                    if (off16 != 0) {
                        if (off16 >= -128 && off16 <= 127) {
                            emit_addi(&ctx, 8, 8, (int8_t)off16);
                        } else {
                            emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                            emit_mov_n(&ctx, 10, 8);
                            emit_add_n(&ctx, 8, 8, 10);
                        }
                    }

                    emit_l32i(&ctx, 9, 8, 0);
                    emit_l32i(&ctx, 10, 8, 4);

                    uint16_t rd_off = (uint16_t)(rd * 8);
                    emit_s32i(&ctx, 9, 6, rd_off);
                    emit_s32i(&ctx, 10, 6, (uint16_t)(rd_off + 4));
                    if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                    break;
                }

                // Unaligned -> reuse load_i64 helper (memcpy 8 bytes)
                emit_l32i(&ctx, 10, 1, 36);

                if (rd <= 15) emit_movi_n(&ctx, 11, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 11, 8); }

                if (ra <= 15) emit_movi_n(&ctx, 12, (int8_t)ra);
                else { emit_load_u32_to_a8(&ctx, &litpool, ra); emit_mov_n(&ctx, 12, 8); }

                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                emit_mov_n(&ctx, 13, 8);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_load_i64);

                emit_l32i(&ctx, 11, 1, 36);
                if (xtensa_nospill_fastpath) xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0xCA: // CMP.EQ.I64
            case 0xCB: // CMP.NE.I64
            case 0xCC: // CMP.LT.I64S
            case 0xCD: // CMP.GT.I64S
            case 0xCE: // CMP.LE.I64S
            case 0xCF: // CMP.GE.I64S
            case 0xD0: // CMP.LT.I64U
            case 0xD1: // CMP.GT.I64U
            case 0xD2: // CMP.LE.I64U
            case 0xD3: { // CMP.GE.I64U
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                // Fast path: inline EQ/NE for I64 (very common in control flow)
                if (op == 0xCA || op == 0xCB) {
                    if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, r1) && xtensa_nospill_reg_valid(xtensa_nospill_map, r2)) {
                        const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                        const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                        const uint8_t p1_lo = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, r1);
                        const uint8_t p1_hi = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, true, r1);
                        const uint8_t p2_lo = xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, false, r2);
                        const uint8_t p2_hi = xtensa_ssa_operand_phys(xtensa_nospill_map, 1u, true, r2);
                        // XOR both halves into scratch registers, then reduce with OR.
                        const uint8_t scratch_lo = 8u;
                        const uint8_t scratch_hi = 9u;
                        emit_u8(&ctx, (uint8_t)((p2_lo << 4) | 0x00u));
                        emit_u8(&ctx, (uint8_t)((scratch_lo << 4) | p1_lo));
                        emit_u8(&ctx, 0x30);
                        emit_u8(&ctx, (uint8_t)((p2_hi << 4) | 0x00u));
                        emit_u8(&ctx, (uint8_t)((scratch_hi << 4) | p1_hi));
                        emit_u8(&ctx, 0x30);
                        emit_or(&ctx, scratch_lo, scratch_lo, scratch_hi);
                        emit_movi_n(&ctx, scratch_hi, 0);
                        emit_movi_n(&ctx, pd, 1);
                        const uint32_t is_result_true = emit_bcc_reg_placeholder(
                            &ctx, (op == 0xCA) ? 0x1u : 0x9u, scratch_lo, scratch_hi);
                        emit_movi_n(&ctx, pd, 0);
                        const uint32_t done = (uint32_t)ctx.offset;
                        patch_bcc_reg_at(ctx.buffer, is_result_true, (int32_t)done);
                        if (rd < 8u && (xtensa_nospill_map->high_clear_mask & (uint8_t)(1u << rd)) && pd_hi != 0xFF)
                            emit_movi_n(&ctx, pd_hi, 0);
                        emit_flush_words(&ctx);
                        break;
                    }
                    uint16_t rd_off = (uint16_t)(rd * 8);

                    // Compare low32
                    emit_l32i(&ctx, 8, 6, (uint16_t)(r1 * 8));
                    emit_l32i(&ctx, 9, 6, (uint16_t)(r2 * 8));

                    // Default result = (op==NE) ? 0 : 0
                    emit_movi_n(&ctx, 10, 0);

                    if (op == 0xCA) {
                        // EQ: if (lo !=) -> false; if (hi !=) -> false; else true
                        // if lo != -> end
                        uint32_t br_lo_ne = emit_bcc_a8_a9_placeholder(&ctx, 0x9); // bne
                        // if hi != -> end
                        emit_l32i(&ctx, 8, 6, (uint16_t)(r1 * 8 + 4));
                        emit_l32i(&ctx, 9, 6, (uint16_t)(r2 * 8 + 4));
                        uint32_t br_hi_ne = emit_bcc_a8_a9_placeholder(&ctx, 0x9); // bne

                        // equal => set1
                        emit_movi_n(&ctx, 10, 1);
                        uint32_t end_pos = (uint32_t)ctx.offset;

                        // store
                        emit_s32i(&ctx, 10, 6, rd_off);
                        emit_movi_n(&ctx, 8, 0);
                        emit_s32i(&ctx, 8, 6, (uint16_t)(rd_off + 4));

                        emit_flush_words(&ctx);
                        patch_bcc_a8_a9_at(ctx.buffer, br_lo_ne, (int32_t)end_pos);
                        patch_bcc_a8_a9_at(ctx.buffer, br_hi_ne, (int32_t)end_pos);
                        break;
                    } else {
                        // NE: if (lo !=) -> true; else if (hi !=) -> true; else false
                        uint32_t br_lo_ne = emit_bcc_a8_a9_placeholder(&ctx, 0x9); // bne -> set1
                        // hi compare
                        emit_l32i(&ctx, 8, 6, (uint16_t)(r1 * 8 + 4));
                        emit_l32i(&ctx, 9, 6, (uint16_t)(r2 * 8 + 4));
                        uint32_t br_hi_ne = emit_bcc_a8_a9_placeholder(&ctx, 0x9); // bne -> set1
                        // fallthrough false
                        uint32_t j_end = emit_j_placeholder(&ctx);

                        uint32_t set1_pos = (uint32_t)ctx.offset;
                        emit_movi_n(&ctx, 10, 1);
                        uint32_t end_pos = (uint32_t)ctx.offset;

                        emit_s32i(&ctx, 10, 6, rd_off);
                        emit_movi_n(&ctx, 8, 0);
                        emit_s32i(&ctx, 8, 6, (uint16_t)(rd_off + 4));

                        emit_flush_words(&ctx);
                        patch_bcc_a8_a9_at(ctx.buffer, br_lo_ne, (int32_t)set1_pos);
                        patch_bcc_a8_a9_at(ctx.buffer, br_hi_ne, (int32_t)set1_pos);
                        patch_j_at(ctx.buffer, j_end, (int32_t)(end_pos - (j_end + 3u)));
                        break;
                    }
                }

                // Slow path: call helper for other I64 comparisons
                // Windowed ABI mapping: callee a2..a7 <= caller a10..a15
                // a10 = v_regs
                emit_l32i(&ctx, 10, 1, 36);

                // a11 = opcode (use l32r for values > 95 as movi.n has limited range -32..95)
                if (op <= 95) {
                    emit_movi_n(&ctx, 11, (int8_t)op);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, op);
                    emit_mov_n(&ctx, 11, 8);
                }

                // a12 = rd
                if (rd <= 15) emit_movi_n(&ctx, 12, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 12, 8); }

                // a13 = r1
                if (r1 <= 15) emit_movi_n(&ctx, 13, (int8_t)r1);
                else { emit_load_u32_to_a8(&ctx, &litpool, r1); emit_mov_n(&ctx, 13, 8); }

                // a14 = r2
                if (r2 <= 15) emit_movi_n(&ctx, 14, (int8_t)r2);
                else { emit_load_u32_to_a8(&ctx, &litpool, r2); emit_mov_n(&ctx, 14, 8); }

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_xtensa_cmp_i64);

                // Restore the generated-code convention used by helper paths.
                emit_l32i(&ctx, 11, 1, 36);
                break;
            }

            case 0xE0: // CMP.EQ.F32
            case 0xE1: // CMP.NE.F32
            case 0xE2: // CMP.LT.F32
            case 0xE3: // CMP.GT.F32
            case 0xE4: // CMP.LE.F32
            case 0xE5: { // CMP.GE.F32
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                void* helper = NULL;
                switch (op) {
                    case 0xE0: helper = (void*)jit_helper_cmp_eq_f32; break;
                    case 0xE1: helper = (void*)jit_helper_cmp_ne_f32; break;
                    case 0xE2: helper = (void*)jit_helper_cmp_lt_f32; break;
                    case 0xE3: helper = (void*)jit_helper_cmp_gt_f32; break;
                    case 0xE4: helper = (void*)jit_helper_cmp_le_f32; break;
                    case 0xE5: helper = (void*)jit_helper_cmp_ge_f32; break;
                    default: ctx.error = true; break;
                }
                if (ctx.error) break;

                emit_l32i(&ctx, 10, 6, (uint16_t)(r1 * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(r2 * 8));

                emit_call_helper(&ctx, &litpool, helper);

                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0xE6: // CMP.EQ.F64
            case 0xE7: // CMP.NE.F64
            case 0xE8: // CMP.LT.F64
            case 0xE9: // CMP.GT.F64
            case 0xEA: // CMP.LE.F64
            case 0xEB: { // CMP.GE.F64
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r1 = *pc++;
                uint8_t r2 = *pc++;

                void* helper = NULL;
                switch (op) {
                    case 0xE6: helper = (void*)jit_helper_cmp_eq_f64; break;
                    case 0xE7: helper = (void*)jit_helper_cmp_ne_f64; break;
                    case 0xE8: helper = (void*)jit_helper_cmp_lt_f64; break;
                    case 0xE9: helper = (void*)jit_helper_cmp_gt_f64; break;
                    case 0xEA: helper = (void*)jit_helper_cmp_le_f64; break;
                    case 0xEB: helper = (void*)jit_helper_cmp_ge_f64; break;
                    default: ctx.error = true; break;
                }
                if (ctx.error) break;

                emit_l32i(&ctx, 10, 6, (uint16_t)(r1 * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(r1 * 8 + 4));
                emit_l32i(&ctx, 12, 6, (uint16_t)(r2 * 8));
                emit_l32i(&ctx, 13, 6, (uint16_t)(r2 * 8 + 4));

                emit_call_helper(&ctx, &litpool, helper);

                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 10, 0);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0xBD: { // INTTOPTR Rd(u8), Rs(u8) - Convert I32 to PTR
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // PTR is stored as low32 address, high32 must be 0
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));        // a8 = v_regs[rs].lo
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));        // v_regs[rd].lo = a8
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8 + 4));    // v_regs[rd].hi = 0
                break;
            }

            case 0xBE: // SELECT.I32
            case 0xBF: // SELECT.I64
            case 0xD4: // SELECT.F32
            case 0xD5: // SELECT.F64
            case 0xD6: { // SELECT.PTR
                // Rd = Rcond ? Rtrue : Rfalse
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t r_cond = *pc++;
                uint8_t r_true = *pc++;
                uint8_t r_false = *pc++;

                /*
                 * Native execution at a spill instruction for SELECT.I32
                 * (0xBE) and SELECT.I64 (0xBF): the branchy lowering reads
                 * the condition and both arms from their resident physical
                 * registers and publishes the selected arm straight to the
                 * result's spill slot or physical registers plus the Value[]
                 * mirror, so both staging sides are skipped. The predicate
                 * verified the map shape; any mismatch here is a defect.
                 * The generic post-block zeroes the Value[] high word and
                 * the result high register of 32-bit results, so 0xBE only
                 * mirrors the low word.
                 */
                if (xtensa_nospill_fastpath &&
                    (op == 0xBEu || op == 0xBFu) &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_current_spill &&
                    xtensa_ssa_native_spill_exec) {
                    const uint8_t sel_si = xtensa_nospill_map->ssa_current_index;
                    const bool sel_wide = (op == 0xBFu);
                    const uint8_t sel_pc_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r_cond);
                    const uint8_t sel_pt_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 1u, false, r_true);
                    const uint8_t sel_pf_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 2u, false, r_false);
                    const uint8_t sel_pt_hi = sel_wide ?
                        xtensa_ssa_operand_phys(
                            xtensa_nospill_map, 1u, true, r_true) : 0u;
                    const uint8_t sel_pf_hi = sel_wide ?
                        xtensa_ssa_operand_phys(
                            xtensa_nospill_map, 2u, true, r_false) : 0u;
                    const uint16_t sel_slot =
                        xtensa_nospill_map->ssa_insn_result_spills[sel_si][0];
                    uint8_t sel_pd_lo = 0u;
                    uint8_t sel_pd_hi = 0u;
                    const bool sel_resident =
                        sel_slot == ESPB_XTENSA_SSA_NO_SPILL;
                    if (sel_resident) {
                        sel_pd_lo = xtensa_ssa_result_phys(
                            xtensa_nospill_map, 0u, false, rd);
                        sel_pd_hi = sel_wide ?
                            xtensa_ssa_result_phys(
                                xtensa_nospill_map, 0u, true, rd) : 0u;
                    }
                    if (sel_pc_lo >= 16u || sel_pt_lo >= 16u ||
                        sel_pf_lo >= 16u ||
                        (sel_wide && (sel_pt_hi >= 16u || sel_pf_hi >= 16u)) ||
                        (sel_resident &&
                         (sel_pd_lo >= 16u ||
                          (sel_wide && sel_pd_hi >= 16u)))) {
                        ESP_LOGE(TAG, "SSA-SELECT-SPILL-REJECT bc=%u op=0x%02x rd=%u slot=%u pd=%u/%u pc=%u pt=%u/%u pf=%u/%u",
                                 (unsigned)last_off, (unsigned)op,
                                 (unsigned)rd, (unsigned)sel_slot,
                                 (unsigned)sel_pd_lo, (unsigned)sel_pd_hi,
                                 (unsigned)sel_pc_lo, (unsigned)sel_pt_lo,
                                 (unsigned)sel_pt_hi, (unsigned)sel_pf_lo,
                                 (unsigned)sel_pf_hi);
                        ctx.error = true;
                        break;
                    }
                    /* Keep the branch condition in reserved a8, then write
                       the false arm first; the opposite arm is skipped
                       before its source could be overwritten. Each arm
                       also publishes its own Value[] mirror from registers
                       that are still live inside the arm. */
                    const uint8_t sel_mir_lo =
                        sel_resident ? sel_pd_lo : sel_pf_lo;
                    const uint8_t sel_mir_hi =
                        sel_resident ? sel_pd_hi : sel_pf_hi;
                    emit_mov_n(&ctx, 8, sel_pc_lo);
                    const uint32_t sel_br = emit_bnez_n_a8_placeholder(&ctx);
                    if (sel_resident) {
                        emit_mov_n(&ctx, sel_pd_lo, sel_pf_lo);
                        if (sel_wide) {
                            emit_mov_n(&ctx, sel_pd_hi, sel_pf_hi);
                        }
                    } else {
                        emit_s32i(&ctx, sel_pf_lo, 1,
                                  (uint16_t)(64 + sel_slot * 8));
                        if (sel_wide) {
                            emit_s32i(&ctx, sel_pf_hi, 1,
                                      (uint16_t)(64 + sel_slot * 8 + 4));
                        }
                    }
                    emit_s32i(&ctx, sel_mir_lo, 6, (uint16_t)(rd * 8));
                    if (sel_wide) {
                        emit_s32i(&ctx, sel_mir_hi, 6,
                                  (uint16_t)(rd * 8 + 4));
                    }
                    const uint32_t sel_j = emit_j_placeholder(&ctx);
                    const uint32_t sel_true_pos = (uint32_t)ctx.offset;
                    if (sel_resident) {
                        emit_mov_n(&ctx, sel_pd_lo, sel_pt_lo);
                        if (sel_wide) {
                            emit_mov_n(&ctx, sel_pd_hi, sel_pt_hi);
                        }
                    } else {
                        emit_s32i(&ctx, sel_pt_lo, 1,
                                  (uint16_t)(64 + sel_slot * 8));
                        if (sel_wide) {
                            emit_s32i(&ctx, sel_pt_hi, 1,
                                      (uint16_t)(64 + sel_slot * 8 + 4));
                        }
                    }
                    emit_s32i(&ctx, sel_mir_lo, 6, (uint16_t)(rd * 8));
                    if (sel_wide) {
                        emit_s32i(&ctx, sel_mir_hi, 6,
                                  (uint16_t)(rd * 8 + 4));
                    }
                    const uint32_t sel_end_pos = (uint32_t)ctx.offset;
                    emit_flush_words(&ctx);
                    patch_bnez_n_a8_at(&ctx, sel_br,
                        (int32_t)sel_true_pos - (int32_t)(sel_br + 2u));
                    patch_j_at(ctx.buffer, sel_j,
                        (int32_t)(sel_end_pos - (sel_j + 3u)));
                    break;
                }

                // SELECT.PTR: use helper to avoid subtle issues when pointer values are materialized via INTTOPTR/LDC.
                // Helper copies full Value slot.
                if (op == 0xD6 &&
                    !(xtensa_nospill_fastpath &&
                      xtensa_nospill_map->ssa_current_valid &&
                      !xtensa_nospill_map->ssa_current_spill &&
                      xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                      xtensa_nospill_reg_valid(xtensa_nospill_map, r_cond) &&
                      xtensa_nospill_reg_valid(xtensa_nospill_map, r_true) &&
                      xtensa_nospill_reg_valid(xtensa_nospill_map, r_false))) {
                    /*
                     * The helper consumes Value[] directly. A non-SSA
                     * compatibility function may still have dirty operands
                     * in the local Xtensa vcache, so commit them before the
                     * helper observes the frame. Flush again after the call
                     * to discard any cached pre-SELECT copy of rd.
                     */
                    XTENSA_VCACHE_FLUSH();
                    // a10 = stable v_regs base (a6), including frameless NO_SPILL leaves.
                    emit_mov_n(&ctx, 10, 6);

                    // a11 = rd
                    if (rd <= 15) emit_movi_n(&ctx, 11, (int8_t)rd);
                    else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 11, 8); }

                    // a12 = r_cond
                    if (r_cond <= 15) emit_movi_n(&ctx, 12, (int8_t)r_cond);
                    else { emit_load_u32_to_a8(&ctx, &litpool, r_cond); emit_mov_n(&ctx, 12, 8); }

                    // a13 = r_true
                    if (r_true <= 15) emit_movi_n(&ctx, 13, (int8_t)r_true);
                    else { emit_load_u32_to_a8(&ctx, &litpool, r_true); emit_mov_n(&ctx, 13, 8); }

                    // a14 = r_false
                    if (r_false <= 15) emit_movi_n(&ctx, 14, (int8_t)r_false);
                    else { emit_load_u32_to_a8(&ctx, &litpool, r_false); emit_mov_n(&ctx, 14, 8); }

                    // Load helper into a8 last (a8 is scratch above)
                    emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)&espb_jit_xtensa_select);
                    emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                    // Restore the conventional v_regs alias from the stable base.
                    emit_mov_n(&ctx, 11, 6);
                    XTENSA_VCACHE_FLUSH();
                    break;
                }

                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    !xtensa_nospill_map->ssa_current_spill &&
                    (op == 0xBE || op == 0xBF || op == 0xD6) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, rd) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, r_cond) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, r_true) &&
                    xtensa_nospill_reg_valid(xtensa_nospill_map, r_false)) {
                    const uint8_t pd_lo = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, false, rd);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(
                        xtensa_nospill_map, 0u, true, rd);
                    const uint8_t pc_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 0u, false, r_cond);
                    const uint8_t pt_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 1u, false, r_true);
                    const uint8_t pt_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 1u, true, r_true);
                    const uint8_t pf_lo = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 2u, false, r_false);
                    const uint8_t pf_hi = xtensa_ssa_operand_phys(
                        xtensa_nospill_map, 2u, true, r_false);
                    if (pd_lo >= 16u || pc_lo >= 16u ||
                        pt_lo >= 16u || pf_lo >= 16u) {
                        ctx.error = true;
                        break;
                    }
                    JIT_LOGD(TAG, "[SELECT-MAP] func=%u bc=%u op=0x%02x rd=%u cond=%u true=%u false=%u phys=%u,%u,%u,%u hi=%u,%u,%u idx=%u alias=%u/%u",
                             (unsigned)func_idx, (unsigned)last_off,
                             (unsigned)op, (unsigned)rd, (unsigned)r_cond,
                             (unsigned)r_true, (unsigned)r_false,
                             (unsigned)pd_lo, (unsigned)pc_lo,
                             (unsigned)pt_lo, (unsigned)pf_lo,
                             (unsigned)pd_hi, (unsigned)pt_hi, (unsigned)pf_hi,
                             (unsigned)xtensa_nospill_map->ssa_current_index,
                             (unsigned)(pd_lo == pt_lo), (unsigned)(pd_lo == pf_lo));
                    /* Keep the branch condition in reserved a8, then write the
                       false arm first. This ordering is alias-safe even when pd
                       coalesces with pf or pt: the opposite arm is skipped before
                       its source could be overwritten. */
                    emit_mov_n(&ctx, 8, pc_lo);
                    const uint32_t br_true = emit_bnez_n_a8_placeholder(&ctx);
                    emit_mov_n(&ctx, pd_lo, pf_lo);
                    if (op == 0xBF || op == 0xD6) {
                        if (pd_hi >= 16u || pt_hi >= 16u ||
                            pf_hi >= 16u) { ctx.error = true; break; }
                        emit_mov_n(&ctx, pd_hi, pf_hi);
                    } else if (pd_hi < 16u) {
                        emit_movi_n(&ctx, pd_hi, 0);
                    }
                    const uint32_t j_end = emit_j_placeholder(&ctx);
                    const uint32_t true_pos = (uint32_t)ctx.offset;
                    emit_mov_n(&ctx, pd_lo, pt_lo);
                    if (op == 0xBF || op == 0xD6) {
                        emit_mov_n(&ctx, pd_hi, pt_hi);
                    } else if (pd_hi < 16u) {
                        emit_movi_n(&ctx, pd_hi, 0);
                    }
                    const uint32_t end_pos = (uint32_t)ctx.offset;
                    emit_flush_words(&ctx);
                    {
                        const int32_t delta = (int32_t)true_pos - (int32_t)(br_true + 2u);
                        patch_bnez_n_a8_at(&ctx, br_true, delta);
                    }
                    patch_j_at(ctx.buffer, j_end, (int32_t)(end_pos - (j_end + 3u)));
                    break;
                }

                uint16_t rd_off = (uint16_t)(rd * 8);
                uint16_t cond_off = (uint16_t)(r_cond * 8);
                uint16_t true_off = (uint16_t)(r_true * 8);
                uint16_t false_off = (uint16_t)(r_false * 8);

                // Inline select: load cond.i32, branch, copy 8 bytes
                // Do NOT rely on a11 always being v_regs here; load stable v_regs pointer from stack slot +8.

                // a8 = cond low32
                emit_l32i(&ctx, 8, 6, cond_off);

                // if (a8 == 0) goto false_path
                uint32_t br_false = emit_beqz_n_a8_placeholder(&ctx);

                // true path: copy r_true -> rd
                emit_l32i(&ctx, 9, 6, true_off);
                emit_l32i(&ctx, 10, 6, (uint16_t)(true_off + 4));
                emit_s32i(&ctx, 9, 6, rd_off);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd_off + 4));
                uint32_t j_end = emit_j_placeholder(&ctx);

                // false label
                uint32_t false_pos = (uint32_t)ctx.offset;
                emit_l32i(&ctx, 9, 6, false_off);
                emit_l32i(&ctx, 10, 6, (uint16_t)(false_off + 4));
                emit_s32i(&ctx, 9, 6, rd_off);
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd_off + 4));

                uint32_t end_pos = (uint32_t)ctx.offset;

                // Patch
                emit_flush_words(&ctx);
                {
                    uint32_t pc_after = br_false + 2u;
                    int32_t delta = (int32_t)false_pos - (int32_t)pc_after;
                    patch_beqz_n_a8_at(ctx.buffer, br_false, delta);
                }
                patch_j_at(ctx.buffer, j_end, (int32_t)(end_pos - (j_end + 3u)));
                break;
            }

            case 0x0A: { // CALL local_func_idx(u16)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint16_t local_func_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);
                pc += 2;

                /*
                 * Local-call helpers copy arguments from Value[]. Commit any
                 * dirty legacy vcache entries before exposing that frame;
                 * after the call, discard cached copies so the returned v0
                 * and any live-through values are reloaded from the frame.
                 */
                XTENSA_VCACHE_FLUSH();

                JIT_LOGI(TAG, "[CALL] Generating call to local_func_idx=%u at bc_off=%zu", 
                         (unsigned)local_func_idx, (size_t)(pc - start - 3));

                // Call helper: jit_call_espb_function_xtensa(instance, local_func_idx, v_regs)
                // In the NO_SPILL path, materialize only arguments and values live
                // across this call. The helper copies args into a separate callee
                // frame and writes at most the return Value to caller v_regs[0].
                const XtensaNoSpillCallSite* no_spill_call = NULL;
                if (xtensa_nospill_fastpath) {
                    for (uint8_t ci = 0; ci < xtensa_nospill_map->call_count; ++ci) {
                        if (xtensa_nospill_map->calls[ci].offset == (uint16_t)last_off) {
                            no_spill_call = &xtensa_nospill_map->calls[ci];
                            break;
                        }
                    }
                    if (!no_spill_call || !xtensa_nospill_map->ssa_current_valid ||
                        !xtensa_nospill_map->ssa_insn_phys_maps) {
                        ctx.error = true;
                        break;
                    }
                    /*
                     * Materialize the exact SSA locations at the CALL boundary.
                     * The old bytecode-register phys_lo[] view is not valid for
                     * per-instruction SSA allocations and was the source of the
                     * missing CALL argument/live-through values.
                     */
                    xtensa_ssa_barrier_save_to_vregs(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }

                                bool direct_candidate = false;
                bool direct_register_abi = false;
                void* direct_entry = NULL;
                /* Callee analysis has large barrier tables; keep this temporary map off-stack.
                   Allocation failure only disables the direct-call fast path. */
                XtensaNoSpillMap* direct_callee_map = NULL;
                bool direct_callee_nospill = false;
                uint16_t direct_needed_regs = 0;
                uint16_t direct_frame_bytes = 0;
                uint8_t direct_num_args = 0;
                uint8_t direct_num_returns = 0;
                const EspbModule* call_module = instance ? instance->module : NULL;
                /*
                 * The register-only callee ABI is safe only when the caller
                 * has an SSA CALL-boundary map too. A legacy caller may keep
                 * dirty values in its vcache; although the generic cache is
                 * flushed above, its Value[] lifetime and the internal
                 * register-return contract are not jointly modelled there.
                 * Keep legacy callers on the dispatcher ABI. SSA callers
                 * still use the direct physical-register path.
                 */
                if (xtensa_nospill_fastpath && no_spill_call != NULL && call_module &&
                    local_func_idx < call_module->num_functions &&
                    call_module->function_bodies &&
                    call_module->function_signature_indices && call_module->signatures) {
                    const uint16_t sig_idx = call_module->function_signature_indices[local_func_idx];
                    if (sig_idx < call_module->num_signatures) {
                        EspbFunctionBody* direct_callee = &call_module->function_bodies[local_func_idx];
                        const EspbFuncSignature* direct_sig = &call_module->signatures[sig_idx];
                        direct_num_args = direct_sig->num_params;
                        direct_num_returns = direct_sig->num_returns;
                        bool direct_types_supported = true;
                        for (uint8_t t = 0; t < direct_num_args; ++t) {
                            const EspbValueType type = direct_sig->param_types ? direct_sig->param_types[t] : ESPB_TYPE_UNKNOWN;
                            if (!((type >= ESPB_TYPE_I8 && type <= ESPB_TYPE_U64) || type == ESPB_TYPE_PTR || type == ESPB_TYPE_BOOL)) direct_types_supported = false;
                        }
                        for (uint8_t t = 0; t < direct_num_returns; ++t) {
                            const EspbValueType type = direct_sig->return_types ? direct_sig->return_types[t] : ESPB_TYPE_UNKNOWN;
                            if (!((type >= ESPB_TYPE_I8 && type <= ESPB_TYPE_U64) || type == ESPB_TYPE_PTR || type == ESPB_TYPE_BOOL)) direct_types_supported = false;
                        }
                        direct_needed_regs = direct_callee->header.num_virtual_regs;
                        const uint16_t max_used = (uint16_t)direct_callee->header.max_reg_used + 1u;
                        if (direct_needed_regs == 0 || direct_needed_regs > 256u) direct_needed_regs = 256u;
                        if (max_used > direct_needed_regs) direct_needed_regs = max_used;
                        if (direct_callee->jit_ssa_frame_regs > direct_needed_regs)
                            direct_needed_regs = direct_callee->jit_ssa_frame_regs;
                        if (direct_needed_regs < direct_num_args) direct_needed_regs = direct_num_args;
                        if (direct_needed_regs == 0) direct_needed_regs = 1;
                        direct_frame_bytes = (uint16_t)((direct_needed_regs * sizeof(Value) + 15u) & ~15u);
                        direct_entry = direct_callee->is_jit_compiled ? direct_callee->jit_code : NULL;
                        if (direct_callee->is_jit_compiled && direct_callee->jit_internal_abi &&
                            direct_callee->jit_code_internal &&
                            direct_callee->jit_num_args == direct_num_args &&
                            direct_num_args <= 3u && direct_num_returns <= 1u) {
                            direct_entry = direct_callee->jit_code_internal;
                            direct_register_abi = true;
                        }
                        /* A compact outgoing frame is safe only when the callee's
                           NO_SPILL analysis proves every virtual-register live-in.
                           Then slots never read before a write need not be cleared. */
                        direct_callee_map = (XtensaNoSpillMap*)heap_caps_calloc(
                            1, sizeof(XtensaNoSpillMap), MALLOC_CAP_8BIT);
                        direct_callee_nospill = direct_callee_map &&
                            xtensa_try_build_nospill_map(instance, direct_callee, direct_callee_map) &&
                            direct_callee_map->barrier_count == 0;
                        /* A self-recursive function can target its own code buffer
                           before jit_code is published in the module. The buffer
                           address is stable for the lifetime of this compilation. */
                        /* Self-recursive CALL8 currently re-enters the same generated
                           frame while its outgoing window/Value[] area overlaps the
                           caller's live frame. Keep recursion on the ABI-safe dispatcher
                           until recursive frame ownership is explicitly modelled. */
                        const bool direct_self_recursive = (direct_callee == body);
                        if (!direct_entry && direct_self_recursive)
                            direct_entry = buffer;
                        /*
                         * The register-only entry is a distinct, verified ABI:
                         * it is emitted only for leaf functions with no barriers
                         * and no SSA spills. It avoids constructing a Value[]
                         * frame entirely, so it is profitable even though the
                         * older stack-frame CALL8 path was not.
                         *
                         * Keep the general frame path disabled until its own
                         * paired benchmark demonstrates a win.
                         */
                        /* Only the register-only ABI has a demonstrated safe
                           win. The general Value[] CALL8 frame path remains disabled
                           until its own paired benchmark proves correctness and speed. */
                        direct_candidate =
                            direct_register_abi && direct_types_supported &&
                            !direct_self_recursive && direct_entry != NULL &&
                            direct_call_sites < 2u && direct_needed_regs <= 128u &&
                            direct_num_args <= 3u && direct_num_returns <= 1u;
                    }
                }
                if (direct_candidate) {
                    ++direct_call_sites;
                    JIT_LOGD(TAG, "[XTENSA-DIRECT] caller=%u callee=%u regs=%u frame=%u args=%u returns=%u nospill=%u entry=%p",
                             (unsigned)func_idx, (unsigned)local_func_idx,
                             (unsigned)direct_needed_regs, (unsigned)direct_frame_bytes,
                             (unsigned)direct_num_args, (unsigned)direct_num_returns,
                             (unsigned)(xtensa_nospill_fastpath ? 1u : 0u), direct_entry);
                    if (direct_register_abi) {
                        JIT_LOGD(TAG, "[XTENSA-ABI-CALL] caller=%u callee=%u args=%u returns=%u",
                                 (unsigned)func_idx, (unsigned)local_func_idx,
                                 (unsigned)direct_num_args, (unsigned)direct_num_returns);
                        /* CALLX8 rotates caller a10-a15 into callee a2-a7.
                           No Value[] argument frame or dispatcher is involved. */
                        for (uint8_t a = 0; a < direct_num_args; ++a) {
                            const uint16_t off = (uint16_t)(a * sizeof(Value));
                            emit_l32i(&ctx, (uint8_t)(10u + a * 2u), 6, off);
                            emit_l32i(&ctx, (uint8_t)(11u + a * 2u), 6, (uint16_t)(off + 4u));
                        }
                        emit_call_direct_entry(&ctx, &litpool, direct_entry);
                        if (direct_num_returns > 0) {
                            emit_s32i(&ctx, 10, 6, 0);
                            emit_s32i(&ctx, 11, 6, 4);
                        }
                    } else {
                    const uint16_t direct_stack_bytes = (uint16_t)(direct_frame_bytes + 32u);
                    /* Xtensa windowed ABI: reserve the 32-byte call8 spill area below the outgoing argument area, as libffi's ffi_call_SYSV does. */
                    emit_addi_large(&ctx, 1, -(int32_t)direct_stack_bytes);
                    emit_addi(&ctx, 11, 1, 32);
                    /* Caller A10 is saved above the original SP. Include the complete
                       outgoing frame and call window when reloading it before CALLX8. */
                    emit_l32i(&ctx, 10, 1, (uint16_t)(direct_stack_bytes + 32u));
                    emit_movi_n(&ctx, 9, 0);
                    /* Clear only NO_SPILL live-ins not supplied as arguments.
                       All other slots are provably overwritten before use. */
                    if (direct_callee_map->ssa_insn_phys_maps) {
                        for (uint16_t r = direct_num_args;
                             r < direct_needed_regs && r < 64u; ++r) {
                            const uint64_t bit = UINT64_C(1) << r;
                            if (!(direct_callee_map->ssa_entry_arg_mask & bit)) continue;
                            emit_s32i(&ctx, 9, 11, (uint16_t)(r * sizeof(Value)));
                            emit_s32i(&ctx, 9, 11, (uint16_t)(r * sizeof(Value) + 4u));
                        }
                    } else {
                        for (uint16_t r = direct_num_args;
                             r < direct_needed_regs && r < 8u; ++r) {
                            const uint8_t bit = (uint8_t)(1u << r);
                            if (direct_callee_map->livein_lo & bit)
                                emit_s32i(&ctx, 9, 11, (uint16_t)(r * sizeof(Value)));
                            if (direct_callee_map->livein_hi & bit)
                                emit_s32i(&ctx, 9, 11, (uint16_t)(r * sizeof(Value) + 4u));
                        }
                    }
                    for (uint8_t a = 0; a < direct_num_args; ++a) {
                        const uint16_t off = (uint16_t)(a * sizeof(Value));
                        emit_l32i(&ctx, 8, 6, off);
                        emit_s32i(&ctx, 8, 11, off);
                        emit_l32i(&ctx, 8, 6, (uint16_t)(off + 4u));
                        emit_s32i(&ctx, 8, 11, (uint16_t)(off + 4u));
                    }
                    /* Keep the 32-byte CALLX8 register-window spill area at
                       [SP, SP+31]. The callee Value[] frame starts at SP+32.
                       Moving SP up before CALLX8 aliases the spill area with
                       Value[0] and corrupts both arguments and return data. */
                    emit_call_direct_entry(&ctx, &litpool, direct_entry);
                    /* The caller's original A10/A11 are above the frame and
                       the 32-byte outgoing window area. */
                    emit_l32i(&ctx, 10, 1, (uint16_t)(direct_frame_bytes + 64u));
                    emit_l32i(&ctx, 11, 1, (uint16_t)(direct_frame_bytes + 68u));
                    if (direct_num_returns > 0) {
                        emit_l32i(&ctx, 8, 1, 32);
                        emit_l32i(&ctx, 9, 1, 36);
                        emit_s32i(&ctx, 8, 6, 0);
                        emit_s32i(&ctx, 9, 6, 4);
                    }
                    emit_addi_large(&ctx, 1, (int32_t)direct_frame_bytes + 32);
                    emit_l32i(&ctx, 6, 1, 36);
                    }
                } else {
                    emit_l32i(&ctx, 10, 1, 32);
                    emit_load_u32_to_a8(&ctx, &litpool, local_func_idx);
                    emit_mov_n(&ctx, 11, 8);
                    emit_l32i(&ctx, 12, 1, 36);
                    /*
                     * Pass the saved context-slot addresses too. If the
                     * execution-boundary TLS context repairs either pointer,
                     * write it back before emit_call_helper restores a6. This
                     * keeps the resumed caller and any later local CALL on the
                     * same instance/Value[] context.
                     * The final 32 bytes of the caller's frame remain reserved for CALL8 spills.
                     */
                    emit_mov_n(&ctx, 13, 1);
                    emit_addi_large(&ctx, 13, 32);
                    emit_mov_n(&ctx, 14, 1);
                    emit_addi_large(&ctx, 14, 36);
                    emit_call_helper(&ctx, &litpool, (void*)&jit_call_espb_function_xtensa);
                    /*
                     * Restore both generated-code aliases of Value[] from the
                     * untouched original frame before the SSA barrier reload.
                     */
                    emit_l32i(&ctx, 11, 1, 36);
                    emit_l32i(&ctx, 6, 1, 36);
                }
                if (xtensa_nospill_fastpath && no_spill_call) {
                    const uint8_t boundary_index = xtensa_nospill_map->ssa_current_index;
                    const uint16_t reload_index = (uint16_t)boundary_index + 1u;
                    if (!xtensa_nospill_map->ssa_current_valid ||
                        reload_index >= xtensa_nospill_map->ssa_insn_count) {
                        ctx.error = true;
                    } else {
                        xtensa_ssa_barrier_reload_from_vregs(
                            &ctx, xtensa_nospill_map,
                            boundary_index, reload_index);
                    }
                }
                xtensa_free_nospill_map(direct_callee_map);
                XTENSA_VCACHE_FLUSH();
                break;
            }

            case 0x0B: { // CALL_INDIRECT Rfunc(u8), type_idx(u16)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t r_func_idx = *pc++;
                uint16_t expected_type_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);
                pc += 2;

                JIT_LOGI(TAG, "[CALL_INDIRECT] Generating indirect call via v_regs[%u] at bc_off=%zu", 
                         (unsigned)r_func_idx, (size_t)(pc - start - 4));

                // ИСПРАВЛЕНО: Используем espb_jit_call_indirect вместо jit_call_espb_function_xtensa
                // Это позволяет обрабатывать как прямые local_func_idx, так и указатели в data segment
                // (аналогично логике интерпретатора op_0x0B и исправлению для RISC-V JIT)
                
                // Call helper: espb_jit_call_indirect(instance, func_idx_or_ptr, type_idx, v_regs, num_virtual_regs, func_idx_reg)
                // Windowed ABI: callee a2..a7 <= caller a10..a15

                // Preserve v_regs pointer

                // a10 = instance (from stack slot 4)
                emit_l32i(&ctx, 10, 1, 32);

                // a11 = func_idx_or_ptr from v_regs[r_func_idx]
                emit_l32i(&ctx, 11, 6, (uint16_t)(r_func_idx * 8));

                // a12 = type_idx
                if (expected_type_idx <= 15) {
                    emit_movi_n(&ctx, 12, (int8_t)expected_type_idx);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, expected_type_idx);
                    emit_mov_n(&ctx, 12, 8);
                }

                // a13 = v_regs
                emit_mov_n(&ctx, 13, 6);

                // a14 = num_vregs
                if (num_vregs <= 15) {
                    emit_movi_n(&ctx, 14, (int8_t)num_vregs);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, num_vregs);
                    emit_mov_n(&ctx, 14, 8);
                }

                // a15 = func_idx_reg
                if (r_func_idx <= 15) {
                    emit_movi_n(&ctx, 15, (int8_t)r_func_idx);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, r_func_idx);
                    emit_mov_n(&ctx, 15, 8);
                }

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_call_indirect);

                // Restore a11 back to v_regs pointer
                break;
            }

            case 0x0D: { // CALL_INDIRECT_PTR Rfunc_ptr(u8), type_idx(u16)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rptr = *pc++;
                uint16_t type_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);
                pc += 2;

                JIT_LOGI(TAG, "[CALL_INDIRECT_PTR] Generating indirect ptr call via v_regs[%u], type_idx=%u at bc_off=%zu", 
                         (unsigned)rptr, (unsigned)type_idx, (size_t)(pc - start - 4));

                // Call helper: espb_jit_call_indirect_ptr(instance, target_ptr, type_idx, v_regs, num_virtual_regs, func_ptr_reg)
                // Windowed ABI: callee a2..a7 <= caller a10..a15

                // Preserve v_regs pointer

                // a10 = instance (from stack slot 4)
                emit_l32i(&ctx, 10, 1, 32);

                // a11 = target_ptr from v_regs[rptr] (PTR field)
                emit_l32i(&ctx, 11, 6, (uint16_t)(rptr * 8));

                // a12 = type_idx
                if (type_idx <= 15) {
                    emit_movi_n(&ctx, 12, (int8_t)type_idx);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, type_idx);
                    emit_mov_n(&ctx, 12, 8);
                }

                // a13 = v_regs
                emit_mov_n(&ctx, 13, 6);

                // a14 = num_vregs
                if (num_vregs <= 15) {
                    emit_movi_n(&ctx, 14, (int8_t)num_vregs);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, num_vregs);
                    emit_mov_n(&ctx, 14, 8);
                }

                // a15 = func_ptr_reg
                if (rptr <= 15) {
                    emit_movi_n(&ctx, 15, (int8_t)rptr);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, rptr);
                    emit_mov_n(&ctx, 15, 8);
                }

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_call_indirect_ptr);

                // Restore a11 back to v_regs pointer
                break;
            }

            case 0x1D: { // LD_GLOBAL_ADDR
                // Call helper: espb_jit_ld_global_addr(instance, symbol_idx, v_regs, num_vregs, rd)
                if (pc + 3 > end) { ctx.error = true; break; }  // 1 byte rd + 2 bytes symbol_idx
                uint8_t rd = *pc++;
                uint16_t symbol_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);
                pc += 2;
                
                JIT_LOGI(TAG, "[0x1D] LD_GLOBAL_ADDR: rd=%u symbol_idx=%u num_vregs=%u", 
                         (unsigned)rd, (unsigned)symbol_idx, (unsigned)num_vregs);

                // Landing-zone (4 bytes): two NOP.N instructions.
                // If a branch lands at entry it executes NOPs then body.
                // If it lands at entry+4 it enters body directly.
                emit_nop_n(&ctx);
                emit_nop_n(&ctx);

                // Windowed ABI mapping for callx8/call8:
                // callee a2..a6 correspond to caller a10..a14.
                // espb_jit_ld_global_addr(instance, symbol_idx, v_regs, num_vregs, rd)

                // Prepare args in a10..a14 (windowed ABI) as close as possible to the call,
                // so partial entry into this block cannot skip a10=instance.

                // ИСПРАВЛЕНИЕ: НЕ сохраняем symbol_idx в a9!
                // Вместо этого загружаем все аргументы и адрес helper в правильном порядке,
                // чтобы избежать проблем с flush литерального пула.

                // a13 = num_vregs (может вызвать flush)
                if (num_vregs <= 15) emit_movi_n(&ctx, 13, (int8_t)num_vregs);
                else { emit_load_u32_to_a8(&ctx, &litpool, num_vregs); emit_mov_n(&ctx, 13, 8); }

                // a14 = rd (может вызвать flush)
                if (rd <= 15) emit_movi_n(&ctx, 14, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 14, 8); }

                // a11 = symbol_idx (может вызвать flush если > 15)
                if (symbol_idx <= 15) {
                    emit_movi_n(&ctx, 11, (int8_t)symbol_idx);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, symbol_idx);
                    emit_mov_n(&ctx, 11, 8);
                }

                // Загружаем адрес helper в a8.
                emit_load_u32_to_a8(&ctx, &litpool,
                    (uint32_t)(uintptr_t)&espb_jit_ld_global_addr);

                // a12 = v_regs (from stack) - не вызывает flush
                emit_l32i(&ctx, 12, 1, 36);

                // a10 = instance (from stack) - не вызывает flush
                emit_l32i(&ctx, 10, 1, 32);

                // Вызываем helper напрямую через callx8.
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // Restore a11 back to v_regs pointer from stack
                // NOTE: Cannot use a12 here because CALL8 rotates window and a12 becomes
                // callee's a4 which may be clobbered by the callee function.
                emit_l32i(&ctx, 11, 1, 36);  // a11 = [a1+8] = v_regs

                break;

            }



            case 0x1E: { // LD_GLOBAL

                // Call helper: espb_jit_ld_global(instance, global_idx, v_regs, num_vregs, rd)

                if (pc + 3 > end) { ctx.error = true; break; }  // 1 byte rd + 2 bytes global_idx

                uint8_t rd = *pc++;

                uint16_t global_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);

                pc += 2;



                // Landing-zone (4 bytes): two NOP.N instructions.

                // If a branch lands at entry it executes NOPs then body.

                // If it lands at entry+4 it enters body directly.

                emit_nop_n(&ctx);

                emit_nop_n(&ctx);



                // Windowed ABI mapping for callx8/call8:

                // callee a2..a6 correspond to caller a10..a14.

                // espb_jit_ld_global(instance, global_idx, v_regs, num_vregs, rd)



                // ИСПРАВЛЕНИЕ: Загружаем все аргументы и адрес helper в правильном порядке,
                // чтобы избежать перезаписи регистров при flush литерального пула.
                // 
                // ВАЖНО: emit_call_helper может вызвать emit_load_u32_to_a8 для загрузки адреса helper,
                // что может вызвать flush и вставить J инструкцию. Поэтому:
                // 1. Сначала загружаем ВСЕ что может вызвать flush (аргументы и адрес helper)
                // 2. Потом загружаем аргументы из стека и непосредственные значения

                // a13 = num_vregs (может вызвать flush)
                if (num_vregs <= 15) emit_movi_n(&ctx, 13, (int8_t)num_vregs);
                else { emit_load_u32_to_a8(&ctx, &litpool, num_vregs); emit_mov_n(&ctx, 13, 8); }

                // a14 = rd (может вызвать flush)
                if (rd <= 15) emit_movi_n(&ctx, 14, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 14, 8); }

                // a11 = global_idx (может вызвать flush если > 15)
                if (global_idx <= 15) {
                    emit_movi_n(&ctx, 11, (int8_t)global_idx);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, global_idx);
                    emit_mov_n(&ctx, 11, 8);
                }

                // Загружаем адрес helper в a8 (может вызвать flush!)
                // После этого НЕ должно быть никаких flush'ей до callx8!
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)&espb_jit_ld_global);

                // a12 = v_regs (from stack) - не вызывает flush
                emit_l32i(&ctx, 12, 1, 36);

                // a10 = instance (from stack) - не вызывает flush
                emit_l32i(&ctx, 10, 1, 32);

                // Вызываем helper напрямую через callx8 (без emit_call_helper который может вызвать flush)
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                // Publish the loaded 64-bit value to the SSA result location
                // (no-op when the analyzer recorded no result for this insn).
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid) {
                    xtensa_ssa_result_stage_out(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }

                // Restore a11 back to v_regs pointer from stack
                // NOTE: Cannot use a12 here because CALL8 rotates window and a12 becomes
                // callee's a4 which may be clobbered by the callee function.
                emit_l32i(&ctx, 11, 1, 36);  // a11 = [a1+8] = v_regs
                break;
            }

            case 0x1F: { // ST_GLOBAL global_idx(u16), Rs(u8)
                // Call helper: espb_jit_st_global(instance, global_idx, v_regs, num_vregs, rs)
                if (pc + 3 > end) { ctx.error = true; break; }  // 2 bytes global_idx + 1 byte rs
                uint16_t global_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);
                pc += 2;
                uint8_t rs = *pc++;

                // Landing-zone (4 bytes): two NOP.N instructions.
                emit_nop_n(&ctx);
                emit_nop_n(&ctx);

                /*
                 * vregs >= 8 have no legacy read mask: publish the reaching
                 * SSA generation of the stored value into Value[rs] before
                 * the helper consumes it (no-op for vregs < 8).
                 */
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid && rs >= 8u &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] > 0u) {
                    emit_l32i(&ctx, 6u, 1u, 36u);
                    xtensa_ssa_operand_stage_in(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index, 0u);
                }

                // Windowed ABI mapping for callx8/call8:
                // callee a2..a6 correspond to caller a10..a14.
                // espb_jit_st_global(instance, global_idx, v_regs, num_vregs, rs)

                // Precompute global_idx into a8, then preserve it in a9.
                if (global_idx <= 15) {
                    emit_movi_n(&ctx, 8, (int8_t)global_idx);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, global_idx);
                }
                emit_mov_n(&ctx, 9, 8); // a9 = global_idx (preserve)

                // a13 = num_vregs
                if (num_vregs <= 15) emit_movi_n(&ctx, 13, (int8_t)num_vregs);
                else { emit_load_u32_to_a8(&ctx, &litpool, num_vregs); emit_mov_n(&ctx, 13, 8); }

                // a14 = rs
                if (rs <= 15) emit_movi_n(&ctx, 14, (int8_t)rs);
                else { emit_load_u32_to_a8(&ctx, &litpool, rs); emit_mov_n(&ctx, 14, 8); }

                // a12 = v_regs (from stack)
                emit_l32i(&ctx, 12, 1, 36);

                // a11 = global_idx (from a9)
                emit_mov_n(&ctx, 11, 9);

                // a10 = instance (from stack) - LAST
                emit_l32i(&ctx, 10, 1, 32);

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_st_global);

                // Restore a11 back to v_regs pointer from stack
                emit_l32i(&ctx, 11, 1, 36);  // a11 = [a1+8] = v_regs
                break;
            }

            case 0x90: { // TRUNC.I64.I32 Rd(u8), Rs(u8)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // rd (i32) = (int32_t)rs (i64)
                // In practice: take low32 and clear high32 for cleanliness.

                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8)); // low32
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                emit_movi_n(&ctx, 9, 0);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x96: { // ZEXT.I8.I16 Rd, Rs (zero-extend 8->16)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Inline zero-extend: v_regs[rd].i16 = (uint8_t)v_regs[rs].i32

                // Load v_regs[rs].i32 (low word) into a8
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));

                // Zero-extend to 16 bits
                emit_extui(&ctx, 8, 8, 0, 8);

                // Store result to v_regs[rd].i32 (low word)
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));

                // Store type = ESPB_TYPE_I16 (value 2)
                emit_movi_n(&ctx, 9, 2);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x97: { // ZEXT.I8.I32 Rd, Rs (zero-extend 8->32)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                if (xtensa_nospill_fastpath && xtensa_nospill_reg_valid(xtensa_nospill_map, rd) && xtensa_nospill_reg_valid(xtensa_nospill_map, rs)) {
                    const uint8_t pd = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, false, rd);
                    const uint8_t ps = xtensa_ssa_operand_phys(xtensa_nospill_map, 0u, false, rs);
                    const uint8_t pd_hi = xtensa_ssa_result_phys(xtensa_nospill_map, 0u, true, rd);
                    if (pd >= 16u || ps >= 16u) { ctx.error = true; break; }
                    emit_extui(&ctx, pd, ps, 0, 8);
                    if (pd_hi != ESPB_XTENSA_SSA_NO_PHYS)
                        emit_movi_n(&ctx, pd_hi, 0);
                    break;
                }

                // Inline zero-extend: v_regs[rd].i32 = (uint8_t)v_regs[rs].i32
                // a6 = v_regs
                
                // Load v_regs[rs].i32 (low word) into a8
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));
                
                // Zero-extend: AND with 0xFF using EXTUI instruction
                // EXTUI at, as, shiftimm, maskimm - extract unsigned immediate
                // EXTUI a8, a8, 0, 8 - extract bits [7:0] with zero-extension
                emit_extui(&ctx, 8, 8, 0, 8);
                
                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                
                // Store type = ESPB_TYPE_I32 (value 1)
                emit_movi_n(&ctx, 9, 1);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x8E: { // ADDR_OF Rd, Rs - get address of virtual register
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;
                
                // v_regs[rd].ptr = &v_regs[rs]
                // a11 = v_regs pointer
                // Calculate address of v_regs[rs]: v_regs + rs*8
                
                uint32_t rs_offset = rs * 8;
                if (rs_offset <= 255) {
                    emit_addi(&ctx, 8, 6, (int8_t)rs_offset);  // a8 = v_regs + rs*8
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, rs_offset);
                    emit_mov_n(&ctx, 10, 8);    // offset -> ADD.N register
                    emit_mov_n(&ctx, 8, 6);     // v_regs base -> ADD.N register
                    emit_add_n(&ctx, 8, 8, 10); // a8 = v_regs + rs*8
                }
                
                // Store the address to v_regs[rd].ptr (low 32 bits)
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                
                // Clear high 32 bits of v_regs[rd]
                emit_movi_n(&ctx, 9, 0);
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0x8F: { // ALLOCA: Rd(u8), Rs(u8), align(u8)
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs_size = *pc++;
                uint8_t align = *pc++;

                // Use the shared six-register JIT helper ABI. Calling the seven-argument
                // interpreter helper directly requires a stack argument and an unused
                // ExecutionContext pointer; keeping this path register-only avoids
                // stack-argument layout differences in the generated CALL8 sequence.

                // a10 = instance; a11 = v_regs
                emit_l32i(&ctx, 10, 1, 32);
                emit_l32i(&ctx, 11, 1, 36);

                // a12 = actual v_regs length, including every referenced register.
                uint16_t effective_vregs = num_vregs;
                if ((uint16_t)(rd + 1) > effective_vregs) effective_vregs = (uint16_t)(rd + 1);
                if ((uint16_t)(rs_size + 1) > effective_vregs) effective_vregs = (uint16_t)(rs_size + 1);
                if (effective_vregs <= 15) emit_movi_n(&ctx, 12, (int8_t)effective_vregs);
                else { emit_load_u32_to_a8(&ctx, &litpool, effective_vregs); emit_mov_n(&ctx, 12, 8); }

                // a13 = rd; a14 = rs_size; a15 = align
                if (rd <= 15) emit_movi_n(&ctx, 13, (int8_t)rd);
                else { emit_load_u32_to_a8(&ctx, &litpool, rd); emit_mov_n(&ctx, 13, 8); }

                if (rs_size <= 15) emit_movi_n(&ctx, 14, (int8_t)rs_size);
                else { emit_load_u32_to_a8(&ctx, &litpool, rs_size); emit_mov_n(&ctx, 14, 8); }

                if (align <= 15) emit_movi_n(&ctx, 15, (int8_t)align);
                else { emit_load_u32_to_a8(&ctx, &litpool, align); emit_mov_n(&ctx, 15, 8); }

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_alloca_ex);

                // CALL8 may clobber the volatile a11 register; restore v_regs.
                emit_l32i(&ctx, 11, 1, 36);
                break;
            }

            case 0x09: { // CALL_IMPORT
                // DEBUG: show where this call is located in bytecode and native code
                // (useful for verifying control-flow reaches the expected callsite on loop back-edges)
                
                // Minimal implementation: supports non-variadic (no 0xAA) with fixed num_args from signature.
                // Variadic (0xAA) will be added after stack arg_types placement is finalized.
                if (pc + 2 > end) { ctx.error = true; break; }
                uint16_t import_idx = (uint16_t)pc[0] | ((uint16_t)pc[1] << 8);
                pc += 2;

                uint8_t has_var = 0;
                uint8_t num_args = 0;
                uint8_t arg_types_u8[16] = {0};

                if (pc < end && *pc == 0xAA) {
                    has_var = 1;
                    pc++;
                    if (pc >= end) { ctx.error = true; break; }
                    num_args = *pc++;
                    if (num_args > 16 || pc + num_args > end) { ctx.error = true; break; }
                    for (uint8_t i = 0; i < num_args; i++) {
                        arg_types_u8[i] = *pc++;
                    }
                } else {
                    // read num_args from signature
                    if (import_idx < instance->module->num_imports) {
                        const EspbImportDesc* imp = &instance->module->imports[import_idx];
                        if (imp->kind == ESPB_IMPORT_KIND_FUNC) {
                            uint16_t sig_idx = imp->desc.func.type_idx;
                            if (sig_idx < instance->module->num_signatures) {
                                num_args = instance->module->signatures[sig_idx].num_params;
                            }
                        }
                    }
                }

                const XtensaNoSpillCallSite* no_spill_call = NULL;
                if (xtensa_nospill_fastpath) {
                    for (uint8_t ci = 0; ci < xtensa_nospill_map->call_count; ++ci) {
                        if (xtensa_nospill_map->calls[ci].offset == (uint16_t)last_off) {
                            no_spill_call = &xtensa_nospill_map->calls[ci];
                            break;
                        }
                    }
                    if (!no_spill_call || !xtensa_nospill_map->ssa_current_valid ||
                        !xtensa_nospill_map->ssa_insn_phys_maps) {
                        ctx.error = true;
                        break;
                    }
                    if (func_idx <= 6u) {
                        const uint8_t bi = xtensa_nospill_map->ssa_current_index;
                        const size_t co = (size_t)bi * XTENSA_SSA_INSN_MAP_STRIDE;
                        ESP_LOGI(TAG, "[SSA-IMPORT-CALL] func=%u bc=%u index=%u save=0x%llx reload=0x%llx save64=0x%llx reload64=0x%llu op0=%u/%u op0slot=%u op1=%u/%u op1slot=%u res0=%u/%u res0slot=%u res0w=%u",
                                 (unsigned)func_idx, (unsigned)last_off, (unsigned)bi,
                                 (unsigned long long)xtensa_ssa_barrier_mask_get(
                                     xtensa_nospill_map, bi, XTENSA_SSA_BARRIER_MASK_SAVE),
                                 (unsigned long long)xtensa_ssa_barrier_mask_get(
                                     xtensa_nospill_map, bi, XTENSA_SSA_BARRIER_MASK_RELOAD),
                                 (unsigned long long)xtensa_ssa_barrier_mask_get(
                                     xtensa_nospill_map, bi, XTENSA_SSA_BARRIER_MASK_SAVE_I64),
                                 (unsigned long long)xtensa_ssa_barrier_mask_get(
                                     xtensa_nospill_map, bi, XTENSA_SSA_BARRIER_MASK_RELOAD_I64),
                                 (unsigned)xtensa_nospill_map->ssa_insn_operand_regs[bi][0],
                                 (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[
                                     co + XTENSA_SSA_INSN_OPERAND_OFFSET],
                                 (unsigned)xtensa_nospill_map->ssa_insn_operand_spills[bi][0],
                                 (unsigned)xtensa_nospill_map->ssa_insn_operand_regs[bi][1],
                                 (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[
                                     co + XTENSA_SSA_INSN_OPERAND_OFFSET + 2u],
                                 (unsigned)xtensa_nospill_map->ssa_insn_operand_spills[bi][1],
                                 (unsigned)xtensa_nospill_map->ssa_insn_result_regs[bi][0],
                                 (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[
                                     co + XTENSA_SSA_INSN_RESULT_OFFSET],
                                 (unsigned)xtensa_nospill_map->ssa_insn_result_spills[bi][0],
                                 (unsigned)xtensa_nospill_map->ssa_insn_result_widths[bi][0]);
                    }
                    XTENSA_VCACHE_FLUSH();
                    xtensa_ssa_barrier_save_to_vregs(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }

                // Prepare args for callx8 mapping (callee a2..a7 <= caller a10..a15)
                // espb_jit_call_import(instance, import_idx, v_regs, num_vregs, has_var, num_args, arg_types_ptr)

                // a10 = instance
                emit_l32i(&ctx, 10, 1, 32);

                // a11 = import_idx
                if (import_idx <= 15) emit_movi_n(&ctx, 11, (int8_t)import_idx);
                else { emit_load_u32_to_a8(&ctx, &litpool, import_idx); emit_mov_n(&ctx, 11, 8); }

                // a12 = v_regs
                emit_l32i(&ctx, 12, 1, 36);

                // a13 = num_vregs
                if (num_vregs <= 15) emit_movi_n(&ctx, 13, (int8_t)num_vregs);
                else { emit_load_u32_to_a8(&ctx, &litpool, num_vregs); emit_mov_n(&ctx, 13, 8); }

                // a14 = has_var
                if (has_var <= 15) emit_movi_n(&ctx, 14, (int8_t)has_var);
                else { emit_load_u32_to_a8(&ctx, &litpool, has_var); emit_mov_n(&ctx, 14, 8); }

                // a15 = num_args
                if (num_args <= 15) emit_movi_n(&ctx, 15, (int8_t)num_args);
                else { emit_load_u32_to_a8(&ctx, &litpool, num_args); emit_mov_n(&ctx, 15, 8); }

                // 7th arg (arg_types_ptr) on stack.
                // Verified by compiler output: 7th arg is placed at a1+0.
                if (has_var) {
                    /*
                     * The fixed context slots occupy [SP+32, SP+63], and SSA
                     * spills start at SP+64. Place the variadic type vector
                     * immediately after all SSA spill slots, before the
                     * reserved CALL8 window-save area at the top of the frame.
                     */
                    const uint16_t arg_types_offset = xtensa_jit_vararg_scratch_offset;
                    for (uint8_t i = 0; i < num_args && i < 16; i++) {
                        emit_movi_n(&ctx, 8, (int8_t)arg_types_u8[i]);
                        emit_s8i(&ctx, 8, 1, (uint16_t)(arg_types_offset + i));
                    }

                    // 7th argument is passed in the caller's outgoing stack area.
                    emit_mov_n(&ctx, 8, 1);
                    emit_addi_large(&ctx, 8, (int32_t)arg_types_offset);
                    emit_s32i(&ctx, 8, 1, 0);
                } else {
                    emit_movi_n(&ctx, 8, 0);
                    emit_s32i(&ctx, 8, 1, 0);
                }

                emit_call_helper(&ctx, &litpool, (void*)&espb_jit_call_import);

                // Restore a11 back to v_regs pointer from stack
                // NOTE: Cannot use a12 here because CALL8 rotates window and a12 becomes
                // callee's a4 which may be clobbered by the callee function.
                emit_l32i(&ctx, 11, 1, 36);  // a11 = [a1+8] = v_regs
                if (xtensa_nospill_fastpath && no_spill_call) {
                    const uint8_t boundary_index = xtensa_nospill_map->ssa_current_index;
                    const uint16_t reload_index = (uint16_t)boundary_index + 1u;
                    if (!xtensa_nospill_map->ssa_current_valid ||
                        reload_index >= xtensa_nospill_map->ssa_insn_count) {
                        ctx.error = true;
                    } else {
                        xtensa_ssa_barrier_reload_from_vregs(
                            &ctx, xtensa_nospill_map,
                            boundary_index, reload_index);
                    }
                }
                XTENSA_VCACHE_FLUSH();
                break;
            }

            // ===== F64 Arithmetic Operations =====
            // Format: [opcode][Rd][R1][R2] - 4 bytes
            // Operates on 64-bit IEEE-754 doubles stored as raw bits in v_regs
            case 0x68:  // ADD.F64: Rd = R1 + R2
            case 0x69:  // SUB.F64: Rd = R1 - R2
            case 0x6A:  // MUL.F64: Rd = R1 * R2
            case 0x6B:  // DIV.F64: Rd = R1 / R2
            {
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;
                
                // Select helper function
                void* helper = NULL;
                switch (op) {
                    case 0x68: helper = (void*)jit_helper_fadd_f64_bits; break;
                    case 0x69: helper = (void*)jit_helper_fsub_f64_bits; break;
                    case 0x6A: helper = (void*)jit_helper_fmul_f64_bits; break;
                    case 0x6B: helper = (void*)jit_helper_fdiv_f64_bits; break;
                    default: ctx.error = true; break;
                }
                if (!helper) { ctx.error = true; break; }
                
                // Save v_regs pointer (a11) across windowed call in a6 (maps to callee a14, callee-saved)
                
                // Windowed ABI: callx8 rotates window by 8.
                // Caller's a10:a11 become callee's a2:a3 (first u64 arg)
                // Caller's a12:a13 become callee's a4:a5 (second u64 arg)
                
                // Load rs1 into a10:a11 (64-bit value, lo in a10, hi in a11)
                emit_l32i(&ctx, 10, 6, (uint16_t)(rs1 * 8));      // a10 = v_regs[rs1].lo (use a6 as base)
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs1 * 8 + 4));  // a11 = v_regs[rs1].hi
                
                // Load rs2 into a12:a13 (64-bit value, lo in a12, hi in a13)
                emit_l32i(&ctx, 12, 6, (uint16_t)(rs2 * 8));      // a12 = v_regs[rs2].lo
                emit_l32i(&ctx, 13, 6, (uint16_t)(rs2 * 8 + 4));  // a13 = v_regs[rs2].hi
                
                // Call helper: uint64_t result = helper(a_bits, b_bits)
                // Args: caller a10:a11 -> callee a2:a3 (first u64)
                //       caller a12:a13 -> callee a4:a5 (second u64)
                // Returns: callee a2:a3 -> caller a10:a11 (result u64)
                emit_call_helper(&ctx, &litpool, helper);
                
                // After windowed call returns:
                // - Result is in caller's a10:a11
                // - v_regs pointer is still in a6
                
                // Store result (a10:a11) to rd using a6 as v_regs base
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));       // v_regs[rd].lo = a10
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));   // v_regs[rd].hi = a11
                xtensa_ssa_vcache_wrote_value = true;
                
                // Restore a11 after CALLX8 (a6 is pinned across the windowed call).
                emit_mov_n(&ctx, 11, 6);
                break;
            }

            case 0x6C:  // MIN.F64: Rd = fmin(R1, R2)
            case 0x6D:  // MAX.F64: Rd = fmax(R1, R2)
            {
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;
                uint8_t rs2 = *pc++;

                // Use store-helper: helper(v_regs, rd, rs1, rs2)
                // Args: a10=v_regs, a11=rd, a12=rs1, a13=rs2
                void* helper = (op == 0x6C) ? (void*)jit_helper_fmin_f64_store : (void*)jit_helper_fmax_f64_store;
                
                // Save v_regs to a6 FIRST before we overwrite a11
                
                emit_mov_n(&ctx, 10, 6);    // a10 = pinned v_regs
                
                // ИСПРАВЛЕНИЕ: emit_movi_n работает только для значений 0-15 (4-bit immediate)
                // Для rd, rs1, rs2 > 15 нужно использовать emit_load_u32_to_reg
                if (rd <= 15) {
                    emit_movi_n(&ctx, 11, rd);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, rd);
                    emit_mov_n(&ctx, 11, 8);
                }
                
                if (rs1 <= 15) {
                    emit_movi_n(&ctx, 12, rs1);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, rs1);
                    emit_mov_n(&ctx, 12, 8);
                }
                
                if (rs2 <= 15) {
                    emit_movi_n(&ctx, 13, rs2);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, rs2);
                    emit_mov_n(&ctx, 13, 8);
                }
                
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)helper);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);
                emit_l32i(&ctx, 11, 1, 36); // restore v_regs after CALLX8
                break;
            }

            case 0x6E:  // ABS.F64: Rd = fabs(R1) - via helper with logging
            {
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // Use store-helper which logs input/output
                // Args: a10=v_regs, a11=rd, a12=rs
                
                // Save v_regs to a6 FIRST before we overwrite a11
                
                emit_mov_n(&ctx, 10, 6);    // a10 = pinned v_regs
                
                // ИСПРАВЛЕНИЕ: emit_movi_n работает только для значений 0-15 (4-bit immediate)
                // Для rd, rs > 15 нужно использовать emit_load_u32_to_reg
                if (rd <= 15) {
                    emit_movi_n(&ctx, 11, rd);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, rd);
                    emit_mov_n(&ctx, 11, 8);
                }
                
                if (rs <= 15) {
                    emit_movi_n(&ctx, 12, rs);
                } else {
                    emit_load_u32_to_a8(&ctx, &litpool, rs);
                    emit_mov_n(&ctx, 12, 8);
                }
                
                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)jit_helper_fabs_f64_store);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);
                emit_l32i(&ctx, 11, 1, 36); // restore v_regs after CALLX8
                
                break;
            }
            
            case 0x6F:  // SQRT.F64: Rd = sqrt(R1)
            {
                uint8_t rd = *pc++;
                uint8_t rs1 = *pc++;

                void* helper = (void*)jit_helper_fsqrt_f64_bits;

                emit_l32i(&ctx, 10, 6, (uint16_t)(rs1 * 8));
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs1 * 8 + 4));

                emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)helper);
                emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 11, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;
                emit_l32i(&ctx, 11, 1, 36); // restore v_regs after CALLX8
                break;
            }

            case 0x70: // STORE.I8 Rs(u8), Ra(u8), offset(i16)
            case 0x71: { // STORE.U8 Rs(u8), Ra(u8), offset(i16)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // a6 = v_regs (save for restore)
                // a8 = base pointer from v_regs[ra]
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                // a8 += off16
                if (off16 != 0) {
                    if (off16 >= -128 && off16 <= 127) {
                        emit_addi(&ctx, 8, 8, (int8_t)off16);
                    } else {
                        // Preserve the base and keep ADD.N operands in a8-a15.
                        emit_mov_n(&ctx, 7, 8);  // a7 = base address
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                        emit_mov_n(&ctx, 10, 8); // offset -> a10
                        emit_mov_n(&ctx, 8, 7);  // base -> a8
                        emit_add_n(&ctx, 8, 8, 10);
                    }
                }

                // a9 = value from v_regs[rs]
                emit_l32i(&ctx, 9, 6, (uint16_t)(rs * 8));
                // Store byte
                emit_s8i(&ctx, 9, 8, 0);
                // restore v_regs pointer
                break;
            }

            case 0x72: // STORE.I16 Rs(u8), Ra(u8), offset(i16) - unaligned-safe INLINE
            case 0x73: { // STORE.U16 Rs(u8), Ra(u8), offset(i16) - unaligned-safe INLINE
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // a6 = v_regs (save for restore)
                // a8 = base pointer from v_regs[ra]
                emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));

                // a8 += off16
                if (off16 != 0) {
                    if (off16 >= -128 && off16 <= 127) {
                        emit_addi(&ctx, 8, 8, (int8_t)off16);
                    } else {
                        // Save base address before loading offset
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                        emit_mov_n(&ctx, 10, 8);
                        emit_l32i(&ctx, 8, 6, (uint16_t)(ra * 8));
                        emit_add_n(&ctx, 8, 8, 10);
                    }
                }

                // a9 = value from v_regs[rs]
                emit_l32i(&ctx, 9, 6, (uint16_t)(rs * 8));
                // Store 16-bit value using byte stores (unaligned-safe, little-endian)
                // s8i a9, a8, 0  - store low byte
                emit_s8i(&ctx, 9, 8, 0);
                // srli a10, a9, 8  - a10 = value >> 8 (high byte)
                emit_srli(&ctx, 10, 9, 8);
                // s8i a10, a8, 1  - store high byte
                emit_s8i(&ctx, 10, 8, 1);
                // restore v_regs pointer
                break;
            }

            case 0x7B: { // STORE.BOOL Rs(u8), Ra(u8), offset(i16)
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;
                uint8_t ra = *pc++;
                int16_t off16;
                memcpy(&off16, pc, sizeof(off16));
                pc += sizeof(off16);

                // a6 = v_regs (save for restore)
                // a7 = base pointer from v_regs[ra] (use a7 to preserve across normalization)
                emit_l32i(&ctx, 7, 6, (uint16_t)(ra * 8));

                // a7 += off16
                if (off16 != 0) {
                    if (off16 >= -128 && off16 <= 127) {
                        emit_addi(&ctx, 7, 7, (int8_t)off16);
                    } else {
                        emit_mov_n(&ctx, 10, 7);    // preserve base
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(int32_t)off16);
                        emit_mov_n(&ctx, 11, 8);    // offset -> ADD.N register
                        emit_mov_n(&ctx, 8, 10);    // base -> ADD.N register
                        emit_add_n(&ctx, 8, 8, 11); // a8 = base + offset
                        emit_mov_n(&ctx, 7, 8);     // preserve expected address register
                    }
                }

                // a9 = value from v_regs[rs]
                emit_l32i(&ctx, 9, 6, (uint16_t)(rs * 8));
                // normalize to 0/1: if a9==0 -> 0, else 1
                emit_mov_n(&ctx, 8, 9); // a8 = value for beqz check
                emit_movi_n(&ctx, 10, 0);
                uint32_t br_zero = emit_beqz_n_a8_placeholder(&ctx);
                emit_movi_n(&ctx, 10, 1);
                uint32_t end_pos = (uint32_t)ctx.offset;

                // Store normalized bool (a10) to address in a7
                emit_s8i(&ctx, 10, 7, 0);
                // restore v_regs pointer

                emit_flush_words(&ctx);
                {
                    uint32_t pc_after = br_zero + 2u;
                    int32_t delta = (int32_t)end_pos - (int32_t)pc_after;
                    patch_beqz_n_a8_at(ctx.buffer, br_zero, delta);
                }
                break;
            }

            case 0xFC: { // PREFIX: Extended Ops
                if (pc >= end) { ctx.error = true; break; }
                uint8_t ext_opcode = *pc++;

                switch (ext_opcode) {
                    case 0x00: { // MEMORY.INIT data_seg_idx(u32), Rd(u8), Rs(u8), Rn(u8)
                        if (pc + 7 > end) { ctx.error = true; break; }
                        uint32_t data_seg_idx;
                        memcpy(&data_seg_idx, pc, sizeof(data_seg_idx)); pc += sizeof(data_seg_idx);
                        uint8_t rd = *pc++;
                        uint8_t rs = *pc++;
                        uint8_t rn = *pc++;

                        void* helper = (void*)jit_helper_memory_init;

                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "mem.init.dst", "mem.init.src", "mem.init.size" };
                            const uint8_t fc_vregs[3] = { rd, rs, rn };
                            const uint8_t fc_dsts[3] = { 12u, 13u, 14u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 3u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rd, 12);
                            XTENSA_VCACHE_LOAD(rs, 13);
                            XTENSA_VCACHE_LOAD(rn, 14);
                        }

                        // a10 = instance
                        emit_l32i(&ctx, 10, 1, 32);
                        // a11 = data_seg_idx
                        emit_load_u32_to_a8(&ctx, &litpool, data_seg_idx);
                        emit_mov_n(&ctx, 11, 8);

                        emit_call_helper(&ctx, &litpool, helper);

                        // Restore v_regs pointer
                        break;
                    }

                    case 0x01: { // DATA.DROP data_seg_idx(u32)
                        if (pc + 4 > end) { ctx.error = true; break; }
                        uint32_t data_seg_idx;
                        memcpy(&data_seg_idx, pc, sizeof(data_seg_idx)); pc += sizeof(data_seg_idx);

                        void* helper = (void*)jit_helper_data_drop;
                        emit_l32i(&ctx, 10, 1, 32); // a10 = instance
                        emit_load_u32_to_a8(&ctx, &litpool, data_seg_idx);
                        emit_mov_n(&ctx, 11, 8);

                        emit_call_helper(&ctx, &litpool, helper);
                        break;
                    }

                    case 0x05: { // ELEM.DROP elem_seg_idx(u32)
                        if (pc + 4 > end) { ctx.error = true; break; }
                        pc += 4;
                        break;
                    }

                    case 0x04: { // TABLE.INIT table_idx(u8), elem_seg_idx(u32), Rd(u8), Rs(u8), Rn(u8)
                        if (pc + 8 > end) { ctx.error = true; break; }
                        uint8_t table_idx = *pc++;
                        uint32_t elem_seg_idx;
                        memcpy(&elem_seg_idx, pc, sizeof(elem_seg_idx)); pc += sizeof(elem_seg_idx);
                        uint8_t rd = *pc++;
                        uint8_t rs = *pc++;
                        uint8_t rn = *pc++;

                        void* helper = (void*)jit_helper_table_init;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "table.init.dst", "table.init.src", "table.init.size" };
                            const uint8_t fc_vregs[3] = { rd, rs, rn };
                            const uint8_t fc_dsts[3] = { 13u, 14u, 15u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 3u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rd, 13);
                            XTENSA_VCACHE_LOAD(rs, 14);
                            XTENSA_VCACHE_LOAD(rn, 15);
                        }

                        emit_l32i(&ctx, 10, 1, 32); // a10 = instance
                        emit_load_u32_to_a8(&ctx, &litpool, table_idx);
                        emit_mov_n(&ctx, 11, 8);
                        emit_load_u32_to_a8(&ctx, &litpool, elem_seg_idx);
                        emit_mov_n(&ctx, 12, 8);

                        emit_call_helper(&ctx, &litpool, helper);
                        break;
                    }

                    case 0x03: { // MEMORY.FILL Rd(u8), Rval(u8), Rn(u8)
                        if (pc + 3 > end) { ctx.error = true; break; }
                        uint8_t rd = *pc++;
                        uint8_t rval = *pc++;
                        uint8_t rn = *pc++;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "mem.fill.dst", "mem.fill.val", "mem.fill.size" };
                            const uint8_t fc_vregs[3] = { rd, rval, rn };
                            const uint8_t fc_dsts[3] = { 10u, 11u, 12u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 3u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rd, 10);
                            XTENSA_VCACHE_LOAD(rval, 11);
                            XTENSA_VCACHE_LOAD(rn, 12);
                        }

                        emit_call_helper(&ctx, &litpool, (void*)&memset);
                        break;
                    }

                    case 0x02: { // MEMORY.COPY Rd(u8), Rs(u8), Rn(u8)
                        if (pc + 3 > end) { ctx.error = true; break; }
                        uint8_t rd = *pc++;
                        uint8_t rs = *pc++;
                        uint8_t rn = *pc++;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "mem.copy.dst", "mem.copy.src", "mem.copy.size" };
                            const uint8_t fc_vregs[3] = { rd, rs, rn };
                            const uint8_t fc_dsts[3] = { 10u, 11u, 12u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 3u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rd, 10);
                            XTENSA_VCACHE_LOAD(rs, 11);
                            XTENSA_VCACHE_LOAD(rn, 12);
                        }

                        emit_call_helper(&ctx, &litpool, (void*)&memmove);
                        break;
                    }

                    case 0x06: { // HEAP_REALLOC Rd(u8), Rptr(u8), Rsize(u8)
                        if (pc + 3 > end) { ctx.error = true; break; }
                        uint8_t rd = *pc++;
                        uint8_t rptr = *pc++;
                        uint8_t rsize = *pc++;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "heap.realloc.ptr", "heap.realloc.size" };
                            const uint8_t fc_vregs[2] = { rptr, rsize };
                            const uint8_t fc_dsts[2] = { 11u, 12u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 2u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rptr, 11);
                            XTENSA_VCACHE_LOAD(rsize, 12);
                        }

                        /* Load the instance only after the SSA arg loader ran:
                           it may read a size value homed in a10, and loading
                           a10 first would copy the instance into the size. */
                        emit_l32i(&ctx, 10, 1, 32); // instance
                        emit_call_helper(&ctx, &litpool, (void*)&espb_heap_realloc);

                        emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                        emit_s32i(&ctx, 0, 6, (uint16_t)(rd * 8 + 4));
                        xtensa_ssa_publish_call_result_spill(
                            &ctx, xtensa_nospill_map, rd, 10u);
                        xtensa_ssa_vcache_wrote_value = true;
                        break;
                    }

                    case 0x09: { // HEAP_CALLOC Rd(u8), Rcount(u8), Rsize(u8)
                        if (pc + 3 > end) { ctx.error = true; break; }
                        uint8_t rd = *pc++;
                        uint8_t rcount = *pc++;
                        uint8_t rsize = *pc++;

                        // Keep allocation and zero-initialization inside one C helper.
                        // The previous inline sequence reused a8 after CALLX8, although
                        // a8 is volatile and contains the callee return address there.
                        // It also called memset(NULL, ...) on allocation failure.
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "heap.calloc.count", "heap.calloc.size" };
                            const uint8_t fc_vregs[2] = { rcount, rsize };
                            const uint8_t fc_dsts[2] = { 11u, 12u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 2u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rcount, 11);
                            XTENSA_VCACHE_LOAD(rsize, 12);
                        }
                        emit_load_u32_to_a8(&ctx, &litpool,
                                            (uint32_t)(uintptr_t)&espb_jit_heap_calloc);
                        emit_mov_n(&ctx, 7, 8); // preserve helper address across literal setup
                        emit_l32i(&ctx, 10, 1, 32); // instance
                        emit_mov_n(&ctx, 8, 7);
                        emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);

                        emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                        emit_s32i(&ctx, 0, 6, (uint16_t)(rd * 8 + 4));
                        xtensa_ssa_publish_call_result_spill(
                            &ctx, xtensa_nospill_map, rd, 10u);
                        xtensa_ssa_vcache_wrote_value = true;
                        break;
                    }

                    case 0x16: { // TABLE.COPY tableD(u8), tableS(u8), Rd(u8), Rs(u8), Rn(u8)
                        if (pc + 5 > end) { ctx.error = true; break; }
                        uint8_t dst_table_idx = *pc++;
                        uint8_t src_table_idx = *pc++;
                        uint8_t rd = *pc++;
                        uint8_t rs = *pc++;
                        uint8_t rn = *pc++;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "table.copy.dst", "table.copy.src", "table.copy.size" };
                            const uint8_t fc_vregs[3] = { rd, rs, rn };
                            const uint8_t fc_dsts[3] = { 13u, 14u, 15u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 3u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rd, 13);
                            XTENSA_VCACHE_LOAD(rs, 14);
                            XTENSA_VCACHE_LOAD(rn, 15);
                        }
                        emit_l32i(&ctx, 10, 1, 32);
                        emit_load_u32_to_a8(&ctx, &litpool, dst_table_idx);
                        emit_mov_n(&ctx, 11, 8);
                        emit_load_u32_to_a8(&ctx, &litpool, src_table_idx);
                        emit_mov_n(&ctx, 12, 8);

                        emit_call_helper(&ctx, &litpool, (void*)jit_helper_table_copy);
                        break;
                    }

                    case 0x17: { // TABLE.FILL table_idx(u8), Rd(u8), Rval(u8), Rn(u8)
                        if (pc + 4 > end) { ctx.error = true; break; }
                        uint8_t table_idx = *pc++;
                        uint8_t rd = *pc++;
                        uint8_t rval = *pc++;
                        uint8_t rn = *pc++;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "table.fill.dst", "table.fill.val", "table.fill.size" };
                            const uint8_t fc_vregs[3] = { rd, rval, rn };
                            const uint8_t fc_dsts[3] = { 12u, 13u, 14u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 3u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rd, 12);
                            XTENSA_VCACHE_LOAD(rval, 13);
                            XTENSA_VCACHE_LOAD(rn, 14);
                        }
                        emit_l32i(&ctx, 10, 1, 32);
                        emit_load_u32_to_a8(&ctx, &litpool, table_idx);
                        emit_mov_n(&ctx, 11, 8);

                        emit_call_helper(&ctx, &litpool, (void*)jit_helper_table_fill);
                        break;
                    }

                    case 0x08: { // TABLE.SIZE Rd(u8), table_idx(u8)
                        if (pc + 2 > end) { ctx.error = true; break; }
                        uint8_t rd = *pc++;
                        uint8_t table_idx = *pc++;
                        emit_l32i(&ctx, 10, 1, 32);
                        emit_call_helper(&ctx, &litpool, (void*)jit_helper_table_size);

                        emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                        emit_s32i(&ctx, 0, 6, (uint16_t)(rd * 8 + 4));
                        xtensa_ssa_publish_call_result_spill(
                            &ctx, xtensa_nospill_map, rd, 10u);
                        xtensa_ssa_vcache_wrote_value = true;
                        (void)table_idx;
                        break;
                    }

                    case 0x07: { // HEAP_FREE Rp(u8)
                        if (pc + 1 > end) { ctx.error = true; break; }
                        uint8_t rp = *pc++;

                        // CRITICAL: Pre-load helper address BEFORE setting up arguments.
                        // emit_load_u32_to_a8 may trigger flush_literal_pool which inserts
                        // a JUMP instruction. If this happens after argument setup, the
                        // argument load instructions get jumped over.
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = { "heap.free.ptr" };
                            const uint8_t fc_vregs[1] = { rp };
                            const uint8_t fc_dsts[1] = { 11u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 1u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rp, 11);
                        }
                        emit_load_u32_to_a8(&ctx, &litpool, (uint32_t)(uintptr_t)&jit_helper_heap_free);
                        emit_mov_n(&ctx, 7, 8);              // a7 = helper address (preserve)

                        // Now setup arguments - no flush can happen here
                        emit_l32i(&ctx, 10, 1, 32);           // a10 = instance

                        // Call using preserved address
                        emit_mov_n(&ctx, 8, 7);              // a8 = helper address
                        emit_callx8_a8(&ctx);
                emit_l32i(&ctx, 6, 1, 36);
                        
                        // Restore a11 = v_regs
                        break;
                    }

                    case 0x18: { // TABLE.GET Rd(u8), table_idx(u8), Rs(u8)
                        if (pc + 3 > end) { ctx.error = true; break; }
                        uint8_t rd = *pc++;
                        uint8_t table_idx = *pc++;
                        uint8_t rs = *pc++;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = { "table.get.idx" };
                            const uint8_t fc_vregs[1] = { rs };
                            const uint8_t fc_dsts[1] = { 12u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 1u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rs, 12);
                        }
                        emit_l32i(&ctx, 10, 1, 32);
                        emit_load_u32_to_a8(&ctx, &litpool, table_idx);
                        emit_mov_n(&ctx, 11, 8);
                        emit_call_helper(&ctx, &litpool, (void*)jit_helper_table_get);

                        emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                        emit_s32i(&ctx, 0, 6, (uint16_t)(rd * 8 + 4));
                        xtensa_ssa_publish_call_result_spill(
                            &ctx, xtensa_nospill_map, rd, 10u);
                        xtensa_ssa_vcache_wrote_value = true;
                        break;
                    }

                    case 0x19: { // TABLE.SET table_idx(u8), Rd(u8), Rval(u8)
                        if (pc + 3 > end) { ctx.error = true; break; }
                        uint8_t table_idx = *pc++;
                        uint8_t rd = *pc++;
                        uint8_t rval = *pc++;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = {
                                "table.set.dst", "table.set.val" };
                            const uint8_t fc_vregs[2] = { rd, rval };
                            const uint8_t fc_dsts[2] = { 12u, 13u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 2u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rd, 12);
                            XTENSA_VCACHE_LOAD(rval, 13);
                        }
                        emit_l32i(&ctx, 10, 1, 32);
                        emit_load_u32_to_a8(&ctx, &litpool, table_idx);
                        emit_mov_n(&ctx, 11, 8);
                        emit_call_helper(&ctx, &litpool, (void*)jit_helper_table_set);
                        break;
                    }

                    case 0x0B: { // HEAP_MALLOC Rd(u8), Rs(u8)
                        if (pc + 2 > end) { ctx.error = true; break; }
                        uint8_t rd = *pc++;
                        uint8_t rs = *pc++;
                        if (xtensa_nospill_fastpath) {
                            static const char* const fc_tags[] = { "heap.malloc.size" };
                            const uint8_t fc_vregs[1] = { rs };
                            const uint8_t fc_dsts[1] = { 11u };
                            xtensa_ssa_load_fc_args(&ctx, xtensa_nospill_map,
                                &xtensa_ssa_vcache_operand_used,
                                fc_vregs, fc_dsts, 1u, fc_tags);
                        } else {
                            XTENSA_VCACHE_LOAD(rs, 11);
                        }
                        emit_l32i(&ctx, 10, 1, 32);
                        emit_call_helper(&ctx, &litpool, (void*)&espb_heap_malloc);

                        // Store result (in a10) to v_regs[rd]
                        emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                        emit_s32i(&ctx, 0, 6, (uint16_t)(rd * 8 + 4));
                        xtensa_ssa_publish_call_result_spill(
                            &ctx, xtensa_nospill_map, rd, 10u);
                        xtensa_ssa_vcache_wrote_value = true;
                        break;
                    }

                    default:
                        ESP_LOGW(TAG, "Unsupported extended opcode 0xFC 0x%02X at offset %zu", ext_opcode, (size_t)(pc - start - 2));
                        ctx.error = true;
                        break;
                }
                break;
            }

            // ===== Pointer conversion operations =====
            case 0xBC: { // PTRTOINT Rd(u8), Rs(u8) - Convert PTR to I32
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t rs = *pc++;

                // PTRTOINT simply copies the 32-bit pointer value to I32
                // Load lower 32 bits (pointer) from v_regs[rs]
                emit_l32i(&ctx, 8, 6, (uint16_t)(rs * 8));   // a8 = v_regs[rs].ptr
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));   // v_regs[rd] = a8

                // Clear upper 32 bits
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            // ===== ATOMIC I32 Operations (0xD7-0xDF) =====
            case 0xD7:   // ATOMIC.RMW.ADD.I32 Rd, Ra, Rv
            case 0xD8:   // ATOMIC.RMW.SUB.I32 Rd, Ra, Rv
            case 0xD9:   // ATOMIC.RMW.AND.I32 Rd, Ra, Rv
            case 0xDA:   // ATOMIC.RMW.OR.I32 Rd, Ra, Rv
            case 0xDB:   // ATOMIC.RMW.XOR.I32 Rd, Ra, Rv
            case 0xDC: { // ATOMIC.RMW.XCHG.I32 Rd, Ra, Rv
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                uint8_t rv = *pc++;

                // Select wrapper based on opcode
                void* helper = NULL;
                switch (op) {
                    case 0xD7: helper = (void*)jit_xtensa_atomic_fetch_add_4; break;
                    case 0xD8: helper = (void*)jit_xtensa_atomic_fetch_sub_4; break;
                    case 0xD9: helper = (void*)jit_xtensa_atomic_fetch_and_4; break;
                    case 0xDA: helper = (void*)jit_xtensa_atomic_fetch_or_4; break;
                    case 0xDB: helper = (void*)jit_xtensa_atomic_fetch_xor_4; break;
                    case 0xDC: helper = (void*)jit_xtensa_atomic_exchange_4; break;
                }

                // Preserve v_regs in a6

                // a10 = address (v_regs[ra].ptr)
                emit_l32i(&ctx, 10, 6, (uint16_t)(ra * 8));
                // a11 = value (v_regs[rv].i32)
                emit_l32i(&ctx, 11, 6, (uint16_t)(rv * 8));

                // Call wrapper: old_val = wrapper(addr, val)
                emit_call_helper(&ctx, &litpool, helper);

                // Store result (old value in a10) to v_regs[rd].i32
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8 + 4));  // Clear high word
                xtensa_ssa_vcache_wrote_value = true;

                // Restore v_regs
                break;
            }

            case 0xDD: { // ATOMIC.RMW.CMPXCHG.I32 Rd, Ra, Rexp, Rdes
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                uint8_t rexp = *pc++;
                uint8_t rdes = *pc++;

                // Preserve v_regs in a6

                // For cmpxchg we need to pass expected as pointer, so store it on stack first
                emit_l32i(&ctx, 8, 6, (uint16_t)(rexp * 8));   // a8 = expected value
                emit_s32i(&ctx, 8, 1, 0);                       // store to [sp+0]

                // a10 = address (v_regs[ra].ptr)
                emit_l32i(&ctx, 10, 6, (uint16_t)(ra * 8));
                // a11 = pointer to expected on stack
                emit_mov_n(&ctx, 11, 1);
                // a12 = desired (v_regs[rdes].i32)
                emit_l32i(&ctx, 12, 6, (uint16_t)(rdes * 8));

                // Call wrapper: bool jit_xtensa_atomic_compare_exchange_4(ptr, expected*, desired)
                emit_call_helper(&ctx, &litpool, (void*)jit_xtensa_atomic_compare_exchange_4);

                // Return value in a10 is success; write it to Rexp.
                emit_s32i(&ctx, 10, 6, (uint16_t)(rexp * 8));
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rexp * 8 + 4));
                // Load the old/current value from stack to store in rd.
                emit_l32i(&ctx, 8, 1, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            case 0xDE: { // ATOMIC.LOAD.I32 Rd, Ra
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;

                // a10 = address (v_regs[ra].ptr)
                emit_l32i(&ctx, 10, 6, (uint16_t)(ra * 8));

                emit_call_helper(&ctx, &litpool, (void*)jit_xtensa_atomic_load_4);

                // Store result to v_regs[rd].i32
                emit_s32i(&ctx, 10, 6, (uint16_t)(rd * 8));
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8 + 4));
                xtensa_ssa_vcache_wrote_value = true;
                break;
            }

            case 0xDF: { // ATOMIC.STORE.I32 Rs(value), Ra(addr)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;  // value register (first in bytecode)
                uint8_t ra = *pc++;  // address register (second in bytecode)

                // a10 = address (v_regs[ra].ptr)
                emit_l32i(&ctx, 10, 6, (uint16_t)(ra * 8));
                // a11 = value (v_regs[rs].i32)
                emit_l32i(&ctx, 11, 6, (uint16_t)(rs * 8));

                emit_call_helper(&ctx, &litpool, (void*)jit_xtensa_atomic_store_4);
                break;
            }

            // ===== ATOMIC I64 Operations (0xEC-0xF6) =====
            case 0xEC: { // ATOMIC.LOAD.I64 Rd, Ra
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;

                // a10 = address; a11 = destination Value[] slot.
                emit_l32i(&ctx, 10, 6, (uint16_t)(ra * 8));
                emit_addi(&ctx, 11, 6, 0);
                uint16_t out_off = (uint16_t)(rd * 8u);
                while (out_off > 127u) {
                    emit_addi(&ctx, 11, 11, 127);
                    out_off = (uint16_t)(out_off - 127u);
                }
                if (out_off != 0u)
                    emit_addi(&ctx, 11, 11, (int8_t)out_off);

                // Publish through memory instead of a 64-bit helper return pair.
                emit_call_helper(&ctx, &litpool,
                                 (void*)jit_xtensa_atomic_load_8_out);
                break;
            }

            case 0xED: { // ATOMIC.STORE.I64 Rs(value), Ra(addr)
                if (pc + 2 > end) { ctx.error = true; break; }
                uint8_t rs = *pc++;  // value register (first in bytecode)
                uint8_t ra = *pc++;  // address register (second in bytecode)

                // a10 = address (v_regs[ra].ptr)
                emit_l32i(&ctx, 10, 6, (uint16_t)(ra * 8));
                // For Xtensa windowed ABI, 64-bit arg after 32-bit ptr must be aligned to even register pair
                // Since addr is in a10, the 64-bit value goes in a12:a13 (skipping a11)
                emit_l32i(&ctx, 12, 6, (uint16_t)(rs * 8));      // low 32
                emit_l32i(&ctx, 13, 6, (uint16_t)(rs * 8 + 4));  // high 32

                // Call wrapper: void jit_xtensa_atomic_store_8(volatile void* ptr, uint64_t val)
                emit_call_helper(&ctx, &litpool, (void*)jit_xtensa_atomic_store_8);
                break;
            }

            case 0xEE: { // ATOMIC.FENCE
                emit_call_helper(&ctx, &litpool, (void*)jit_helper_atomic_fence);
                break;
            }

            case 0xF0:   // ATOMIC.RMW.ADD.I64 Rd, Ra, Rv
            case 0xF1:   // ATOMIC.RMW.SUB.I64 Rd, Ra, Rv
            case 0xF2:   // ATOMIC.RMW.AND.I64 Rd, Ra, Rv
            case 0xF3:   // ATOMIC.RMW.OR.I64 Rd, Ra, Rv
            case 0xF4:   // ATOMIC.RMW.XOR.I64 Rd, Ra, Rv
            case 0xF5: { // ATOMIC.RMW.XCHG.I64 Rd, Ra, Rv
                if (pc + 3 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                uint8_t rv = *pc++;

                // Use wrapper functions for correct ABI
                void* helper = NULL;
                switch (op) {
                    case 0xF0: helper = (void*)jit_xtensa_atomic_fetch_add_8_out; break;
                    case 0xF1: helper = (void*)jit_xtensa_atomic_fetch_sub_8_out; break;
                    case 0xF2: helper = (void*)jit_xtensa_atomic_fetch_and_8_out; break;
                    case 0xF3: helper = (void*)jit_xtensa_atomic_fetch_or_8_out; break;
                    case 0xF4: helper = (void*)jit_xtensa_atomic_fetch_xor_8_out; break;
                    case 0xF5: helper = (void*)jit_xtensa_atomic_exchange_8_out; break;
                }

                /*
                 * Resolve the pointer and I64 operand from the exact SSA
                 * inputs. A helper barrier must not accidentally pass the
                 * previous generation stored in the merged vreg slot.
                 */
                bool ssa_atomic_operands = false;
                if (func_idx <= 6u) {
                    const uint8_t si = xtensa_nospill_map &&
                        xtensa_nospill_map->ssa_current_valid
                        ? xtensa_nospill_map->ssa_current_index : 0xFFu;
                    const size_t res_map_off = (si != 0xFFu)
                        ? (size_t)si * XTENSA_SSA_INSN_MAP_STRIDE +
                          XTENSA_SSA_INSN_RESULT_OFFSET : 0u;
                    ESP_LOGI(TAG, "[SSA-ATOMIC-OPERANDS] func=%u bc=%u fast=%u valid=%u index=%u count=%u ra=%u rv=%u op0=%u op1=%u res0=%u/%u res0w=%u res0slot=%u",
                             (unsigned)func_idx, (unsigned)last_off,
                             (unsigned)xtensa_nospill_fastpath,
                             (unsigned)(xtensa_nospill_map &&
                                 xtensa_nospill_map->ssa_current_valid),
                             (unsigned)si,
                             (unsigned)(si != 0xFFu
                                 ? xtensa_nospill_map->ssa_insn_operand_count[si] : 0u),
                             (unsigned)ra, (unsigned)rv,
                             (unsigned)(si != 0xFFu
                                 ? xtensa_nospill_map->ssa_insn_operand_regs[si][0] : 0xFFu),
                             (unsigned)(si != 0xFFu
                                 ? xtensa_nospill_map->ssa_insn_operand_regs[si][1] : 0xFFu),
                             (unsigned)(si != 0xFFu
                                 ? xtensa_nospill_map->ssa_insn_phys_maps[res_map_off] : 0xFFu),
                             (unsigned)(si != 0xFFu
                                 ? xtensa_nospill_map->ssa_insn_phys_maps[res_map_off + 1u] : 0xFFu),
                             (unsigned)(si != 0xFFu
                                 ? xtensa_nospill_map->ssa_insn_result_widths[si][0] : 0u),
                             (unsigned)(si != 0xFFu
                                 ? xtensa_nospill_map->ssa_insn_result_spills[si][0] : 0xFFFFu));
                }
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid &&
                    xtensa_nospill_map->ssa_insn_operand_count[
                        xtensa_nospill_map->ssa_current_index] >= 2u &&
                    xtensa_nospill_map->ssa_insn_operand_regs[
                        xtensa_nospill_map->ssa_current_index][0] == ra &&
                    xtensa_nospill_map->ssa_insn_operand_regs[
                        xtensa_nospill_map->ssa_current_index][1] == rv) {
                    const uint8_t si = xtensa_nospill_map->ssa_current_index;
                    /*
                     * The staging destinations (a10 for the pointer,
                     * a12/a13 for the I64 value) may alias the other
                     * operand's resident source: atomic_i64 lost its I64
                     * operand exactly this way, when the pointer staging
                     * overwrote a10 and the value was then copied from the
                     * clobbered register pair. Park a clobbered pointer
                     * source in a15 and materialize the I64 value before
                     * the pointer whenever a10 holds one of its halves.
                     */
                    const size_t operand_base =
                        (size_t)si * XTENSA_SSA_INSN_MAP_STRIDE +
                        XTENSA_SSA_INSN_OPERAND_OFFSET;
                    const uint8_t ptr_src =
                        xtensa_nospill_map->ssa_insn_phys_maps[operand_base];
                    const uint8_t val_lo =
                        xtensa_nospill_map->ssa_insn_phys_maps[operand_base + 2u];
                    const uint8_t val_hi =
                        xtensa_nospill_map->ssa_insn_phys_maps[operand_base + 3u];
                    const bool ptr_resident =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][0] ==
                            ESPB_XTENSA_SSA_NO_SPILL && ptr_src < 16u;
                    const bool val_resident =
                        xtensa_nospill_map->ssa_insn_operand_spills[si][1] ==
                            ESPB_XTENSA_SSA_NO_SPILL && val_lo < 16u;
                    const bool value_uses_a10 =
                        val_resident && (val_lo == 10u || val_hi == 10u);
                    const bool ptr_in_value_dst =
                        ptr_resident && (ptr_src == 12u || ptr_src == 13u);
                    bool staged = true;
                    if (ptr_in_value_dst) {
                        emit_mov_n(&ctx, 15u, ptr_src);
                        if (value_uses_a10) {
                            staged = xtensa_ssa_emit_operand_to_reg(
                                &ctx, xtensa_nospill_map, si, 1u, 12u, 13u);
                            if (staged) emit_mov_n(&ctx, 10u, 15u);
                        } else {
                            staged = xtensa_ssa_emit_operand_to_reg(
                                &ctx, xtensa_nospill_map, si, 0u, 10u, 0xFFu) &&
                                xtensa_ssa_emit_operand_to_reg(
                                &ctx, xtensa_nospill_map, si, 1u, 12u, 13u);
                        }
                    } else if (value_uses_a10) {
                        staged = xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, si, 1u, 12u, 13u);
                        if (staged) staged = xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, si, 0u, 10u, 0xFFu);
                    } else {
                        staged = xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, si, 0u, 10u, 0xFFu) &&
                            xtensa_ssa_emit_operand_to_reg(
                            &ctx, xtensa_nospill_map, si, 1u, 12u, 13u);
                    }
                    ssa_atomic_operands = staged;
                }
                if (!ssa_atomic_operands) {
                    emit_l32i(&ctx, 10, 6, (uint16_t)(ra * 8));
                    emit_l32i(&ctx, 12, 6, (uint16_t)(rv * 8));
                    emit_l32i(&ctx, 13, 6, (uint16_t)(rv * 8 + 4));
                }

                // Third argument is the destination Value[] slot. This
                // keeps the 64-bit old value out of CALL8 return registers.
                emit_addi(&ctx, 14, 6, 0);
                uint16_t out_off = (uint16_t)(rd * 8u);
                while (out_off > 127u) {
                    emit_addi(&ctx, 14, 14, 127);
                    out_off = (uint16_t)(out_off - 127u);
                }
                if (out_off != 0u)
                    emit_addi(&ctx, 14, 14, (int8_t)out_off);
                emit_call_helper(&ctx, &litpool, helper);
                if (xtensa_nospill_fastpath &&
                    xtensa_nospill_map->ssa_current_valid) {
                    xtensa_ssa_result_stage_out(
                        &ctx, xtensa_nospill_map,
                        xtensa_nospill_map->ssa_current_index);
                }
                break;
            }

            case 0xF6: { // ATOMIC.RMW.CMPXCHG.I64 Rd, Ra, Rexp, Rdes
                if (pc + 4 > end) { ctx.error = true; break; }
                uint8_t rd = *pc++;
                uint8_t ra = *pc++;
                uint8_t rexp = *pc++;
                uint8_t rdes = *pc++;

                // For cmpxchg we need to pass expected as pointer, so store it on stack first
                // Stack layout: [a1+0..7] = expected value (8 bytes)
                
                // Load expected value to temp regs and store to stack
                emit_l32i(&ctx, 8, 6, (uint16_t)(rexp * 8));       // a8 = expected low
                emit_l32i(&ctx, 9, 6, (uint16_t)(rexp * 8 + 4));   // a9 = expected high
                emit_s32i(&ctx, 8, 1, 0);                           // store low to [sp+0]
                emit_s32i(&ctx, 9, 1, 4);                           // store high to [sp+4]

                // a10 = address (v_regs[ra].ptr)
                emit_l32i(&ctx, 10, 6, (uint16_t)(ra * 8));
                // a11 = pointer to expected on stack
                emit_mov_n(&ctx, 11, 1);  // a11 = sp (points to expected)
                // For Xtensa windowed ABI, 64-bit arg must be aligned to even register pair
                // a12:a13 = desired (v_regs[rdes].i64)
                emit_l32i(&ctx, 12, 6, (uint16_t)(rdes * 8));
                emit_l32i(&ctx, 13, 6, (uint16_t)(rdes * 8 + 4));

                // Call wrapper: bool jit_xtensa_atomic_compare_exchange_8(ptr, expected*, desired)
                emit_call_helper(&ctx, &litpool, (void*)jit_xtensa_atomic_compare_exchange_8);

                // Result: expected value (possibly updated) is on stack, return value in a10 is success/fail.
                // Store success in Rexp, then copy the old/current value to Rd.
                emit_s32i(&ctx, 10, 6, (uint16_t)(rexp * 8));
                emit_movi_n(&ctx, 8, 0);
                emit_s32i(&ctx, 8, 6, (uint16_t)(rexp * 8 + 4));
                emit_l32i(&ctx, 8, 1, 0);   // old/current low
                emit_l32i(&ctx, 9, 1, 4);   // old/current high
                emit_s32i(&ctx, 8, 6, (uint16_t)(rd * 8));
                emit_s32i(&ctx, 9, 6, (uint16_t)(rd * 8 + 4));
                break;
            }

            default:
                ESP_LOGW(TAG, "Unsupported opcode 0x%02X at offset %zu", op, (size_t)(pc - start - 1));
                ctx.error = true;
                break;
        }

        /*
         * Legacy VCACHE lowerings publish their result through Value[]. Commit
         * that definition to its exact SSA physical/spill location before the
         * next instruction can consume it. This keeps the compatibility map
         * separate from the reaching-value map even when the same vreg is
         * redefined in-place.
         */
        if (xtensa_nospill_fastpath && xtensa_ssa_vcache_wrote_value &&
            xtensa_nospill_map->ssa_current_valid) {
            xtensa_ssa_result_stage_out(
                &ctx, xtensa_nospill_map,
                xtensa_nospill_map->ssa_current_index);
        }

        /*
         * Value is an eight-byte union. Every 32-bit result must have a zero
         * upper word, including results kept entirely in physical registers.
         * Do this from explicit SSA result metadata so vregs above the legacy
         * low-eight mask receive the same invariant as spilled definitions.
         */
        if (xtensa_nospill_fastpath &&
            xtensa_nospill_map->ssa_current_valid && !ctx.error) {
            const uint8_t result_index =
                xtensa_nospill_map->ssa_current_index;
            const size_t result_map_off =
                (size_t)result_index * XTENSA_SSA_INSN_MAP_STRIDE +
                XTENSA_SSA_INSN_RESULT_OFFSET;
            for (uint8_t ri = 0;
                 ri < xtensa_nospill_map->ssa_insn_result_count[result_index];
                 ++ri) {
                if (xtensa_nospill_map->ssa_insn_result_widths[
                        result_index][ri] != 32u)
                    continue;
                const uint8_t rd =
                    xtensa_nospill_map->ssa_insn_result_regs[result_index][ri];
                if (rd >= 64u) continue;
                const uint8_t result_hi =
                    xtensa_nospill_map->ssa_insn_phys_maps[
                        result_map_off + (size_t)ri * 2u + 1u];
                emit_movi_n(&ctx, 2u, 0u);
                emit_s32i(&ctx, 2u, 6u, (uint16_t)(rd * 8u + 4u));
                if (result_hi != ESPB_XTENSA_SSA_NO_PHYS &&
                    result_hi != 2u)
                    emit_movi_n(&ctx, result_hi, 0u);
            }
        }

        if (xtensa_nospill_fastpath && xtensa_nospill_map->ssa_current_spill &&
            !xtensa_ssa_native_spill_exec && !ctx.error) {
            /*
             * VCACHE_FINISH may leave a result dirty when the legacy opcode
             * path coalesces writes. Publish those writes before copying
             * Value[] results back into the SSA spill/native locations.
             */
            XTENSA_VCACHE_FLUSH();
            xtensa_ssa_spill_stage_out(&ctx, xtensa_nospill_map,
                                       xtensa_nospill_map->ssa_current_index);
        }

        if ((xtensa_nospill_barrier || xtensa_ssa_spill_live_bridge) &&
            !ctx.error) {
            XTENSA_VCACHE_FLUSH();
            emit_mov_n(&ctx, 11, 6);
            if (xtensa_nospill_map->ssa_current_valid &&
                xtensa_nospill_map->ssa_insn_phys_maps) {
                const uint8_t barrier_index =
                    xtensa_nospill_map->ssa_current_index;
                const uint16_t reload_index =
                    (uint16_t)barrier_index + 1u;
                if (reload_index >= xtensa_nospill_map->ssa_insn_count) {
                    ctx.error = true;
                } else {
                    if (func_idx <= 3u && (op == 0x53u || op == 0x55u)) {
                        const uint64_t save_mask = xtensa_ssa_barrier_mask_get(
                            xtensa_nospill_map, barrier_index,
                            XTENSA_SSA_BARRIER_MASK_SAVE);
                        const uint64_t reload_mask = xtensa_ssa_barrier_mask_get(
                            xtensa_nospill_map, barrier_index,
                            XTENSA_SSA_BARRIER_MASK_RELOAD);
                        const uint64_t i64_mask = xtensa_ssa_barrier_mask_get(
                            xtensa_nospill_map, barrier_index,
                            XTENSA_SSA_BARRIER_MASK_I64);
                        const size_t cur_off = (size_t)barrier_index *
                            XTENSA_SSA_INSN_MAP_STRIDE;
                        const size_t next_off = (size_t)reload_index *
                            XTENSA_SSA_INSN_MAP_STRIDE;
                        ESP_LOGI(TAG, "[SSA-BARRIER-MAP] func=%u bc=%u index=%u next=%u op=%02x save=0x%llx reload=0x%llx i64=0x%llx",
                                 (unsigned)func_idx, (unsigned)last_off,
                                 (unsigned)barrier_index, (unsigned)reload_index,
                                 (unsigned)op,
                                 (unsigned long long)save_mask,
                                 (unsigned long long)reload_mask,
                                 (unsigned long long)i64_mask);
                        for (uint8_t r = 0; r < 4u; ++r) {
                            if (!(save_mask & (UINT64_C(1) << r)) &&
                                !(reload_mask & (UINT64_C(1) << r))) continue;
                            ESP_LOGI(TAG, "[SSA-BARRIER-LOC] reg=%u cur=%u/%u cur_slot=%u next=%u/%u next_slot=%u",
                                     (unsigned)r,
                                     (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[cur_off + r],
                                     (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[cur_off + 64u + r],
                                     (unsigned)xtensa_nospill_map->ssa_insn_spill_slots[
                                         (size_t)barrier_index * 64u + r],
                                     (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[next_off + r],
                                     (unsigned)xtensa_nospill_map->ssa_insn_phys_maps[next_off + 64u + r],
                                     (unsigned)xtensa_nospill_map->ssa_insn_spill_slots[
                                         (size_t)reload_index * 64u + r]);
                        }
                    }
                    if (xtensa_ssa_native_bridge) {
                        xtensa_ssa_barrier_move_direct(
                            &ctx, xtensa_nospill_map,
                            barrier_index, reload_index);
                    } else {
                        xtensa_ssa_barrier_reload_from_vregs(
                            &ctx, xtensa_nospill_map,
                            barrier_index, reload_index);
                    }
                }
            } else {
                const uint8_t reload_lo = xtensa_nospill_map->barrier_reload_lo[xtensa_nospill_barrier_index];
                const uint8_t reload_hi = xtensa_nospill_map->barrier_reload_hi[xtensa_nospill_barrier_index];
                for (uint8_t r = 0; r < 8; ++r) {
                    const uint8_t bit = (uint8_t)(1u << r);
                    if ((reload_lo & bit) &&
                        xtensa_nospill_map->phys_lo[r] != ESPB_XTENSA_SSA_NO_PHYS)
                        emit_l32i(&ctx, xtensa_nospill_map->phys_lo[r], 6, (uint16_t)(r * 8u));
                    if ((reload_hi & bit) &&
                        xtensa_nospill_map->phys_hi[r] != ESPB_XTENSA_SSA_NO_PHYS)
                        emit_l32i(&ctx, xtensa_nospill_map->phys_hi[r], 6, (uint16_t)(r * 8u + 4u));
                }
            }
        }
#if ESPB_JIT_DEBUG
        if (opcode_count[op] != UINT16_MAX) opcode_count[op]++;
        uint32_t load_delta = ctx.emitted_loads - op_loads_before;
        uint32_t store_delta = ctx.emitted_stores - op_stores_before;
        uint32_t next_loads = (uint32_t)opcode_loads[op] + load_delta;
        uint32_t next_stores = (uint32_t)opcode_stores[op] + store_delta;
        opcode_loads[op] = (uint16_t)(next_loads > UINT16_MAX ? UINT16_MAX : next_loads);
        opcode_stores[op] = (uint16_t)(next_stores > UINT16_MAX ? UINT16_MAX : next_stores);
#endif
    }

    // Commit the final straight-line ALU block before the epilogue/fixups.
    XTENSA_VCACHE_FLUSH();
#undef XTENSA_VCACHE_FINISH
#undef XTENSA_VCACHE_FLUSH
#undef XTENSA_VCACHE_STORE
#undef XTENSA_VCACHE_LOAD
#undef XTENSA_VCACHE_FIND

    // Ensure all bytes are committed before final fixups
    emit_flush_words(&ctx);

    // Patch forward branches
    // Epilogue: Windowed ABI - emit BEFORE patching fixups so we know epilogue address
    emit_align4_with_nops(&ctx);
    uint32_t epilogue_native = (uint32_t)ctx.offset;
    /* Capture the internal result before restoring a12-a15: NO_SPILL may
       allocate v0 in any of those registers. */
    if (xtensa_internal_abi && xtensa_internal_num_returns > 0) {
        /*
         * Every END has already published its exact reaching v0 SSA operand
         * into the private Value[0] scratch at a6. Read that stable ABI slot
         * here instead of using the compatibility per-vreg map, which can
         * name an older generation after v0 has been redefined.
         */
        emit_l32i(&ctx, 2u, 6u, 0u);
        /* The internal ABI returns a full Value pair; zero a3 for I32. */
        if (function_return_width == 64u)
            emit_l32i(&ctx, 3u, 6u, 4u);
        else
            emit_movi_n(&ctx, 3u, 0u);
    }
    /* Restore exactly the callee-save registers stored by this entry. */
    if (xtensa_callee_save_mask & 0x01u) emit_l32i(&ctx, 12, 1, 40);
    if (xtensa_callee_save_mask & 0x02u) emit_l32i(&ctx, 13, 1, 44);
    if (xtensa_callee_save_mask & 0x04u) emit_l32i(&ctx, 14, 1, 48);
    if (xtensa_callee_save_mask & 0x08u) emit_l32i(&ctx, 15, 1, 52);
    emit_retw(&ctx);

    /* Secondary CALLX8 entry: arguments arrive in callee a2-a7.
       It owns a normal 64-byte frame so the shared epilogue remains valid. */
    uint32_t xtensa_internal_entry_offset = UINT32_MAX;
    uint32_t xtensa_internal_entry_jump = UINT32_MAX;
    if (xtensa_internal_abi && !ctx.error) {
        emit_align4_with_nops(&ctx);
        xtensa_internal_entry_offset = (uint32_t)ctx.offset;
        emit_entry(&ctx, 1, xtensa_jit_frame_size);
        if (xtensa_callee_save_mask & 0x01u) emit_s32i(&ctx, 12, 1, 40);
        if (xtensa_callee_save_mask & 0x02u) emit_s32i(&ctx, 13, 1, 44);
        if (xtensa_callee_save_mask & 0x04u) emit_s32i(&ctx, 14, 1, 48);
        if (xtensa_callee_save_mask & 0x08u) emit_s32i(&ctx, 15, 1, 52);
        emit_addi(&ctx, 6, 1, 32); /* private scratch Value[0] for the shared END store */
        for (uint8_t a = 0; a < xtensa_internal_num_args; ++a) {
            const uint8_t src_lo = (uint8_t)(2u + a * 2u);
            const uint8_t src_hi = (uint8_t)(src_lo + 1u);
            const uint8_t bit = (uint8_t)(1u << a);
            if (xtensa_nospill_map->livein_lo & bit)
                emit_mov_n(&ctx, xtensa_nospill_map->phys_lo[a], src_lo);
            if (xtensa_nospill_map->livein_hi & bit)
                emit_mov_n(&ctx, xtensa_nospill_map->phys_hi[a], src_hi);
        }
        for (uint8_t r = xtensa_internal_num_args; r < 8; ++r) {
            if (xtensa_internal_zero_mask & (uint8_t)(1u << r)) {
                emit_movi_n(&ctx, 8, 0);
                if (xtensa_nospill_map->livein_lo & (uint8_t)(1u << r))
                    emit_mov_n(&ctx, xtensa_nospill_map->phys_lo[r], 8);
                if (xtensa_nospill_map->livein_hi & (uint8_t)(1u << r))
                    emit_mov_n(&ctx, xtensa_nospill_map->phys_hi[r], 8);
            }
        }
        xtensa_internal_entry_jump = emit_j_placeholder(&ctx);
        emit_flush_words(&ctx);
        if (!ctx.error) {
            patch_j_at(ctx.buffer, xtensa_internal_entry_jump,
                       (int32_t)xtensa_internal_body_offset -
                       (int32_t)(xtensa_internal_entry_jump + 3u));
        }
    }

    // Also record epilogue address in bc_to_native for target_bc == code_size
    bc_to_native[code_size] = epilogue_native;

    if (xtensa_nospill_fastpath && xtensa_nospill_map->loop.enabled && !ctx.error) {
        const uint32_t loop_end_native = bc_to_native[xtensa_nospill_map->loop.end_off];
        if (loop_fixup_pos == XTENSA_BC_UNSET || loop_end_native == XTENSA_BC_UNSET) {
            ESP_LOGE(TAG, "[XTENSA-HWLOOP] unresolved LEND mapping func=%u end_bc=%u",
                     (unsigned)func_idx, (unsigned)xtensa_nospill_map->loop.end_off);
            ctx.error = true;
        } else {
            const int32_t delta = (int32_t)loop_end_native - (int32_t)(loop_fixup_pos + 4u);
            if (delta < 0 || delta > 255) {
                ESP_LOGE(TAG, "[XTENSA-HWLOOP] LEND out of range func=%u delta=%d",
                         (unsigned)func_idx, (int)delta);
                ctx.error = true;
            } else {
                store_u8_exec(ctx.buffer, loop_fixup_pos + 2u, (uint8_t)delta);
            }
        }
    }

    // Patch forward branch fixups
    for (uint32_t i = 0; i < fixup_count && !ctx.error; i++) {
        uint32_t tgt_bc = fixups[i].target_bc_off;
        uint32_t j_pos = fixups[i].j_pos_native;
        
        uint32_t tgt_native;
        if (tgt_bc == code_size) {
            // Special case: jump to epilogue (from END opcode)
            tgt_native = epilogue_native;
        } else if (tgt_bc > code_size || bc_to_native[tgt_bc] == XTENSA_BC_UNSET) {
            // Find nearest valid bc offsets for debugging
            uint32_t nearest_before = 0, nearest_after = code_size;
            for (uint32_t k = 0; k < code_size; k++) {
                if (bc_to_native[k] != XTENSA_BC_UNSET) {
                    if (k < tgt_bc && k > nearest_before) nearest_before = k;
                    if (k > tgt_bc && k < nearest_after) { nearest_after = k; break; }
                }
            }
            ESP_LOGE(TAG, "BR patch: unresolved target bc=%u (j_pos=%u, nearest_before=%u, nearest_after=%u)", 
                     (unsigned)tgt_bc, (unsigned)j_pos, (unsigned)nearest_before, (unsigned)nearest_after);
            
            // WORKAROUND: For dead code branches with invalid targets, generate an infinite loop (trap)
            // This is safer than jumping to a wrong location which could corrupt state
            // Dead code should never execute, so if it does, we want to catch it
            ESP_LOGW(TAG, "BR patch: dead code branch to invalid target bc=%u, generating trap (j to self)",
                     (unsigned)tgt_bc);
            // Patch jump to itself (infinite loop / trap) - delta = -3 for j to self
            patch_j_at(ctx.buffer, j_pos, -3);
            continue;  // Skip normal patching, go to next fixup
        }
        
        tgt_native = bc_to_native[tgt_bc];
        
        uint32_t after_j = j_pos + 3u;
        int32_t delta = (int32_t)tgt_native - (int32_t)after_j;
#if ESPB_JIT_DEBUG_OPTOCODES
        JIT_LOGI(TAG, "[FIXUP] j_pos=%u tgt_bc=%u tgt_native=%u delta=%d",
                 (unsigned)j_pos, (unsigned)tgt_bc, (unsigned)tgt_native, (int)delta);
#endif
        patch_j_at(ctx.buffer, j_pos, delta);
    }
    // Ensure any buffered bytes are committed to memory
    emit_flush_words(&ctx);

#if ESPB_JIT_DEBUG_OPTOCODES
    // Debug (BR_TABLE): dump bc_to_native mapping for selected targets
    ESP_LOGI(TAG, "bc_to_native for BR_TABLE targets:");
    uint32_t bc_targets[] = {202, 209, 216, 223};
    for (int t = 0; t < 4; t++) {
        uint32_t bc = bc_targets[t];
        if (bc < code_size) {
            uint32_t native = bc_to_native[bc];
            ESP_LOGI(TAG, "  bc=%u -> native=%u (0x%08X)", bc, native, native);
        }
    }

    // Debug (BR_TABLE): dump small area after fixups
    ESP_LOGI(TAG, "BR_TABLE dump AFTER fixups (1450-1490):");
    for (size_t dbg_off = 1450; dbg_off < 1490 && dbg_off < ctx.offset; dbg_off += 16) {
        size_t end_off = dbg_off + 16;
        if (end_off > ctx.offset) end_off = ctx.offset;
        char line[80];
        int pos = snprintf(line, sizeof(line), "[%04zu] ", dbg_off);
        for (size_t j = dbg_off; j < end_off && pos < 70; j++) {
            pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", ctx.buffer[j]);
        }
        ESP_LOGI(TAG, "%s", line);
    }

    // Debug (BR_TABLE): dump target areas for jumps
    ESP_LOGI(TAG, "BR_TABLE targets dump (1470-1500, 1530-1550, 1580-1600, 1630-1660):");
    size_t ranges[][2] = {{1470, 1500}, {1530, 1550}, {1580, 1600}, {1630, 1660}};
    for (int r = 0; r < 4; r++) {
        for (size_t dbg_off = ranges[r][0]; dbg_off < ranges[r][1] && dbg_off < ctx.offset; dbg_off += 16) {
            size_t end_off = dbg_off + 16;
            if (end_off > ctx.offset) end_off = ctx.offset;
            if (end_off > ranges[r][1]) end_off = ranges[r][1];
            char line[80];
            int pos = snprintf(line, sizeof(line), "[%04zu] ", dbg_off);
            for (size_t j = dbg_off; j < end_off && pos < 70; j++) {
                pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", ctx.buffer[j]);
            }
            ESP_LOGI(TAG, "%s", line);
        }
    }
#endif

    if (ctx.error) {
        ESP_LOGE(TAG, "Inline JIT failed at bytecode offset %u (opcode 0x%02X)", (unsigned)last_off, (unsigned)last_op);
#if ESPB_JIT_DEBUG
        heap_caps_free(opcode_stats);
#endif
        heap_caps_free(fixups);
        heap_caps_free(ctx.call_fixups);
        heap_caps_free(vcache_block_map);
        heap_caps_free(bc_to_native);
        xtensa_free_nospill_map(xtensa_nospill_map);
        espb_exec_free(buffer);
        return ESPB_ERR_INVALID_STATE;
    }

    // NOTE: do NOT byte-read from EXEC IRAM on this target (can trigger LoadStoreError).
    // If you need debugging, implement a 32-bit word dump instead.
    
    // Sync code cache
    // NOTE: On ESP32, IRAM (0x4008xxxx) is not cache-backed; esp_cache_msync may fail.
    // Keep it disabled for now to avoid noisy errors; re-enable only if we place code in cacheable RAM.
    if (0) {
        if (ctx.offset > 0) {
            ESP_LOGI(TAG, "Syncing code cache: buffer=%p size=%zu", (void*)buffer, ctx.offset);
            xtensa_sync_code(buffer, ctx.offset);
        }
    }

    // Shrink-to-fit: release unused EXEC heap to avoid fragmentation.
    // Keep alignment to 4 bytes for safety.
    size_t used_size = (ctx.offset + 3u) & ~3u;
    if (used_size > 0 && used_size < ctx.capacity) {
        uint8_t *shrunk = (uint8_t*)espb_exec_realloc(buffer, used_size);
        if (shrunk) {
            buffer = shrunk;
            ctx.buffer = shrunk;
            ctx.capacity = used_size;
        } else {
            ESP_LOGW(TAG, "Failed to shrink JIT buffer (used=%zu, cap=%zu), keeping original", used_size, ctx.capacity);
        }
    }

    // The shrink realloc above may have MOVED the code buffer. Direct CALL8
    // helper branches were resolved against the emission-time buffer address,
    // so re-resolve every recorded call against the final address before the
    // generated code is executed.
    for (uint32_t i = 0; i < ctx.call_fixup_count && !ctx.error; i++) {
        const uintptr_t call_pc = (uintptr_t)buffer + ctx.call_fixups[i].pos;
        const int64_t delta = (int64_t)ctx.call_fixups[i].target - ((int64_t)call_pc + 4);
        if ((delta & 3) != 0 || delta < -524288LL || delta > 524284LL) {
            ESP_LOGE(TAG, "call8 repatch: delta out of range (%lld) pos=%u",
                     (long long)delta, (unsigned)ctx.call_fixups[i].pos);
            ctx.error = true;
            break;
        }
        patch_call8_at(buffer, ctx.call_fixups[i].pos, (int32_t)delta);
    }

    if (ctx.error) {
        ESP_LOGE(TAG, "Inline JIT call8 repatch failed; discarding compiled code");
#if ESPB_JIT_DEBUG
        heap_caps_free(opcode_stats);
#endif
        heap_caps_free(fixups);
        heap_caps_free(ctx.call_fixups);
        heap_caps_free(vcache_block_map);
        heap_caps_free(bc_to_native);
        xtensa_free_nospill_map(xtensa_nospill_map);
        espb_exec_free(buffer);
        return ESPB_ERR_INVALID_STATE;
    }

    /* TEMP DIAGNOSTIC: dump the full native code and bc map of every
       compiled function so small helper functions are visible offline. */
#if ESPB_JIT_DEBUG
    if (ctx.offset > 0u) {
        for (size_t dbg_bc = 0u; dbg_bc < code_size; ++dbg_bc) {
            if (bc_to_native[dbg_bc] != XTENSA_BC_UNSET)
                ESP_LOGI(TAG, "[JIT-ASM-MAP] bc=%u native=%u",
                         (unsigned)dbg_bc, (unsigned)bc_to_native[dbg_bc]);
        }
        size_t dbg_hi = ctx.offset;
        dbg_hi &= ~(size_t)3u;
        for (size_t dbg_off = 0u; dbg_off + 4u <= dbg_hi; dbg_off += 4u) {
            uint32_t dbg_word = 0u;
            memcpy(&dbg_word, buffer + dbg_off, 4u);
            ESP_LOGI(TAG, "[JIT-ASM] %04u=%08x", (unsigned)dbg_off, (unsigned)dbg_word);
        }
    }
#endif

#if ESPB_JIT_DEBUG
    heap_caps_free(opcode_stats);
#endif
    heap_caps_free(fixups);
    heap_caps_free(ctx.call_fixups);
    heap_caps_free(vcache_block_map);
    heap_caps_free(bc_to_native);
    xtensa_free_nospill_map(xtensa_nospill_map);

    ESP_LOGI(TAG, "[jit-codegen] func=%u code_bytes=%u l32i=%u s32i=%u vcache_hits=%u vcache_spills=%u vcache_coalesced=%u",
             (unsigned)func_idx, (unsigned)ctx.offset, (unsigned)ctx.emitted_loads,
             (unsigned)ctx.emitted_stores, (unsigned)vcache_hits,
             (unsigned)vcache_spills, (unsigned)vcache_coalesced_writes);
#if ESPB_JIT_DEBUG
    for (uint32_t opcode = 0; opcode < 256; ++opcode) {
        if (opcode_count[opcode] != 0 &&
            (opcode_loads[opcode] != 0 || opcode_stores[opcode] != 0)) {
            ESP_LOGI(TAG, "[jit-opstat] func=%u op=0x%02X count=%u l32i=%u s32i=%u",
                     (unsigned)func_idx, (unsigned)opcode,
                     (unsigned)opcode_count[opcode],
                     (unsigned)opcode_loads[opcode],
                     (unsigned)opcode_stores[opcode]);
        }
    }
#endif

    if (xtensa_internal_abi && !ctx.error) {
        /* Rebind after possible shrink/realloc of the executable buffer. */
        xtensa_jit_body->jit_code_internal =
            (void*)(buffer + xtensa_internal_entry_offset);
        ESP_LOGI(TAG, "[XTENSA-ABI] register-only entry func=%u args=%u returns=%u zero=0x%02x entry_off=%u body_off=%u",
                 (unsigned)func_idx, (unsigned)xtensa_internal_num_args,
                 (unsigned)xtensa_internal_num_returns, (unsigned)xtensa_internal_zero_mask,
                 (unsigned)xtensa_internal_entry_offset, (unsigned)xtensa_internal_body_offset);
    } else {
        xtensa_jit_body->jit_internal_abi = 0;
        xtensa_jit_body->jit_code_internal = NULL;
    }
#if ESPB_JIT_DEBUG
    if (code_size > 300u) {
        const uint32_t jit_stack_at_return = uxTaskGetStackHighWaterMark(NULL);
        const bool heap_ok = heap_caps_check_integrity_all(true);
        ESP_LOGI(TAG, "[NO_SPILL_STACK] phase=compile_return func=%u code=%u stack_words=%u heap_ok=%u emitted=%u capacity=%u",
                 (unsigned)func_idx, (unsigned)code_size,
                 (unsigned)jit_stack_at_return, (unsigned)heap_ok,
                 (unsigned)ctx.offset, (unsigned)ctx.capacity);
    }
#endif
    *out_code = buffer;
    *out_size = ctx.offset;

#if ESPB_JIT_DEBUG
    ESP_LOGI(TAG, "Inline JIT compiled: %zu bytes at %p", ctx.offset, (void*)buffer);
#endif
    
#if ESPB_JIT_DEBUG_OPTOCODES
    // DEBUG: Dump JIT buffer to verify correct encoding (very verbose)
    // NOTE: IRAM on Xtensa ESP32 does NOT support byte reads! Must use 32-bit word reads.
    {
        // Dump first 64 bytes
        ESP_LOGI(TAG, "[jit-dump] First 64 bytes of JIT buffer:");
        for (size_t i = 0; i < 64 && i < ctx.offset; i += 16) {
            char line[80];
            int pos = snprintf(line, sizeof(line), "%03zu: ", i);
            for (size_t j = 0; j < 16 && (i + j) < ctx.offset; j++) {
                size_t byte_pos = i + j;
                size_t word_pos = byte_pos & ~3u;
                uint32_t word = *(volatile uint32_t*)(buffer + word_pos);
                uint8_t byte_val = (uint8_t)(word >> (8u * (byte_pos & 3u)));
                pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", byte_val);
            }
            ESP_LOGI(TAG, "[jit-dump] %s", line);
        }

        // Dump area around offset 256-300 (where crash at 268 may happen)
        if (ctx.offset > 256) {
            ESP_LOGI(TAG, "[jit-dump] Bytes 256-300 (crash area):");
            for (size_t i = 256; i < 300 && i < ctx.offset; i += 16) {
                char line[80];
                int pos = snprintf(line, sizeof(line), "%03zu: ", i);
                for (size_t j = 0; j < 16 && (i + j) < ctx.offset; j++) {
                    size_t byte_pos = i + j;
                    size_t word_pos = byte_pos & ~3u;
                    uint32_t word = *(volatile uint32_t*)(buffer + word_pos);
                    uint8_t byte_val = (uint8_t)(word >> (8u * (byte_pos & 3u)));
                    pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", byte_val);
                }
                ESP_LOGI(TAG, "[jit-dump] %s", line);
            }
        }

        // Dump area around offset 300-400 and 500-600 (where crash may happen)
        if (ctx.offset >= 300) {
            ESP_LOGI(TAG, "[jit-dump] Bytes 300-400 (SUB/ZEXT/SHRU area):");
            for (size_t i = 300; i < 400 && i < ctx.offset; i += 16) {
                char line[80];
                int pos = snprintf(line, sizeof(line), "%03zu: ", i);
                for (size_t j = 0; j < 16 && (i + j) < ctx.offset; j++) {
                    size_t byte_pos = i + j;
                    size_t word_pos = byte_pos & ~3u;
                    uint32_t word = *(volatile uint32_t*)(buffer + word_pos);
                    uint8_t byte_val = (uint8_t)(word >> (8u * (byte_pos & 3u)));
                    pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", byte_val);
                }
                ESP_LOGI(TAG, "[jit-dump] %s", line);
            }
        }
        if (ctx.offset >= 500) {
            ESP_LOGI(TAG, "[jit-dump] Bytes 500-600 (post-loop area):");
            for (size_t i = 500; i < 600 && i < ctx.offset; i += 16) {
                char line[80];
                int pos = snprintf(line, sizeof(line), "%03zu: ", i);
                for (size_t j = 0; j < 16 && (i + j) < ctx.offset; j++) {
                    size_t byte_pos = i + j;
                    size_t word_pos = byte_pos & ~3u;
                    uint32_t word = *(volatile uint32_t*)(buffer + word_pos);
                    uint8_t byte_val = (uint8_t)(word >> (8u * (byte_pos & 3u)));
                    pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", byte_val);
                }
                ESP_LOGI(TAG, "[jit-dump] %s", line);
            }
        }
        // Dump bytes 900-1000 where SHRU.I64.IMM8 should be
        if (ctx.offset >= 900) {
            ESP_LOGI(TAG, "[jit-dump] Bytes 900-1000 (SHRU.I64.IMM8 area):");
            for (size_t i = 900; i < 1000 && i < ctx.offset; i += 16) {
                char line[80];
                int pos = snprintf(line, sizeof(line), "%03zu: ", i);
                for (size_t j = 0; j < 16 && (i + j) < ctx.offset; j++) {
                    size_t byte_pos = i + j;
                    size_t word_pos = byte_pos & ~3u;
                    uint32_t word = *(volatile uint32_t*)(buffer + word_pos);
                    uint8_t byte_val = (uint8_t)(word >> (8u * (byte_pos & 3u)));
                    pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", byte_val);
                }
                ESP_LOGI(TAG, "[jit-dump] %s", line);
            }
        }
    }
#endif
    /*
     * The SSA lowering addresses Value[] slots by per-generation register
     * index, which exceeds header.num_virtual_regs. Every caller-side
     * Value[] frame (dispatcher alloca, direct-call outgoing frame, host
     * entry buffer) must be sized from this count, not from the header.
     */
    if (xtensa_nospill_fastpath && xtensa_nospill_map &&
        xtensa_nospill_map->ssa_register_count > 0u) {
        xtensa_jit_body->jit_ssa_frame_regs =
            xtensa_nospill_map->ssa_register_count;
    }
    /* Function-level summary, always on: CI parses these lines from the QEMU
     * logs to verify the native SSA allocator actually ran, including its
     * barrier and CALL coverage. */
    printf("[XTENSA-SSA-USE] func=%u path=%s barriers=%u calls=%u bytes=%u spill=%u\n",
           (unsigned)func_idx,
           xtensa_nospill_fastpath ? "ssa_nospill" : "legacy",
           (unsigned)(xtensa_nospill_map ? xtensa_nospill_map->barrier_count : 0u),
           (unsigned)(xtensa_nospill_map ? xtensa_nospill_map->call_count : 0u),
           (unsigned)ctx.offset,
           (unsigned)(xtensa_nospill_map ? xtensa_nospill_map->ssa_spill_count : 0u));
    return ESPB_OK;
}
