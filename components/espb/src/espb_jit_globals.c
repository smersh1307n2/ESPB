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
#include "espb_jit_globals.h"
#ifdef ESP_PLATFORM
#include "esp_log.h"
#endif

#include <string.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
extern int g_espb_i64_probe_window;
#define ESPB_GLOBAL_PROBE(...) \
    do { if (g_espb_i64_probe_window) { ESP_LOGI("espb_globals", __VA_ARGS__); } } while (0)
#else
#define ESPB_GLOBAL_PROBE(...) do { } while (0)
#endif

#ifndef ESPB_JIT_DEBUG
#define ESPB_JIT_DEBUG 0
#endif

static inline uint8_t espb_value_size(EspbValueType t) {
    switch (t) {
        case ESPB_TYPE_I8:  case ESPB_TYPE_U8:  return 1;
        case ESPB_TYPE_I16: case ESPB_TYPE_U16: return 2;
        case ESPB_TYPE_I32: case ESPB_TYPE_U32: case ESPB_TYPE_F32: case ESPB_TYPE_BOOL: case ESPB_TYPE_PTR: return 4;
        case ESPB_TYPE_I64: case ESPB_TYPE_U64: case ESPB_TYPE_F64: return 8;
        default: return 8;
    }
}

void espb_jit_ld_global_addr_xtensa_trace(EspbInstance* instance, uint16_t symbol_idx,
                                               Value* v_regs, uint16_t num_virtual_regs,
                                               uint8_t rd, uintptr_t caller_sp) {
#ifdef ESP_PLATFORM
    static uint32_t trace_count = 0;
    EspbInstance *slot_before = *(EspbInstance **)(caller_sp + 32u);
    if (trace_count < 32u) {
        ++trace_count;
        ESP_LOGI("espb_jit_globals",
                 "[XTENSA-LDGA-CONTEXT] instance=%p caller_sp=%p slot_before=%p symbol=%u vregs=%p rd=%u",
                 (void *)instance, (void *)caller_sp, (void *)slot_before,
                 (unsigned)symbol_idx, (void *)v_regs, (unsigned)rd);
    }
    espb_jit_ld_global_addr(instance, symbol_idx, v_regs, num_virtual_regs, rd);
    EspbInstance *slot_after = *(EspbInstance **)(caller_sp + 32u);
    if (trace_count <= 32u) {
        ESP_LOGI("espb_jit_globals",
                 "[XTENSA-LDGA-SLOT-AFTER] caller_sp=%p slot_after=%p symbol=%u",
                 (void *)caller_sp, (void *)slot_after, (unsigned)symbol_idx);
    }
#else
    (void)caller_sp;
    espb_jit_ld_global_addr(instance, symbol_idx, v_regs, num_virtual_regs, rd);
#endif
}

void espb_jit_ld_global_addr(EspbInstance* instance, uint16_t symbol_idx, Value* v_regs, uint16_t num_virtual_regs, uint8_t rd) {
#if ESPB_JIT_DEBUG
    // Debug: print return address to understand where we're called from
    void* ret_addr = __builtin_return_address(0);
    printf("[jit] LD_GLOBAL_ADDR: sym=%u rd=%u num_vregs=%u instance=%p v_regs=%p ret_addr=%p\n", 
           (unsigned)symbol_idx, (unsigned)rd, (unsigned)num_virtual_regs,
           (void*)instance, (void*)v_regs, ret_addr);
#endif
    if (!instance || !instance->module || !v_regs) return;
    if (rd >= num_virtual_regs) return;

    EspbModule* module = (EspbModule*)instance->module;
    uintptr_t addr = 0;

    // Function pointer flag: high bit set
    if (symbol_idx & 0x8000) {
        uint32_t func_idx = (uint32_t)(symbol_idx & 0x7FFF);
        if (module->func_ptr_map_by_index && func_idx < module->func_ptr_map_by_index_size && instance->memory_data) {
            uint32_t data_offset = module->func_ptr_map_by_index[func_idx];
            if (data_offset != UINT32_MAX) {
                addr = (uintptr_t)(instance->memory_data + data_offset);
            } else {
                return;
            }
        } else {
            return;
        }
    } else {
        if (symbol_idx >= module->num_globals) return;
        const EspbGlobalDesc* g = &module->globals[symbol_idx];
        if (g->init_kind == ESPB_INIT_KIND_DATA_OFFSET) {
            if (!instance->memory_data) return;
            addr = (uintptr_t)(instance->memory_data + g->initializer.data_section_offset);
        } else if (g->init_kind == ESPB_INIT_KIND_CONST || g->init_kind == ESPB_INIT_KIND_ZERO) {
            if (!instance->globals_data || !instance->global_offsets) return;
            addr = (uintptr_t)(instance->globals_data + instance->global_offsets[symbol_idx]);
        } else {
            return;
        }
    }

#if ESPB_JIT_DEBUG
    if (addr != 0) {
        const char *s = (const char *)addr;
        printf("[jit] LD_GLOBAL_ADDR: sym=%u addr=%p str=%.40s\n",
               (unsigned)symbol_idx, (void*)addr, s);
    }
#endif

    memset(&v_regs[rd], 0, sizeof(Value));
    SET_TYPE(v_regs[rd], ESPB_TYPE_PTR);
    V_PTR(v_regs[rd]) = (void*)addr;
}

void espb_jit_ld_global(EspbInstance* instance, uint16_t global_idx, Value* v_regs, uint16_t num_virtual_regs, uint8_t rd) {
    if (!instance || !instance->module || !v_regs) return;
    if (rd >= num_virtual_regs) return;

    EspbModule* module = (EspbModule*)instance->module;
    if (global_idx >= module->num_globals) return;

    const EspbGlobalDesc* g = &module->globals[global_idx];
    uint8_t size = espb_value_size(g->type);

    uint8_t* base = NULL;
    if (g->init_kind == ESPB_INIT_KIND_DATA_OFFSET) {
        if (!instance->memory_data) return;
        base = instance->memory_data + g->initializer.data_section_offset;
        if (g->type == ESPB_TYPE_PTR) {
            // Return address itself
            uintptr_t addr = (uintptr_t)base;
            memset(&v_regs[rd], 0, sizeof(Value));
            SET_TYPE(v_regs[rd], ESPB_TYPE_PTR);
            V_PTR(v_regs[rd]) = (void*)addr;
            return;
        }
    } else {
        if (!instance->globals_data || !instance->global_offsets) return;
        base = instance->globals_data + instance->global_offsets[global_idx];
    }

    memset(&v_regs[rd], 0, sizeof(Value));
    memcpy(&V_RAW(v_regs[rd]), base, size);
    SET_TYPE(v_regs[rd], g->type);
    if (size == 8) {
        uint64_t v; memcpy(&v, base, 8);
        ESPB_GLOBAL_PROBE("[GLOBAL-PROBE] ld idx=%u rd=%u val=0x%016llx",
                          (unsigned)global_idx, (unsigned)rd, (unsigned long long)v);
    }
}

void espb_jit_st_global(EspbInstance* instance, uint16_t global_idx, const Value* v_regs, uint16_t num_virtual_regs, uint8_t rs) {
    if (!instance || !instance->module || !v_regs) return;
    if (rs >= num_virtual_regs) return;

    EspbModule* module = (EspbModule*)instance->module;
    if (global_idx >= module->num_globals) return;

    const EspbGlobalDesc* g = &module->globals[global_idx];
    if (!g->mutability) return;

    uint8_t* target_addr = NULL;
    if (g->init_kind == ESPB_INIT_KIND_DATA_OFFSET) {
        if (!instance->memory_data) return;
        target_addr = instance->memory_data + g->initializer.data_section_offset;
    } else {
        if (!instance->globals_data || !instance->global_offsets) return;
        target_addr = instance->globals_data + instance->global_offsets[global_idx];
    }

    uint8_t size = espb_value_size(g->type);
    memcpy(target_addr, &V_RAW(v_regs[rs]), size);
    if (size == 8) {
        uint64_t v; memcpy(&v, target_addr, 8);
        ESPB_GLOBAL_PROBE("[GLOBAL-PROBE] st idx=%u rs=%u mut=%u nglob=%u val=0x%016llx",
                          (unsigned)global_idx, (unsigned)rs,
                          (unsigned)g->mutability, (unsigned)module->num_globals,
                          (unsigned long long)v);
    }
}
