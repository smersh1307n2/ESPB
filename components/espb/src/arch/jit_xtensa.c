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
// Xtensa Native JIT Backend for ESP32/ESP32-S2/ESP32-S3
// Uses Windowed ABI (standard for ESP32)
//
// Based on RISC-V JIT architecture but adapted for Xtensa ISA.

#include "espb_interpreter_common_types.h"
#include "espb_jit.h"
#include "espb_jit_helpers.h"
#include "espb_jit_globals.h"
#include "espb_jit_import_call.h"

#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "espb_exec_memory.h"
#include "esp_log.h"
#include "esp_memory_utils.h"  // esp_ptr_in_iram

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#ifndef ESPB_JIT_DEBUG
#define ESPB_JIT_DEBUG 0
#endif

#if ESPB_JIT_DEBUG
#define JIT_LOGI ESP_LOGI
#define JIT_LOGD ESP_LOGD
#define JIT_LOGW ESP_LOGW
#else
#define JIT_LOGI(tag, fmt, ...) ((void)0)
#define JIT_LOGD(tag, fmt, ...) ((void)0)
#define JIT_LOGW(tag, fmt, ...) ((void)0)
#endif

static const char* TAG = "espb_jit_xtensa";

// ===== Main compilation entry point =====

// Forward declaration for inline JIT
EspbResult espb_jit_compile_function_xtensa_inline(
    EspbInstance* instance,
    uint32_t func_idx,
    const EspbFunctionBody* body,
    void** out_code,
    size_t* out_size
);

EspbResult espb_jit_compile_function(EspbInstance *instance,
                                    uint32_t func_idx,
                                    const EspbFunctionBody *body,
                                    void **out_code,
                                    size_t *out_size)
{
    if (!instance || !body || !out_code || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    // Switch to inline JIT (no ops-trampoline)
    JIT_LOGI(TAG, "Redirecting to inline Xtensa JIT for func_idx=%u", (unsigned)func_idx);
    return espb_jit_compile_function_xtensa_inline(instance, func_idx, body, out_code, out_size);

}
