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
#include "espb_jit_dispatcher.h"
#include "espb_interpreter.h" // Для espb_call_function

#include <stdio.h>
#include <string.h>  // Для memset

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_memory_utils.h"  // for esp_ptr_executable, esp_ptr_in_iram, esp_ptr_in_dram
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"


// БЫСТРОЕ ОТКЛЮЧЕНИЕ JIT: раскомментируйте следующие 2 строки
 //#undef CONFIG_ESPB_JIT_ENABLED
 //#define CONFIG_ESPB_JIT_ENABLED 0

#if CONFIG_ESPB_JIT_ENABLED
#include "espb_jit.h"         // Для espb_jit_compile_function
#endif

#if CONFIG_ESPB_JIT_ENABLED
static size_t total_jit_size = 0;
#endif

/*
 * Keep the active instance at the execution boundary as a compatibility
 * recovery source for generated Xtensa helper calls. Nested JIT executions
 * save/restore this TLS value, so recursive calls remain instance-correct.
 */
static __thread EspbInstance *s_active_jit_instance;
static __thread Value *s_active_jit_vregs;

EspbInstance *espb_jit_get_active_instance(void) {
    return s_active_jit_instance;
}

Value *espb_jit_get_active_vregs(void) {
    return s_active_jit_vregs;
}

Value *espb_jit_set_active_vregs(Value *v_regs) {
    Value *previous = s_active_jit_vregs;
    s_active_jit_vregs = v_regs;
    return previous;
}

static uint8_t espb_get_declared_num_args_for_local(const EspbInstance *instance, uint32_t local_func_idx) {
    if (!instance || !instance->module) return 0;
    const EspbModule *m = instance->module;
    if (!m->function_signature_indices || !m->signatures) return 0;
    if (local_func_idx >= m->num_functions) return 0;
    uint16_t sig_idx = m->function_signature_indices[local_func_idx];
    if (sig_idx >= m->num_signatures) return 0;
    const EspbFuncSignature *sig = &m->signatures[sig_idx];
    return sig ? sig->num_params : 0;
}
static inline uint16_t espb_jit_frame_regs(const EspbFunctionBody *body) {
    uint16_t regs = body->header.num_virtual_regs;
    if (regs == 0 || regs > 256) regs = 256;
    uint16_t max_used = (uint16_t)body->header.max_reg_used + 1u;
    if (max_used > regs) regs = max_used;
    /* The compiled SSA body addresses Value[] slots by per-generation
       index, which can exceed the declared register file. */
    if (body->jit_ssa_frame_regs > regs) regs = body->jit_ssa_frame_regs;
    if (regs < 24u) regs = 24u;
    return regs;
}

EspbResult espb_execute_function(EspbInstance *instance, ExecutionContext *exec_ctx, uint32_t func_idx, const Value *args, Value *results) {
#if CONFIG_ESPB_JIT_ENABLED
    if (!instance || !instance->module) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    // FAST PATH: если в модуле вообще нет HOT функций, JIT не может быть использован.
    // В этом случае важно не платить за какие-либо JIT-проверки и сразу идти в интерпретатор.
    if (__builtin_expect(instance->jit_hot_function_count == 0, 1)) {
        return espb_call_function(instance, exec_ctx, func_idx, args, results);
    }

    // Проверка, что func_idx находится в пределах внутренних функций модуля
    uint32_t num_imported_funcs = instance->module->num_imported_funcs;
    if (func_idx < num_imported_funcs || func_idx >= (num_imported_funcs + instance->module->num_functions)) {
        // TODO: Обработка вызова импортированных функций, если это необходимо
        // В данный момент диспетчер работает только для внутренних функций.
        return espb_call_function(instance, exec_ctx, func_idx, args, results);
    }

    uint32_t local_func_idx = func_idx - num_imported_funcs;
    EspbFunctionBody *body = &instance->module->function_bodies[local_func_idx];

    // Проверяем флаг ESPB_FUNC_FLAG_HOT (0x40) - должна ли функция компилироваться через JIT
    bool is_hot_function = (body->header.flags & ESPB_FUNC_FLAG_HOT) != 0;

    // Проверяем, скомпилирована ли функция
    if (body->is_jit_compiled && body->jit_code != NULL) {
        // JIT-путь
        uint8_t num_args = espb_get_declared_num_args_for_local(instance, local_func_idx);
        return execute_jit_code(instance, body->jit_code, args, num_args, results, espb_jit_frame_regs(body));
    }
    
    // Функция НЕ скомпилирована
    // Компилируем ТОЛЬКО если установлен флаг ESPB_FUNC_FLAG_HOT
    if (!is_hot_function) {
        // Функция НЕ помечена как HOT - выполняем через интерпретатор (по умолчанию)
        return espb_call_function(instance, exec_ctx, func_idx, args, results);
    }

    // Функция помечена как HOT - пытаемся JIT-компиляцию
    void* jit_code = NULL;
    size_t jit_size = 0;
    EspbResult jit_res = espb_jit_compile_function(instance, func_idx, body, &jit_code, &jit_size);

    if (jit_res == ESPB_OK) {
        total_jit_size += jit_size;
        printf("[JIT] Compiled HOT function %u, code size: %zu bytes. Total JIT size: %zu bytes\n", (unsigned)func_idx, jit_size, total_jit_size);
        body->jit_code = jit_code;
        body->jit_code_size = jit_size;
        body->is_jit_compiled = true;
        
        // Добавляем в JIT cache
        if (instance->jit_cache) {
            espb_jit_cache_insert(instance->jit_cache, func_idx, jit_code, jit_size);
        }
        
        // Выполняем через JIT
        uint8_t num_args = espb_get_declared_num_args_for_local(instance, local_func_idx);
        return execute_jit_code(instance, body->jit_code, args, num_args, results, espb_jit_frame_regs(body));
    } else {
        // Если JIT-компиляция не удалась, выполняем в интерпретаторе
        printf("[JIT] Failed to compile HOT function %u (error %d), using interpreter\n", (unsigned)func_idx, jit_res);
        return espb_call_function(instance, exec_ctx, func_idx, args, results);
    }
#else
    return espb_call_function(instance, exec_ctx, func_idx, args, results);
#endif
}

EspbResult espb_execute_function_jit_only(EspbInstance *instance, ExecutionContext *exec_ctx, uint32_t func_idx, const Value *args, Value *results) {
#if CONFIG_ESPB_JIT_ENABLED
    if (!instance || !instance->module) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    uint32_t num_imported_funcs = instance->module->num_imported_funcs;

    // JIT-only поддерживает только внутренние (не импортированные) функции.
    if (func_idx < num_imported_funcs || func_idx >= (num_imported_funcs + instance->module->num_functions)) {
        return ESPB_ERR_INVALID_FUNC_INDEX;
    }

    uint32_t local_func_idx = func_idx - num_imported_funcs;
    EspbFunctionBody *body = &instance->module->function_bodies[local_func_idx];

    // Если уже скомпилировано — сразу выполняем.
    if (body->is_jit_compiled && body->jit_code != NULL) {
        uint8_t num_args = espb_get_declared_num_args_for_local(instance, local_func_idx);
        return execute_jit_code(instance, body->jit_code, args, num_args, results, espb_jit_frame_regs(body));
    }

    // Пытаемся скомпилировать. Если не вышло — возвращаем ошибку (без interpreter fallback).
    void *jit_code = NULL;
    size_t jit_size = 0;
    EspbResult jit_res = espb_jit_compile_function(instance, func_idx, body, &jit_code, &jit_size);
    if (jit_res != ESPB_OK) {
        return jit_res;
    }

    total_jit_size += jit_size;
    printf("[JIT] Compiled function %u, code size: %zu bytes. Total JIT size: %zu bytes\n", (unsigned)func_idx, jit_size, total_jit_size);
    body->jit_code = jit_code;
    body->jit_code_size = jit_size;
    body->is_jit_compiled = true;

    uint8_t num_args = espb_get_declared_num_args_for_local(instance, local_func_idx);
    return execute_jit_code(instance, body->jit_code, args, num_args, results, espb_jit_frame_regs(body));
#else
    return ESPB_ERR_UNSUPPORTED; // JIT is disabled
#endif
}

#if CONFIG_ESPB_JIT_ENABLED
EspbResult execute_jit_code(EspbInstance *instance, void *jit_code, const Value *args, uint8_t num_args, Value *results, uint16_t num_virtual_regs) {
    if (!jit_code) {
        printf("JIT: Error - jit_code is NULL\n");
        return ESPB_ERR_INVALID_OPERAND;
    }
    
    // Валидация JIT кода перед выполнением.
    // На ESP32-C6 esp_ptr_in_dram() может ошибочно срабатывать на IRAM-адресах,
    // поэтому допускаем IRAM/ROM и запрещаем всё остальное.
    if (!esp_ptr_in_iram(jit_code) && !esp_ptr_in_rom(jit_code)) {
        printf("[JIT ERROR] JIT code at %p is not in IRAM/ROM!\n", jit_code);
        return ESPB_ERR_INVALID_OPERAND;
    }
    
    // Проверяем валидность instance
    if (!instance || !instance->module) {
        printf("[JIT ERROR] Invalid instance: %p\n", instance);
        return ESPB_ERR_INVALID_OPERAND;
    }
    
    // Указатель на скомпилированный JIT код как функцию
    // Сигнатура: void (*jit_func)(EspbInstance *instance, Value *v_regs)
    typedef void (*JitFunc)(EspbInstance *instance, Value *v_regs);
    
    JitFunc jit_func = (JitFunc)jit_code;
    
    // ОПТИМИЗАЦИЯ: Выделяем только необходимое количество регистров из метаданных функции
    // Ограничиваем максимум 256 регистров для безопасности
    uint16_t actual_regs = num_virtual_regs > 256 ? 256 : num_virtual_regs;
    if (actual_regs < 24) actual_regs = 24; // Reserve space for R16..R23 temporaries

    // Выделяем v_regs динамически на стеке (VLA - Variable Length Array)
    Value v_regs[actual_regs] __attribute__((aligned(8)));
    // Argument registers are overwritten below; clear only the remaining
    // virtual registers to avoid redundant writes on every JIT invocation.
    uint8_t copied_args = 0;
    if (args) {
        copied_args = num_args;
        if (copied_args > actual_regs) copied_args = (uint8_t)actual_regs;
        for (uint8_t i = 0; i < copied_args; ++i) {
            v_regs[i] = args[i];
        }
    }
    if ((uint16_t)copied_args < actual_regs) {
        memset(v_regs + copied_args, 0,
               (size_t)(actual_regs - copied_args) * sizeof(Value));
    }
    
    // ОПТИМИЗАЦИЯ #2: Убраны избыточные проверки (только в debug режиме)
    #if LOG_LOCAL_LEVEL >= ESP_LOG_DEBUG
    // Проверка выравнивания только в debug
    if (((uintptr_t)v_regs & 0x7) != 0) {
        printf("JIT ERROR: v_regs not aligned: %p\n", v_regs);
    }
    #endif
    
    // ОПТИМИЗАЦИЯ #3: fence.i убран - он нужен только ОДИН РАЗ после компиляции
    // (уже выполняется в espb_jit_compile_function)
    
    // Вызываем JIT-скомпилированный код
    ESP_LOGD("espb_jit", "Calling JIT function at %p with instance=%p, v_regs=%p", jit_func, instance, v_regs);
#if defined(CONFIG_IDF_TARGET_ESP32)
    static __thread uint32_t xtensa_entry_trace_count = 0;
    if (xtensa_entry_trace_count < 16u) {
        ++xtensa_entry_trace_count;
        const uint8_t *entry_bytes = (const uint8_t *)jit_func;
        ESP_LOGI("espb_jit", "[XTENSA-JIT-ENTRY-CHECK] instance=%p v_regs=%p jit=%p argc=%u regs=%u code=%02x%02x%02x%02x",
                 (void *)instance, (void *)v_regs, (void *)jit_func,
                 (unsigned)num_args, (unsigned)num_virtual_regs,
                 entry_bytes[0], entry_bytes[1], entry_bytes[2], entry_bytes[3]);
        {
            /* TEMP DIAGNOSTIC: raw incoming argument staging. */
            uint64_t a0 = 0, a1 = 0, a2 = 0;
            if (num_args > 0) a0 = V_U64(v_regs[0]);
            if (num_args > 1) a1 = V_U64(v_regs[1]);
            if (num_args > 2) a2 = V_U64(v_regs[2]);
            ESP_LOGI("espb_jit", "[XTENSA-JIT-ENTRY-ARGS] jit=%p argc=%u a0=%016llx a1=%016llx a2=%016llx",
                     (void *)jit_func, (unsigned)num_args,
                     (unsigned long long)a0, (unsigned long long)a1,
                     (unsigned long long)a2);
        }
    }
#endif
    EspbInstance *previous_active_instance = s_active_jit_instance;
    Value *previous_active_vregs = s_active_jit_vregs;
    s_active_jit_instance = instance;
    s_active_jit_vregs = v_regs;
    jit_func(instance, v_regs);
    s_active_jit_instance = previous_active_instance;
    s_active_jit_vregs = previous_active_vregs;
    ESP_LOGD("espb_jit", "JIT function returned");
    
    // Копируем результаты из регистров обратно (R0 содержит возвращаемое значение)
    if (results) {
        *results = v_regs[0];
    }

#if defined(CONFIG_IDF_TARGET_ESP32)
    {
        /* Diagnosis: what the JIT body staged out into Value[] at exit. */
        static __thread uint32_t s_jit_exit_trace_count = 0;
        if (s_jit_exit_trace_count < 512u) {
            ++s_jit_exit_trace_count;
            if (num_args >= 5u) {
                uint16_t dump_regs = actual_regs < 48u ? actual_regs : 48u;
                for (uint16_t base = 0; base < dump_regs; base += 8) {
                    char line[240];
                    int pos = snprintf(line, sizeof(line), "[XTENSA-JIT-EXIT-V] jit=%p v%u:",
                                       (void *)jit_func, (unsigned)base);
                    uint16_t stop = (uint16_t)(base + 8u);
                    if (stop > dump_regs) stop = dump_regs;
                    for (uint16_t k = base; k < stop; ++k) {
                        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " %016llx",
                                        (unsigned long long)V_U64(v_regs[k]));
                    }
                    ESP_LOGI("espb_jit", "%s", line);
                }
            } else {
                uint64_t v0 = 0, v1 = 0, v2 = 0, v8 = 0, v9 = 0, v14 = 0;
                v0 = V_U64(v_regs[0]);
                v1 = V_U64(v_regs[1]);
                v2 = V_U64(v_regs[2]);
                v8 = V_U64(v_regs[8]);
                v9 = V_U64(v_regs[9]);
                v14 = V_U64(v_regs[14]);
                ESP_LOGI("espb_jit", "[XTENSA-JIT-EXIT] jit=%p v0=%016llx v1=%016llx v2=%016llx v8=%016llx v9=%016llx v14=%016llx",
                         (void *)jit_func, (unsigned long long)v0,
                         (unsigned long long)v1, (unsigned long long)v2,
                         (unsigned long long)v8, (unsigned long long)v9,
                         (unsigned long long)v14);
            }
        }
    }
#endif

    return ESPB_OK;
}
#endif
