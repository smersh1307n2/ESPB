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

#if CONFIG_ESPB_JIT_ENABLED
/* Выполнение уже скомпилированной функции. Вызов-свободные SSA-тела обращаются
   к v_regs[0..jit_max_reg_used]: только аргументы входа и запись результата в
   v_regs[0], поэтому им достаточно минимального кадра без обнуления.
   Остальные тела выполняются через execute_jit_code с полным обнулением. */
static EspbResult execute_jit_compiled(EspbInstance *instance, EspbFunctionBody *body, const Value *args, uint8_t num_args, Value *results) {
    void *jit_code = body->jit_code;
    /* jit_code is validated once at install time (IRAM pool allocation);
       the per-call hot path trusts the installed pointer. */

    if (body->jit_compact_call_frame && body->jit_call_zero_mask == 0u) {
        uint16_t frame_regs = (uint16_t)body->jit_max_reg_used + 1u;
        if (frame_regs < num_args) frame_regs = num_args;
        if (frame_regs < 1u) frame_regs = 1u;
        /* Keep the common two-Value leaf frame fixed. Larger compact frames
           retain the direct-call ABI and allocate only their required slots. */
        Value small_v_regs[2] __attribute__((aligned(8)));
        Value *v_regs = small_v_regs;
        if (frame_regs > 2u) {
            uintptr_t raw = (uintptr_t)__builtin_alloca(
                (size_t)frame_regs * sizeof(Value) + 7u);
            v_regs = (Value *)((raw + 7u) & ~(uintptr_t)7u);
        }
        uint8_t copied = (num_args < frame_regs) ? num_args : (uint8_t)frame_regs;
        for (uint8_t i = 0; i < copied; ++i) {
            v_regs[i] = args[i];
        }
        typedef void (*JitFunc)(EspbInstance *instance, Value *v_regs);
        ((JitFunc)jit_code)(instance, v_regs);
        if (results) {
            *results = v_regs[0];
        }
        return ESPB_OK;
    }

    return execute_jit_code(instance, jit_code, args, num_args, results, espb_jit_frame_regs(body));
}

/* Быстрый путь espb_call_function_sync: выполняет уже скомпилированную HOT-функцию
   без создания ExecutionContext. Возвращает false, если функция не скомпилирована JIT
   (вызывающий код обязан отработать по общей схеме). */
bool espb_try_call_jit_compiled(EspbInstance *instance, uint32_t func_idx, const Value *args, Value *results, EspbResult *out_result) {
    if (!out_result || !instance || !instance->module || instance->jit_hot_function_count == 0) {
        return false;
    }
    const uint32_t num_imported_funcs = instance->module->num_imported_funcs;
    if (func_idx < num_imported_funcs ||
        func_idx >= num_imported_funcs + instance->module->num_functions) {
        return false;
    }
    EspbFunctionBody *body = &instance->module->function_bodies[func_idx - num_imported_funcs];
    if (!body->is_jit_compiled || body->jit_code == NULL) {
        return false;
    }
    uint8_t num_args;
    if (body->jit_compact_call_frame) {
        /* Compact frames hold at most 8 Values; jit_num_args is the exact
           count the compiled entry expects. */
        num_args = body->jit_num_args;
    } else {
        num_args = espb_get_declared_num_args_for_local(instance, func_idx - num_imported_funcs);
    }
    *out_result = execute_jit_compiled(instance, body, args, num_args, results);
    return true;
}
#else
bool espb_try_call_jit_compiled(EspbInstance *instance, uint32_t func_idx, const Value *args, Value *results, EspbResult *out_result) {
    (void)instance;
    (void)func_idx;
    (void)args;
    (void)results;
    (void)out_result;
    return false;
}
#endif

#if CONFIG_ESPB_JIT_ENABLED
/* Компиляция вызываемых функций до вызывающего: сгенерированный код может
   использовать прямые register-ABI вызовы только если callee уже скомпилирован
   и имеет internal-ABI вход. Глубина ограничена, циклы разрывает jit_compiling. */
#define ESPB_JIT_PRECOMPILE_MAX_DEPTH 4

static EspbResult espb_jit_compile_install(EspbInstance *instance, uint32_t func_idx, EspbFunctionBody *body, int depth);

static void espb_jit_precompile_callees(EspbInstance *instance, const EspbFunctionBody *body, int depth) {
    if (!instance || !instance->module || !body || !body->code || depth >= ESPB_JIT_PRECOMPILE_MAX_DEPTH) {
        return;
    }
    const EspbModule *module = instance->module;
    for (uint32_t p = 0; p + 2u < body->code_size; ++p) {
        if (body->code[p] != 0x0Au) continue; /* CALL local_func_idx(u16) */
        uint16_t callee_local;
        memcpy(&callee_local, body->code + p + 1, sizeof(callee_local));
        if (callee_local >= module->num_functions) continue;
        EspbFunctionBody *callee = &((EspbModule *)module)->function_bodies[callee_local];
        if (callee->is_jit_compiled || callee->jit_compile_failed || callee->jit_compiling) continue;
        /* A hot caller benefits from native direct calls even when its small
           local callee was not independently marked HOT. Keep recursion bounded
           by ESPB_JIT_PRECOMPILE_MAX_DEPTH and the jit_compiling cycle guard. */
        espb_jit_compile_install(instance, callee_local + module->num_imported_funcs, callee, depth + 1);
    }
}

static EspbResult espb_jit_compile_install(EspbInstance *instance, uint32_t func_idx, EspbFunctionBody *body, int depth) {
    if (body->is_jit_compiled) return ESPB_OK;
    if (body->jit_compile_failed) return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
    if (body->jit_compiling) return ESPB_ERR_INVALID_STATE; /* call cycle: the outer compile handles it */

    body->jit_compiling = 1;
    if (depth < ESPB_JIT_PRECOMPILE_MAX_DEPTH) {
        espb_jit_precompile_callees(instance, body, depth);
    }

    void *jit_code = NULL;
    size_t jit_size = 0;
    EspbResult jit_res = espb_jit_compile_function(instance, func_idx, body, &jit_code, &jit_size);
    body->jit_compiling = 0;
    if (jit_res != ESPB_OK) {
        return jit_res;
    }

    total_jit_size += jit_size;
    printf("[JIT] Compiled function %u, code size: %zu bytes. Total JIT size: %zu bytes\n",
           (unsigned)func_idx, jit_size, total_jit_size);
    body->jit_code = jit_code;
    body->jit_code_size = jit_size;
    body->is_jit_compiled = true;

    if (instance->jit_cache) {
        espb_jit_cache_insert(instance->jit_cache, func_idx, jit_code, jit_size);
    }
    return ESPB_OK;
}

#endif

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
        return execute_jit_compiled(instance, body, args, num_args, results);
    }
    
    // Функция НЕ скомпилирована
    // Компилируем ТОЛЬКО если установлен флаг ESPB_FUNC_FLAG_HOT
    if (!is_hot_function) {
        // Функция НЕ помечена как HOT - выполняем через интерпретатор (по умолчанию)
        return espb_call_function(instance, exec_ctx, func_idx, args, results);
    }

    // Функция помечена как HOT - пытаемся JIT-компиляцию (если SSA её ранее не отклонил)
    if (!body->jit_compile_failed) {
        EspbResult jit_res = espb_jit_compile_install(instance, func_idx, body, 0);

        if (jit_res == ESPB_OK) {
            // Выполняем через JIT
            uint8_t num_args = espb_get_declared_num_args_for_local(instance, local_func_idx);
            return execute_jit_compiled(instance, body, args, num_args, results);
        }
    }
    // JIT недоступен (SSA отклонил или не HOT) - выполняем в интерпретаторе
    return espb_call_function(instance, exec_ctx, func_idx, args, results);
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
        return execute_jit_compiled(instance, body, args, num_args, results);
    }

    // Пытаемся скомпилировать (если SSA ранее не отклонил). Если не вышло — возвращаем ошибку (без interpreter fallback).
    if (body->jit_compile_failed) {
        return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
    }
    EspbResult jit_res = espb_jit_compile_install(instance, func_idx, body, 0);
    if (jit_res != ESPB_OK) {
        return jit_res;
    }

    uint8_t num_args = espb_get_declared_num_args_for_local(instance, local_func_idx);
    return execute_jit_compiled(instance, body, args, num_args, results);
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
    
    jit_func(instance, v_regs);
    ESP_LOGD("espb_jit", "JIT function returned");
    
    // Копируем результаты из регистров обратно (R0 содержит возвращаемое значение)
    if (results) {
        *results = v_regs[0];
    }
    
    return ESPB_OK;
}
#endif
