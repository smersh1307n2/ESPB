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
#include "sdkconfig.h"
#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
#include "espb_aot.h"
#endif
#include "espb_interpreter_common_types.h"
#include "espb_jit_analysis.h"
#include "espb_jit_opcode_info.h"
#include "espb_jit_ir.h"
#include "../espb_jit_ssa_alloc.h"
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

// Convert F64 to I32 (truncate toward zero, like C cast)
__attribute__((noinline))
static int32_t jit_helper_cvt_f64_i32(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int32_t)a;
}

// Convert I64 to F32 (return raw f32 bits, avoids hard-float ABI)

// Convert I64 to F64 (return raw f64 bits)

// Convert U64 to F64

// Divide two F64 values

// Add two F64 values

// Subtract two F64 values

// Multiply two F64 values

// --- F32 helpers (operate on raw IEEE-754 bits) ---
// We avoid relying on hard-float ABI: JIT passes/returns u32 in integer regs.









// F32 -> F64 promotion (operate on raw bits)

// F64 -> F32 rounding (demotion)

// Convert U32 to F32

// Convert U64 to F32

// Convert U64 to F64

// Convert U32 to F64

// Convert I32 to F32

// Convert I32 to F64

// Convert F32 to U32 (truncate toward zero)

// Convert F32 to U64 (truncate toward zero)

// Convert F32 to I32 (truncate toward zero)

// Convert F32 to I64 (truncate toward zero)

// Convert F64 to U32 (truncate toward zero)

// Convert F64 to U64 (truncate toward zero)

// Convert F64 to I64 (truncate toward zero)

// Convert F64 to I32 (already exists above but renamed for consistency)
// (jit_helper_cvt_f64_i32 already defined above)

// --- F64 helpers (operate on raw IEEE-754 bits) ---




// Integer unary helpers (defined semantics, no UB on INT32_MIN)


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

// --- I64 bitwise/shift helpers (v1.7 opcodes 0x38..0x3E) ---







// External compiler-rt/libgcc function for uint64_t to double conversion
// This function is provided by the compiler's runtime library
extern double __floatundidf(uint64_t val);

// ===== Memory management helpers =====


// ===== I64 comparison helpers =====








// ===== F32 comparison helpers (operate on raw bits) =====






// ===== F64 comparison helpers (operate on raw bits) =====






// Wrapper functions for 32-bit atomic operations
// ESP32-C3 (RV32IMAC) does NOT support AMO instructions, only LR/SC
// So we use GCC __atomic_* built-ins which compile to LR/SC sequences









// Wrapper functions for 64-bit atomic operations









// Helper for 64-bit signed division (called from JIT code)

// Helper for 64-bit unsigned division

// Helper for 64-bit signed remainder

// Helper for 64-bit unsigned remainder

// Helper for TABLE.SIZE operation

// Helper for TABLE.GET operation

// Helper for TABLE.INIT operation (как в интерпретаторе)

// Helper for TABLE.COPY operation

// Helper for TABLE.GROW operation

// Helper for TABLE.FILL operation

// Helper for TABLE.SET operation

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
#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
    bool error;
#endif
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









/* Choose destination physical register (x5 or x6) for writing rd while keeping
 * dirty source operands alive when possible (3-address RISC-V encoding). */




// ===== Block-entry scanner for RISC-V peephole & vcache safety =====


// Helper функция для вызова ESPB функций из JIT кода
// Сигнатура: void jit_call_espb_function(EspbInstance* instance, uint32_t local_func_idx, Value* v_regs)
// Примечание: local_func_idx - это локальный индекс (без учета импортов), как в инструкции CALL
void jit_call_espb_function(EspbInstance* instance, uint32_t local_func_idx, Value* v_regs) {
    if (!instance || !v_regs) {
        return;
    }
    
#if CONFIG_ESPB_INTERPRETER_ENABLED
    // Combined mode needs a context only for interpreter calls/fallback.
    static __thread ExecutionContext* temp_exec_ctx = NULL;
#endif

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
    
#if CONFIG_ESPB_INTERPRETER_ENABLED
    // Combined mode: only HOT callees are JIT candidates.
    const bool is_hot = (callee_body->header.flags & ESPB_FUNC_FLAG_HOT) != 0;
    if (!is_hot) {
        Value args[8];
        for (uint8_t i = 0; i < num_args; i++) args[i] = v_regs[i];
        Value result;
        memset(&result, 0, sizeof(result));
        if (!temp_exec_ctx) {
            temp_exec_ctx = init_execution_context();
            if (!temp_exec_ctx) {
                printf("[jit] ERROR: Failed to create ExecutionContext\\n");
                return;
            }
        }
        (void)espb_execute_function(instance, temp_exec_ctx, global_func_idx, args, &result);
        if (sig->num_returns > 0) v_regs[0] = result;
        return;
    }
#endif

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

    Value args[8];
    for (uint8_t i = 0; i < num_args; i++) args[i] = v_regs[i];
    Value result;
    memset(&result, 0, sizeof(result));
#if CONFIG_ESPB_INTERPRETER_ENABLED
    if (!temp_exec_ctx) {
        temp_exec_ctx = init_execution_context();
        if (!temp_exec_ctx) {
            printf("[jit] ERROR: Failed to create ExecutionContext\\n");
            return;
        }
    }
    EspbResult call_res = espb_execute_function(instance, temp_exec_ctx, global_func_idx, args, &result);
    if (call_res != ESPB_OK) {
        printf("[jit] Combined-mode call failed for func_idx=%u (error %d)\\n", global_func_idx, call_res);
        return;
    }
#else
    // JIT-only: no interpreter context and absolutely no interpreter fallback.
    EspbResult call_res = espb_execute_function_jit_only(instance, NULL, global_func_idx, args, &result);
    if (call_res != ESPB_OK) {
        printf("[jit] JIT-only call failed for func_idx=%u (error %d)\\n", global_func_idx, call_res);
        return;
    }
#endif
    if (sig->num_returns > 0) v_regs[0] = result;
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

// c.bnez rs1', offset - Branch if rs1' != 0 (rs1' is x8-x15)
// Format: [15:13]=111 [12:10]=offset[8|4:3] [9:7]=rs1' [6:2]=offset[7:6|2:1|5] [1:0]=01

// c.j offset - Unconditional jump (no link)
// Format: [15:13]=101 [12:2]=offset[11|4|9:8|10|6|7|3:1|5] [1:0]=01
// Offset range: -2048..+2046 (12-bit signed, scaled by 2)

// Helper: Check if offset fits c.beqz/c.bnez range (-256..+254)

// Helper: Check if offset fits c.j range (-2048..+2046)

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
    // Use compressed c.mv when: imm == 0, rd != 0, rs1 != 0, rd != rs1 (register move)
    if (imm == 0 && rd != 0 && rs1 != 0 && rd != rs1) {
        emit_c_mv(ctx, rd, rs1);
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

/*
 * Atomic opcode helpers (0xD7..0xF6). ESP32-C3 (RV32IMC) has no A-extension,
 * so every RMW runs through GCC __atomic builtins. The ABI is kept strictly
 * 32-bit: each argument is one word, 64-bit values are split lo/hi, and
 * 64-bit results return in a0:a1.
 */
static inline uint64_t jit_atomic_u64_from(uint32_t lo, uint32_t hi) {
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

__attribute__((noinline)) static uint32_t jit_atomic_rmw_add_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_add((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint32_t jit_atomic_rmw_sub_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_sub((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint32_t jit_atomic_rmw_and_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_and((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint32_t jit_atomic_rmw_or_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_or((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint32_t jit_atomic_rmw_xor_4(volatile void* ptr, uint32_t val) {
    return __atomic_fetch_xor((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint32_t jit_atomic_rmw_xchg_4(volatile void* ptr, uint32_t val) {
    return __atomic_exchange_n((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint32_t jit_atomic_load_4(volatile void* ptr) {
    return __atomic_load_n((volatile uint32_t*)ptr, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static void jit_atomic_store_4(volatile void* ptr, uint32_t val) {
    __atomic_store_n((volatile uint32_t*)ptr, val, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint32_t jit_atomic_cmpxchg_4(volatile void* ptr, uint32_t expected, uint32_t desired) {
    uint32_t old = expected;
    __atomic_compare_exchange_n((volatile uint32_t*)ptr, &old, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}

__attribute__((noinline)) static uint64_t jit_atomic_rmw_add_8(volatile void* ptr, uint32_t val_lo, uint32_t val_hi) {
    return __atomic_fetch_add((volatile uint64_t*)ptr, jit_atomic_u64_from(val_lo, val_hi), __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint64_t jit_atomic_rmw_sub_8(volatile void* ptr, uint32_t val_lo, uint32_t val_hi) {
    return __atomic_fetch_sub((volatile uint64_t*)ptr, jit_atomic_u64_from(val_lo, val_hi), __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint64_t jit_atomic_rmw_and_8(volatile void* ptr, uint32_t val_lo, uint32_t val_hi) {
    return __atomic_fetch_and((volatile uint64_t*)ptr, jit_atomic_u64_from(val_lo, val_hi), __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint64_t jit_atomic_rmw_or_8(volatile void* ptr, uint32_t val_lo, uint32_t val_hi) {
    return __atomic_fetch_or((volatile uint64_t*)ptr, jit_atomic_u64_from(val_lo, val_hi), __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint64_t jit_atomic_rmw_xor_8(volatile void* ptr, uint32_t val_lo, uint32_t val_hi) {
    return __atomic_fetch_xor((volatile uint64_t*)ptr, jit_atomic_u64_from(val_lo, val_hi), __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint64_t jit_atomic_rmw_xchg_8(volatile void* ptr, uint32_t val_lo, uint32_t val_hi) {
    return __atomic_exchange_n((volatile uint64_t*)ptr, jit_atomic_u64_from(val_lo, val_hi), __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint64_t jit_atomic_load_8(volatile void* ptr) {
    return __atomic_load_n((volatile uint64_t*)ptr, __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static void jit_atomic_store_8(volatile void* ptr, uint32_t val_lo, uint32_t val_hi) {
    __atomic_store_n((volatile uint64_t*)ptr, jit_atomic_u64_from(val_lo, val_hi), __ATOMIC_SEQ_CST);
}
__attribute__((noinline)) static uint64_t jit_atomic_cmpxchg_8(volatile void* ptr, uint32_t exp_lo, uint32_t exp_hi,
                                                               uint32_t des_lo, uint32_t des_hi) {
    uint64_t old = jit_atomic_u64_from(exp_lo, exp_hi);
    __atomic_compare_exchange_n((volatile uint64_t*)ptr, &old, jit_atomic_u64_from(des_lo, des_hi),
                                false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}

/*
 * Soft-float and table helpers shared by the SSA lowering. Float values
 * travel as raw IEEE-754 bit patterns in integer argument registers so the
 * generated code never depends on a hard-float ABI; 64-bit values use the
 * standard ILP32 pair convention (low word in the first register).
 */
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

static inline double jit_helper_add_f64(double a, double b) {
    return a + b;
}

static inline double jit_helper_sub_f64(double a, double b) {
    return a - b;
}

static inline double jit_helper_mul_f64(double a, double b) {
    return a * b;
}

static inline double jit_helper_div_f64(double a, double b) {
    return a / b;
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

/* Conversions absent from the SSA emitter, kept bit-exact with the
   interpreter: 0xAF/0xB0/0xB1 read their source through V_I32/V_I64, so the
   integer-to-float direction is always sign-extending there. */
__attribute__((noinline))
static uint64_t jit_helper_cvt_f32_u64(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    return (uint64_t)a;
}

__attribute__((noinline))
static int64_t jit_helper_cvt_f32_i64(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int64_t)a;
}

__attribute__((noinline))
static uint32_t jit_helper_cvt_f64_u32(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (uint32_t)a;
}

__attribute__((noinline))
static uint64_t jit_helper_cvt_f64_u64(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (uint64_t)a;
}

__attribute__((noinline))
static int64_t jit_helper_cvt_f64_i64(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int64_t)a;
}

__attribute__((noinline))
static uint64_t jit_helper_cvt_u32_f64_bits(uint32_t val) {
    double d = (double)(int32_t)val;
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
static uint32_t jit_helper_cvt_u64_f32_bits(uint64_t val) {
    float f = (float)(int64_t)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

__attribute__((noinline))
static uint32_t jit_helper_cvt_i64_f32_bits(uint64_t val) {
    float f = (float)(int64_t)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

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
    if (size == 0) {
        return ESPB_OK;
    }
    if (!instance->memory_data) {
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

    EspbDataSegment *segment = (EspbDataSegment *)&module->data_segments[data_seg_idx];
    segment->data_size = 0;

    return ESPB_OK;
}

__attribute__((noinline))
static uint32_t jit_helper_fpround_f64_to_f32_bits(uint64_t a_bits) {
    double a;
    memcpy(&a, &a_bits, sizeof(a));
    float f = (float)a;
    uint32_t f_bits;
    memcpy(&f_bits, &f, sizeof(f));
    return f_bits;
}

__attribute__((noinline))
static uint64_t jit_helper_fpromote_f32_to_f64_bits(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    double d = (double)a;
    uint64_t d_bits;
    memcpy(&d_bits, &d, sizeof(d));
    return d_bits;
}

__attribute__((noinline))
static uint32_t jit_helper_cvt_f32_u32(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    return (uint32_t)a;
}

__attribute__((noinline))
static int32_t jit_helper_cvt_f32_i32(uint32_t a_bits) {
    float a;
    memcpy(&a, &a_bits, sizeof(a));
    return (int32_t)a;
}

__attribute__((noinline))
static uint32_t jit_helper_cvt_u32_f32_bits(uint32_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

__attribute__((noinline))
static uint32_t jit_helper_cvt_i32_f32_bits(int32_t val) {
    float f = (float)val;
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

__attribute__((noinline))
static uint64_t jit_helper_cvt_i64_f64_bits(uint32_t lo, uint32_t hi) {
    const int64_t val = (int64_t)(((uint64_t)hi << 32) | (uint64_t)lo);
    double d = (double)val;
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

static uint32_t jit_helper_table_size(EspbInstance* instance) {
    if (!instance) return 0;
    return instance->table_size;
}

static uint32_t jit_helper_table_get(EspbInstance* instance, uint32_t table_idx, uint32_t index) {
    (void)table_idx; // Используется единая таблица
    if (!instance || !instance->table_data || index >= instance->table_size) return 0;
    return (uint32_t)(uintptr_t)instance->table_data[index];
}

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

static void emit_call_helper(JitContext* ctx, uintptr_t func_addr) {
#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
    if (espb_aot_codegen_is_active()) {
        const int32_t slot = espb_aot_got_lookup_slot(func_addr);
        if (slot < 0) {
            ctx->error = true;
            return;
        }
        const uint32_t got_slot_addr = (uint32_t)(ESPB_AOT_GOT_BASE + ((uint32_t)slot * 4u));
        const uint32_t hi20 = (uint32_t)(((uint64_t)got_slot_addr + 0x800u) >> 12);
        const uint32_t lo12 = (uint32_t)(got_slot_addr & 0xFFFu);
        emit_instr(ctx, (hi20 << 12) | (5u << 7) | 0x37u);                            /* lui t0, hi20 */
        emit_instr(ctx, (lo12 << 20) | (5u << 15) | (0x2u << 12) | (5u << 7) | 0x03u); /* lw t0, lo12(t0) */
        emit_jalr_phys(ctx, 1u, 5u, 0);                                               /* jalr ra, 0(t0) */
        return;
    }
#endif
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

    /* Absolute call only (lui+addi+jalr, 3 instructions).
     *
     * The PC-relative auipc+jalr fast path is unsafe on targets where the
     * exec buffer may be reallocated after emission: espb_jit_compile_function()
     * trims every buffer with heap_caps_realloc() and realloc may MOVE the
     * block. Every encoded auipc/jalr pair then targets func_addr + delta and
     * jumps into unrelated code. ESP32-C3 QEMU run #50729779095: each reboot
     * faulted with Instruction access fault at MEPC 0x41ff44e2 (a flash helper
     * address plus the move delta), and the paired benchmark's corrupted call
     * landed exactly on espb_call_function's entry, which dereferenced the
     * JIT-calling-convention registers (Load access fault, MTVAL=0x716).
     * Absolute lui-based sequences stay valid wherever the buffer lands. */
    uint32_t hi20 = (uint32_t)(((uint64_t)func_addr + 0x800) >> 12);
    uint32_t lo12 = (uint32_t)(func_addr & 0xFFF);
    emit_instr(ctx, (hi20 << 12) | (5 << 7) | 0x37); // lui t0
    emit_instr(ctx, (lo12 << 20) | (5 << 15) | (0x0 << 12) | (5 << 7) | 0x13); // addi t0,t0,lo12
    emit_jalr_phys(ctx, 1, 5, 0);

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

// AMOADD.W: Atomic Memory Operation - Add Word

// AMOSUB.W: Atomic Memory Operation - Sub Word

// AMOAND.W: Atomic Memory Operation - And Word

// AMOOR.W: Atomic Memory Operation - Or Word

// AMOXOR.W: Atomic Memory Operation - Xor Word

// AMOSWAP.W: Atomic Memory Operation - Swap Word (Exchange)

// LR.W: Load Reserved Word

// SC.W: Store Conditional Word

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
#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
    ctx->error = false;
#endif
}




/* removed: helper stub table experiment (kept auipc+jalr path) */
#if 0
#endif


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

#define ESPB_SSA_MAX_INSNS RISCV_SSA_MAX_INSNS
#define ESPB_SSA_MAX_BLOCKS RISCV_SSA_MAX_BLOCKS
#define ESPB_SSA_MAX_REGS RISCV_SSA_MAX_REGS
#define ESPB_SSA_MAX_VALUES RISCV_SSA_MAX_VALUES
#define ESPB_SSA_MAX_PHIS RISCV_SSA_MAX_PHIS
#define ESPB_SSA_MAX_PHI_INPUTS RISCV_SSA_MAX_PHI_INPUTS
#define ESPB_SSA_MAX_FRONTIER RISCV_SSA_MAX_FRONTIER
#define ESPB_SSA_REJECT do { RISCV_SSA_REJECT(); } while (0)
#define ESPB_SSA_LOGD RISCV_JIT_LOGD
#define ESPB_SSA_MAY_CALL_FN riscv_ssa_opcode_may_call
#define ESPB_SSA_ALLOCATE_FN espb_riscv_ssa_allocate_native_cfg
/* out_values is a separately allocated pointer, not an inline array. */
#define ESPB_JIT_SSA_OUT_VALUE_CAPACITY(sc) (RISCV_SSA_MAX_BLOCKS * RISCV_SSA_MAX_REGS)
#include "../espb_jit_ssa_pipeline.h"
/*
 * General SSA-based native RV32IMC compiler pass.
 * Decodes bytecode into CFG basic blocks, constructs pruned SSA, computes
 * liveness-extended sub-slot live intervals across loops and branches,
 * allocates directly to RV32C-friendly physical registers (plus callee-saved
 * registers and stack spill slots when pressure requires), resolves PHI edge
 * parallel copies (including critical-edge splitting for BR_IF), fuses
 * single-use CMP + BR_IF, and emits compact RV32IMC code.
 */
/* RISCV_SSA_MAX_VALUES caps the aggregate scratch below the QEMU ESP32-C3
 * 8-bit heap's largest contiguous block (81920 B): at 512 values the scratch
 * is 82856 B and every precompile past the first modules failed to allocate
 * it (error -57 storm). Observed SSA value counts stay far below 448
 * (max seen: 137 in the 13_all_tests corpus). */
enum {
    RISCV_SSA_MAX_INSNS = 288,
    RISCV_SSA_MAX_BLOCKS = 64,
    RISCV_SSA_MAX_REGS = 64,
    RISCV_SSA_MAX_VALUES = 448,
    RISCV_SSA_MAX_PHIS = 256,
    RISCV_SSA_MAX_PHI_INPUTS = 512,
    RISCV_SSA_MAX_FRONTIER = 256,
    RISCV_SSA_MAX_PATCHES = 512,
    RISCV_SSA_MAX_MOVES = 64
};

/* RV32 native pool: RV32C prime registers first, then a6-a7 & t3-t5
   caller-saved, then callee-saved s3-s10. a0-a1 stay reserved for the ABI
   return and t0-t2/t6 for scratch / v_regs base. */
static inline bool espb_riscv_ssa_allocate_native_cfg(
    const EspbJitIR *ir,
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    static const uint8_t pool[21] = {
        12, 13, 14, 15, 16, 17, 28, 29, 30,
        19, 20, 21, 22, 23, 24, 25, 26,
        8, 9, 18, 27
    };
    const uint32_t noncall_callee_saved =
        (UINT32_C(1) << 19) | (UINT32_C(1) << 20) |
        (UINT32_C(1) << 21) | (UINT32_C(1) << 22) |
        (UINT32_C(1) << 23) | (UINT32_C(1) << 24) |
        (UINT32_C(1) << 25) | (UINT32_C(1) << 26);
    const uint32_t callee_saved = noncall_callee_saved |
        (UINT32_C(1) << 8) | (UINT32_C(1) << 9) |
        (UINT32_C(1) << 18) | (UINT32_C(1) << 27);
    return espb_jit_ssa_allocate_values_hinted_policy(
        ir, intervals, value_count, crosses_call, pool, 21u,
        callee_saved, noncall_callee_saved, 0u,
        order, order_capacity, active, active_capacity,
        physical_lo, physical_hi, physical_capacity, spill_slots,
        spill_capacity, out_spill_count, out_used_callee_saved);
}

typedef struct {
    uint32_t patch_off;
    uint16_t target_block; /* UINT16_MAX = shared epilogue */
    uint8_t is_cond;
    uint8_t funct3;
    uint8_t rs1;
    uint8_t rs2;
} RiscvSsaPatch;

typedef struct {
    EspbJitIRBuildWorkspace ws;
    EspbJitAnalysisInsn *insns;
    EspbJitIRBlock blocks[RISCV_SSA_MAX_BLOCKS];
    uint8_t reachable_insns[RISCV_SSA_MAX_INSNS / 8u],
            leaders[RISCV_SSA_MAX_INSNS / 8u],
            initialized[RISCV_SSA_MAX_INSNS / 8u];
    uint8_t phi_queued[RISCV_SSA_MAX_BLOCKS], processed[RISCV_SSA_MAX_BLOCKS];
    uint16_t queue[RISCV_SSA_MAX_INSNS], insn_to_block[RISCV_SSA_MAX_INSNS];
    uint16_t idom[RISCV_SSA_MAX_BLOCKS];
    uint8_t cfg_visited[RISCV_SSA_MAX_BLOCKS], cfg_stack_edge[RISCV_SSA_MAX_BLOCKS];
    uint16_t cfg_stack[RISCV_SSA_MAX_BLOCKS], cfg_postorder[RISCV_SSA_MAX_BLOCKS];
    uint16_t rpo_index[RISCV_SSA_MAX_BLOCKS];
    EspbJitRegMask def_mask[RISCV_SSA_MAX_BLOCKS], phi_mask[RISCV_SSA_MAX_BLOCKS];
    uint16_t phi_worklist[RISCV_SSA_MAX_BLOCKS];
    uint16_t phi_regs[RISCV_SSA_MAX_PHIS];
    uint16_t current[RISCV_SSA_MAX_REGS];
    uint16_t *out_values;
    uint32_t frontier_offsets[RISCV_SSA_MAX_BLOCKS + 1u];
    uint32_t frontier_cursor[RISCV_SSA_MAX_BLOCKS];
    uint16_t frontier_blocks[RISCV_SSA_MAX_FRONTIER];
    uint16_t frontier_marks[RISCV_SSA_MAX_BLOCKS];
    EspbJitRegMask use_masks[RISCV_SSA_MAX_BLOCKS], live_in_masks[RISCV_SSA_MAX_BLOCKS];
    EspbJitIRInsn *ir_insns;
    EspbJitIRInsnSemantics *semantics;
    EspbJitIRPhi *phis;
    EspbJitIRPhiInput *phi_inputs;
    EspbJitIRValue *values;
    uint8_t register_types[RISCV_SSA_MAX_REGS], register_widths[RISCV_SSA_MAX_REGS];
    uint32_t block_positions[RISCV_SSA_MAX_BLOCKS];
    EspbJitIRLiveInterval *intervals;
    uint16_t order[RISCV_SSA_MAX_VALUES], active[RISCV_SSA_MAX_VALUES];
    uint16_t spill_slots[RISCV_SSA_MAX_VALUES];
    uint8_t physical_lo[RISCV_SSA_MAX_VALUES], physical_hi[RISCV_SSA_MAX_VALUES];
    uint8_t crosses_call[RISCV_SSA_MAX_VALUES];
    /* ADDR_OF: value is canonical in v_regs[reg-1]; reads reload from there. */
    uint8_t vregs_resident[RISCV_SSA_MAX_VALUES];
    int16_t vregs_base_off;
    uint16_t use_counts[RISCV_SSA_MAX_VALUES];
    /* LDC.I32 const tracking: 0=unknown, 1=const 0, 2=const -1. */
    uint8_t const_kind[RISCV_SSA_MAX_VALUES];
    /* Values whose only uses are x0-substitutable fused branches: the defining
       LDC is skipped and every read must use x0 (1=zero, 2=minus one). */
    uint8_t value_force_x0[RISCV_SSA_MAX_VALUES];
    uint8_t insn_fused_cmp[RISCV_SSA_MAX_INSNS];
    uint8_t insn_skip_ldc[RISCV_SSA_MAX_INSNS];
    uint64_t *in_mask;
    uint32_t block_native_off[RISCV_SSA_MAX_BLOCKS];
    RiscvSsaPatch *patches;
    uint16_t patch_count;
    uint8_t has_call;
    uint16_t direct_call_sites;
} RiscvSsaCompileScratch;

static void riscv_ssa_scratch_free(RiscvSsaCompileScratch *sc)
{
    if (!sc) return;
    heap_caps_free(sc->insns);
    heap_caps_free(sc->out_values);
    heap_caps_free(sc->patches);
    heap_caps_free(sc->ir_insns);
    heap_caps_free(sc->semantics);
    heap_caps_free(sc->phis);
    heap_caps_free(sc->phi_inputs);
    heap_caps_free(sc->values);
    heap_caps_free(sc->intervals);
    heap_caps_free(sc->in_mask);
    heap_caps_free(sc);
}

/* Keep the large variable-count work arrays in independent heap blocks.
 * This mirrors the Xtensa workspace layout: no single allocation needs to
 * contain the CFG/SSA scratch plus instruction, edge-state and patch arrays.
 * Retain the blocks across precompile calls to avoid heap churn. */
static RiscvSsaCompileScratch *riscv_ssa_scratch_cache = NULL;

static RiscvSsaCompileScratch *riscv_ssa_scratch_acquire(uint32_t func_idx)
{
    RiscvSsaCompileScratch *sc = riscv_ssa_scratch_cache;
    if (sc) {
        EspbJitAnalysisInsn *insns = sc->insns;
        uint16_t *out_values = sc->out_values;
        RiscvSsaPatch *patches = sc->patches;
        EspbJitIRInsn *ir_insns = sc->ir_insns;
        EspbJitIRInsnSemantics *semantics = sc->semantics;
        EspbJitIRPhi *phis = sc->phis;
        EspbJitIRPhiInput *phi_inputs = sc->phi_inputs;
        EspbJitIRValue *values = sc->values;
        EspbJitIRLiveInterval *intervals = sc->intervals;
        uint64_t *in_mask = sc->in_mask;
        memset(sc, 0, sizeof(*sc));
        sc->insns = insns;
        sc->out_values = out_values;
        sc->patches = patches;
        sc->ir_insns = ir_insns;
        sc->semantics = semantics;
        sc->phis = phis;
        sc->phi_inputs = phi_inputs;
        sc->values = values;
        sc->intervals = intervals;
        sc->in_mask = in_mask;
    } else {
        sc = (RiscvSsaCompileScratch *)heap_caps_calloc(1u, sizeof(*sc), MALLOC_CAP_8BIT);
        if (!sc) goto alloc_fail;
        sc->insns = (EspbJitAnalysisInsn *)heap_caps_calloc(
            RISCV_SSA_MAX_INSNS, sizeof(*sc->insns), MALLOC_CAP_8BIT);
        sc->out_values = (uint16_t *)heap_caps_calloc(
            RISCV_SSA_MAX_BLOCKS * RISCV_SSA_MAX_REGS,
            sizeof(*sc->out_values), MALLOC_CAP_8BIT);
        sc->patches = (RiscvSsaPatch *)heap_caps_calloc(
            RISCV_SSA_MAX_PATCHES, sizeof(*sc->patches), MALLOC_CAP_8BIT);
        sc->ir_insns = (EspbJitIRInsn *)heap_caps_calloc(
            RISCV_SSA_MAX_INSNS, sizeof(*sc->ir_insns), MALLOC_CAP_8BIT);
        sc->semantics = (EspbJitIRInsnSemantics *)heap_caps_calloc(
            RISCV_SSA_MAX_INSNS, sizeof(*sc->semantics), MALLOC_CAP_8BIT);
        sc->phis = (EspbJitIRPhi *)heap_caps_calloc(
            RISCV_SSA_MAX_PHIS, sizeof(*sc->phis), MALLOC_CAP_8BIT);
        sc->phi_inputs = (EspbJitIRPhiInput *)heap_caps_calloc(
            RISCV_SSA_MAX_PHI_INPUTS, sizeof(*sc->phi_inputs), MALLOC_CAP_8BIT);
        sc->values = (EspbJitIRValue *)heap_caps_calloc(
            RISCV_SSA_MAX_VALUES, sizeof(*sc->values), MALLOC_CAP_8BIT);
        sc->intervals = (EspbJitIRLiveInterval *)heap_caps_calloc(
            RISCV_SSA_MAX_VALUES, sizeof(*sc->intervals), MALLOC_CAP_8BIT);
        sc->in_mask = (uint64_t *)heap_caps_calloc(
            RISCV_SSA_MAX_INSNS, sizeof(*sc->in_mask), MALLOC_CAP_8BIT);
    }

    if (!sc || !sc->insns || !sc->out_values || !sc->patches ||
        !sc->ir_insns || !sc->semantics || !sc->phis || !sc->phi_inputs ||
        !sc->values || !sc->intervals || !sc->in_mask) {
        printf("[SSA-SCRATCH-FAIL] func=%u base=%u insns=%u out=%u patches=%u ir=%u sem=%u phi=%u phi_in=%u values=%u intervals=%u masks=%u free8=%u largest8=%u\n",
               (unsigned)func_idx, (unsigned)(sc ? sizeof(*sc) : 0u),
               (unsigned)(RISCV_SSA_MAX_INSNS * sizeof(EspbJitAnalysisInsn)),
               (unsigned)(RISCV_SSA_MAX_BLOCKS * RISCV_SSA_MAX_REGS * sizeof(uint16_t)),
               (unsigned)(RISCV_SSA_MAX_PATCHES * sizeof(RiscvSsaPatch)),
               (unsigned)(RISCV_SSA_MAX_INSNS * sizeof(EspbJitIRInsn)),
               (unsigned)(RISCV_SSA_MAX_INSNS * sizeof(EspbJitIRInsnSemantics)),
               (unsigned)(RISCV_SSA_MAX_PHIS * sizeof(EspbJitIRPhi)),
               (unsigned)(RISCV_SSA_MAX_PHI_INPUTS * sizeof(EspbJitIRPhiInput)),
               (unsigned)(RISCV_SSA_MAX_VALUES * sizeof(EspbJitIRValue)),
               (unsigned)(RISCV_SSA_MAX_VALUES * sizeof(EspbJitIRLiveInterval)),
               (unsigned)(RISCV_SSA_MAX_INSNS * sizeof(uint64_t)),
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        riscv_ssa_scratch_free(sc);
        return NULL;
    }

    /* Reused workspaces are reset without reallocating their backing arrays. */
    memset(sc->insns, 0, RISCV_SSA_MAX_INSNS * sizeof(*sc->insns));
    memset(sc->out_values, 0, RISCV_SSA_MAX_BLOCKS * RISCV_SSA_MAX_REGS * sizeof(*sc->out_values));
    memset(sc->patches, 0, RISCV_SSA_MAX_PATCHES * sizeof(*sc->patches));
    memset(sc->ir_insns, 0, RISCV_SSA_MAX_INSNS * sizeof(*sc->ir_insns));
    memset(sc->semantics, 0, RISCV_SSA_MAX_INSNS * sizeof(*sc->semantics));
    memset(sc->phis, 0, RISCV_SSA_MAX_PHIS * sizeof(*sc->phis));
    memset(sc->phi_inputs, 0, RISCV_SSA_MAX_PHI_INPUTS * sizeof(*sc->phi_inputs));
    memset(sc->values, 0, RISCV_SSA_MAX_VALUES * sizeof(*sc->values));
    memset(sc->intervals, 0, RISCV_SSA_MAX_VALUES * sizeof(*sc->intervals));
    memset(sc->in_mask, 0, RISCV_SSA_MAX_INSNS * sizeof(*sc->in_mask));
    riscv_ssa_scratch_cache = sc;
    return sc;

alloc_fail:
    printf("[SSA-SCRATCH-FAIL] func=%u base=0 free8=%u largest8=%u\n",
           (unsigned)func_idx,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return NULL;
}
void espb_jit_ssa_scratch_release(void)
{
    RiscvSsaCompileScratch *sc = riscv_ssa_scratch_cache;
    if (!sc) return;
    riscv_ssa_scratch_cache = NULL;
    riscv_ssa_scratch_free(sc);
}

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
    if (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) {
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
    uint16_t live = 0u;
    for (uint16_t i = 0; i < move_count; ++i) {
        if (!ssa_loc_eq(moves[i].dst, moves[i].src)) moves[live++] = moves[i];
    }
    move_count = live;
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

/* v_regs base for ADDR_OF-aliased slots: x31 holds a1 on entry, but every
   helper/call clobbers it, so framed bodies reload it from the frame. */
static void ssa_vregs_base(JitContext *ctx, const RiscvSsaCompileScratch *sc) {
    if (sc->has_call) emit_lw_phys(ctx, 31, sc->vregs_base_off, 2);
}

static uint8_t ssa_read_lo(JitContext *ctx, const RiscvSsaCompileScratch *sc,
                           uint16_t v, uint8_t scratch_reg) {
    const uint8_t resident = sc->vregs_resident[v];
    if (resident != 0u) {
        ssa_vregs_base(ctx, sc);
        emit_lw_phys(ctx, scratch_reg, (int16_t)((resident - 1u) * 8u), 31);
        return scratch_reg;
    }
    if (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) return sc->physical_lo[v];
    emit_lw_phys(ctx, scratch_reg, (int16_t)(sc->spill_slots[v] * 8u), 2);
    return scratch_reg;
}

static uint8_t ssa_read_hi(JitContext *ctx, const RiscvSsaCompileScratch *sc,
                           uint16_t v, uint8_t scratch_reg) {
    const uint8_t resident = sc->vregs_resident[v];
    if (resident != 0u) {
        ssa_vregs_base(ctx, sc);
        emit_lw_phys(ctx, scratch_reg, (int16_t)((resident - 1u) * 8u + 4u), 31);
        return scratch_reg;
    }
    if (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) return sc->physical_hi[v];
    emit_lw_phys(ctx, scratch_reg, (int16_t)(sc->spill_slots[v] * 8u + 4u), 2);
    return scratch_reg;
}

static uint8_t ssa_dest_lo(const RiscvSsaCompileScratch *sc, uint16_t v, uint8_t scratch_reg) {
    return (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) ? sc->physical_lo[v] : scratch_reg;
}

static uint8_t ssa_dest_hi(const RiscvSsaCompileScratch *sc, uint16_t v, uint8_t scratch_reg) {
    return (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) ? sc->physical_hi[v] : scratch_reg;
}

static void ssa_commit_lo(JitContext *ctx, const RiscvSsaCompileScratch *sc,
                          uint16_t v, uint8_t reg) {
    const uint8_t resident = sc->vregs_resident[v];
    if (resident != 0u) {
        ssa_vregs_base(ctx, sc);
        emit_sw_phys(ctx, reg, (int16_t)((resident - 1u) * 8u), 31);
        return;
    }
    if (sc->physical_lo[v] == ESPB_JIT_SSA_NO_PHYS) {
        emit_sw_phys(ctx, reg, (int16_t)(sc->spill_slots[v] * 8u), 2);
    } else if (sc->physical_lo[v] != reg) {
        emit_addi_phys(ctx, sc->physical_lo[v], reg, 0);
    }
}

static void ssa_commit_hi(JitContext *ctx, const RiscvSsaCompileScratch *sc,
                          uint16_t v, uint8_t reg) {
    const uint8_t resident = sc->vregs_resident[v];
    if (resident != 0u) {
        ssa_vregs_base(ctx, sc);
        emit_sw_phys(ctx, reg, (int16_t)((resident - 1u) * 8u + 4u), 31);
        return;
    }
    if (sc->physical_lo[v] == ESPB_JIT_SSA_NO_PHYS) {
        emit_sw_phys(ctx, reg, (int16_t)(sc->spill_slots[v] * 8u + 4u), 2);
    } else if (sc->physical_hi[v] != reg) {
        emit_addi_phys(ctx, sc->physical_hi[v], reg, 0);
    }
}

/* Uncompressed 8-bit load (LBU): addr = rs1 + offset, zero-extends into rd.
   Used only with small literal offsets (0/4) produced by the emitter itself. */
static void emit_lbu_phys(JitContext *ctx, uint8_t rd, int16_t offset, uint8_t rs1) {
    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
    emit_instr(ctx, imm_bits | (rs1 << 15) | (0b100 << 12) | (rd << 7) | 0b0000011);
}

/* Uncompressed 16-bit load (LHU): zero-extends into rd. */
static void emit_lhu_phys(JitContext *ctx, uint8_t rd, int16_t offset, uint8_t rs1) {
    uint32_t imm_bits = ((uint32_t)offset & 0xFFF) << 20;
    emit_instr(ctx, imm_bits | (rs1 << 15) | (0b101 << 12) | (rd << 7) | 0b0000011);
}

/* Uncompressed 8-bit store (SB). */
static void emit_sb_phys(JitContext *ctx, uint8_t rs2, int16_t offset, uint8_t rs1) {
    const uint32_t off = (uint32_t)offset & 0xFFF;
    emit_instr(ctx, ((off >> 5) << 25) | (rs2 << 20) | (rs1 << 15) |
               (0b000 << 12) | ((off & 0x1F) << 7) | 0b0100011);
}

/* Uncompressed 16-bit store (SH). */
static void emit_sh_phys(JitContext *ctx, uint8_t rs2, int16_t offset, uint8_t rs1) {
    const uint32_t off = (uint32_t)offset & 0xFFF;
    emit_instr(ctx, ((off >> 5) << 25) | (rs2 << 20) | (rs1 << 15) |
               (0b001 << 12) | ((off & 0x1F) << 7) | 0b0100011);
}

/* Byte width of a global's value type, mirroring espb_value_size(). */
static uint8_t riscv_ssa_global_size(EspbValueType t) {
    switch (t) {
        case ESPB_TYPE_I8: case ESPB_TYPE_U8: return 1u;
        case ESPB_TYPE_I16: case ESPB_TYPE_U16: return 2u;
        case ESPB_TYPE_I64: case ESPB_TYPE_U64: case ESPB_TYPE_F64:
        case ESPB_TYPE_UNKNOWN: case ESPB_TYPE_V128: return 8u;
        default: return 4u;
    }
}

/*
 * Emit the runtime address of a global into x5 using only scratch registers
 * (x5/x6/x10/x11, none of which belong to the allocator pool). The global
 * descriptor was resolved at compile time, so the address kind is baked in
 * and only the per-instance base pointers are loaded at run time.
 */
static bool riscv_ssa_emit_global_addr(JitContext *ctx, const EspbInstance *instance,
                                       const EspbGlobalDesc *g, uint16_t global_idx,
                                       int16_t call_inst_off) {
    if (g->init_kind == ESPB_INIT_KIND_DATA_OFFSET) {
        const uint32_t dso = g->initializer.data_section_offset;
        emit_lw_phys(ctx, 10, call_inst_off, 2);
        emit_lw_phys(ctx, 5, (int16_t)offsetof(EspbInstance, memory_data), 10);
        if (dso != 0u) {
            if (dso <= 2047u) {
                emit_addi_phys(ctx, 5, 5, (int16_t)dso);
            } else {
                ssa_emit_li32(ctx, 6, (int32_t)dso);
                emit_add_phys(ctx, 5, 5, 6);
            }
        }
        return true;
    }
    if (g->init_kind != ESPB_INIT_KIND_CONST && g->init_kind != ESPB_INIT_KIND_ZERO)
        return false;
    emit_lw_phys(ctx, 10, call_inst_off, 2);
    emit_lw_phys(ctx, 5, (int16_t)offsetof(EspbInstance, globals_data), 10);
    emit_lw_phys(ctx, 6, (int16_t)offsetof(EspbInstance, global_offsets), 10);
    const uint32_t idx4 = (uint32_t)global_idx * 4u;
    if (idx4 == 0u) {
        emit_lw_phys(ctx, 11, 0, 6);
    } else if (idx4 <= 2047u) {
        emit_addi_phys(ctx, 11, 6, (int16_t)idx4);
        emit_lw_phys(ctx, 11, 0, 11);
    } else {
        ssa_emit_li32(ctx, 11, (int32_t)idx4);
        emit_add_phys(ctx, 6, 6, 11);
        emit_lw_phys(ctx, 11, 0, 6);
    }
    emit_add_phys(ctx, 5, 5, 11);
    return true;
}

/*
 * Compile-time decision for inlining LD_GLOBAL/ST_GLOBAL against physical
 * registers. When this returns false the legacy v_regs helper path is kept
 * and the function stays out of the internal register ABI.
 */
static bool riscv_ssa_global_op_inline(const EspbInstance *instance, uint8_t op,
                                       const uint8_t *opc) {
    const EspbModule *mod = instance ? instance->module : NULL;
    if (!mod || !mod->globals) return false;
    uint16_t global_idx;
    if (op == 0x1Eu) memcpy(&global_idx, opc + 2, sizeof(global_idx));
    else memcpy(&global_idx, opc + 1, sizeof(global_idx));
    if (global_idx >= mod->num_globals) return false;
    const EspbGlobalDesc *g = &mod->globals[global_idx];
    if (op == 0x1Fu && !g->mutability) return false;
    if (g->init_kind == ESPB_INIT_KIND_DATA_OFFSET ||
        g->init_kind == ESPB_INIT_KIND_CONST ||
        g->init_kind == ESPB_INIT_KIND_ZERO) return true;
    return false;
}

/*
 * LD_GLOBAL_ADDR resolves to the address of a global (or of a function's
 * data image when the symbol carries the function-pointer flag). The
 * function-pointer map is fully resolved during module parsing, so a resolved
 * entry lets the data offset be baked into the generated code at compile
 * time; unresolved symbols mirror the helper's silent no-op.
 */
static bool riscv_ssa_ld_global_addr_inline(const EspbInstance *instance,
                                            const uint8_t *opc) {
    const EspbModule *mod = instance ? instance->module : NULL;
    if (!mod) return false;
    uint16_t symbol_idx;
    memcpy(&symbol_idx, opc + 2, sizeof(symbol_idx));
    if (symbol_idx & 0x8000u) {
        const uint32_t func_idx = (uint32_t)(symbol_idx & 0x7FFFu);
        if (!mod->func_ptr_map_by_index ||
            func_idx >= mod->func_ptr_map_by_index_size ||
            mod->func_ptr_map_by_index[func_idx] == UINT32_MAX) return false;
        return true;
    }
    if (!mod->globals || symbol_idx >= mod->num_globals) return false;
    const EspbGlobalDesc *g = &mod->globals[symbol_idx];
    return g->init_kind == ESPB_INIT_KIND_DATA_OFFSET ||
           g->init_kind == ESPB_INIT_KIND_CONST ||
           g->init_kind == ESPB_INIT_KIND_ZERO;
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

/* Emit a compact C.J for a known backward edge, otherwise reserve a JAL patch. */
static bool __attribute__((noinline, optimize("Os"))) ssa_emit_uncond_edge(
    JitContext *ctx, RiscvSsaCompileScratch *sc,
                                 uint16_t target_block, uint16_t emit_index) {
    if (target_block != UINT16_MAX && sc->rpo_index[target_block] < emit_index) {
        const int32_t rel =
            (int32_t)sc->block_native_off[target_block] - (int32_t)ctx->offset;
        if ((rel & 1) == 0 && rel >= -2048 && rel <= 2046) {
            const uint16_t imm = (uint16_t)rel & 0x0FFFu;
            const uint16_t ins = (uint16_t)((0b101u << 13) |
                (((imm >> 11) & 1u) << 12) |
                (((imm >> 4) & 1u) << 11) |
                (((imm >> 8) & 3u) << 9) |
                (((imm >> 10) & 1u) << 8) |
                (((imm >> 6) & 1u) << 7) |
                (((imm >> 7) & 1u) << 6) |
                (((imm >> 1) & 7u) << 3) |
                (((imm >> 5) & 1u) << 2) | 0b01u);
            emit_instr16(ctx, ins);
            return true;
        }
    }
    const uint32_t patch_off = (uint32_t)ctx->offset;
    emit_jal_phys(ctx, 0, 0);
    return ssa_add_patch(sc, patch_off, target_block, 0u, 0u, 0u, 0u);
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

/* Emit a fused CMP+BR_IF as one branch against x0 when an operand is a known
   LDC.I32 constant 0 or -1. kind: 0=unknown, 1=const 0, 2=const -1.
   On success *out_var_side selects the variable operand (0 or 1); the other
   operand folds into x0 and the branch compares it against zero. */
static bool ssa_cmp_branch_x0(uint8_t cmp_op, uint8_t k0, uint8_t k1,
                              uint8_t *out_funct3, uint8_t *out_var_side) {
    if (k0 == 0u && k1 == 0u) return false;
    switch (cmp_op) {
        case 0xC0u: /* EQ */
            if (k1 == 1u) { *out_funct3 = 0b000u; *out_var_side = 0u; return true; }
            if (k0 == 1u) { *out_funct3 = 0b000u; *out_var_side = 1u; return true; }
            return false;
        case 0xC1u: /* NE */
            if (k1 == 1u) { *out_funct3 = 0b001u; *out_var_side = 0u; return true; }
            if (k0 == 1u) { *out_funct3 = 0b001u; *out_var_side = 1u; return true; }
            return false;
        case 0xC2u: /* LTS: a < b */
            if (k1 == 1u) { *out_funct3 = 0b100u; *out_var_side = 0u; return true; }
            if (k0 == 1u) { *out_funct3 = 0b001u; *out_var_side = 1u; return true; }
            if (k0 == 2u) { *out_funct3 = 0b101u; *out_var_side = 1u; return true; }
            return false;
        case 0xC3u: /* GTS: a > b */
            if (k1 == 1u) { *out_funct3 = 0b001u; *out_var_side = 0u; return true; }
            if (k0 == 1u) { *out_funct3 = 0b100u; *out_var_side = 1u; return true; }
            if (k1 == 2u) { *out_funct3 = 0b101u; *out_var_side = 0u; return true; }
            return false;
        case 0xC4u: /* LES: a <= b */
            if (k0 == 1u) { *out_funct3 = 0b101u; *out_var_side = 1u; return true; }
            if (k1 == 2u) { *out_funct3 = 0b100u; *out_var_side = 0u; return true; }
            return false;
        case 0xC5u: /* GES: a >= b */
            if (k1 == 1u) { *out_funct3 = 0b101u; *out_var_side = 0u; return true; }
            return false;
        case 0xC6u: /* LTU: a <u b */
            if (k0 == 1u) { *out_funct3 = 0b001u; *out_var_side = 1u; return true; }
            return false;
        case 0xC7u: /* GTU: a >u b */
            if (k1 == 1u) { *out_funct3 = 0b001u; *out_var_side = 0u; return true; }
            return false;
        case 0xC9u: /* GEU: a >=u b */
            if (k0 == 1u) { *out_funct3 = 0b000u; *out_var_side = 1u; return true; }
            return false;
        default: return false;
    }
}


/* CFG reachability used only for machine-code layout. Keep the SSA allocator's
   original RPO intervals intact; this pass runs after allocation. */
static bool ssa_block_reaches(RiscvSsaCompileScratch *sc, const EspbJitIR *ir,
                              uint16_t start, uint16_t target) {
    if (!sc || !ir || start >= ir->block_count || target >= ir->block_count) return false;
    if (start == target) return true;
    /* CFG work buffers are dead after IR construction/RPO analysis. Reuse them
       instead of placing two MAX_BLOCKS arrays on the compiler stack. */
    memset(sc->cfg_visited, 0, ir->block_count * sizeof(sc->cfg_visited[0]));
    uint16_t head = 0u, tail = 0u;
    sc->cfg_visited[start] = 1u;
    sc->cfg_stack[tail++] = start;
    while (head < tail) {
        const uint16_t block = sc->cfg_stack[head++];
        uint16_t succ[ESPB_JIT_IR_MAX_EXTRA_SUCC + 2u];
        const uint8_t count = espb_jit_ir_block_succ_list(&ir->blocks[block], succ);
        for (uint8_t i = 0u; i < count; ++i) {
            const uint16_t next = succ[i];
            if (next == target) return true;
            if (next < ir->block_count && !sc->cfg_visited[next] && tail < ir->block_count) {
                sc->cfg_visited[next] = 1u;
                sc->cfg_stack[tail++] = next;
            }
        }
    }
    return false;
}

static uint16_t ssa_reorder_loop_fallthrough(RiscvSsaCompileScratch *sc,
                                             const EspbJitIR *ir,
                                             const EspbFunctionBody *body,
                                             uint16_t insn_count,
                                             uint16_t block_count) {
    if (!sc || !ir || !body) return 0u;
    uint16_t swaps = 0u;
    for (uint16_t b = 0u; b < block_count; ++b) {
        const EspbJitIRBlock *blk = &ir->blocks[b];
        if (blk->insn_count == 0u) continue;
        const uint16_t last = (uint16_t)(blk->first_insn + blk->insn_count - 1u);
        if (last >= insn_count || ir->insns[last].opcode != 0x03u) continue;
        if (sc->insns[last].target_offset == body->code_size) continue;
        const uint16_t taken = blk->succ0;
        const uint16_t fall = (last + 1u < insn_count &&
            sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                ? sc->insn_to_block[last + 1u] : UINT16_MAX;
        if (taken >= block_count || fall >= block_count || taken == fall) continue;
        const bool taken_loops = ssa_block_reaches(sc, ir, taken, b);
        const bool fall_loops = ssa_block_reaches(sc, ir, fall, b);
        const uint16_t b_pos = sc->rpo_index[b];
        const uint16_t taken_pos = sc->rpo_index[taken];
        const uint16_t fall_pos = sc->rpo_index[fall];
        const bool prefer_taken = taken_loops && !fall_loops &&
            fall_pos == (uint16_t)(b_pos + 1u) && taken_pos > fall_pos;
        const bool prefer_fall = fall_loops && !taken_loops &&
            taken_pos == (uint16_t)(b_pos + 1u) && fall_pos > taken_pos;
        if (prefer_taken || prefer_fall) {
            sc->rpo_index[taken] = fall_pos;
            sc->rpo_index[fall] = taken_pos;
            ++swaps;
        }
    }
    return swaps;
}
#define RISCV_SSA_REJECT() do { RISCV_JIT_LOGD("[SSA-REJECT] func=%u line=%u\n", (unsigned)func_idx, (unsigned)__LINE__); return false; } while (0)

/*
 * Opcodes whose RV32 SSA lowering emits a real machine call. The shared
 * conservative classifier also marks inline LOAD/STORE/LDC lowerings as
 * potential calls; using it here would force every live value into
 * callee-saved registers. Extend this predicate together with the emitter.
 */
static bool riscv_ssa_callee_saved_reg(uint8_t r) {
    return r == 8u || r == 9u || r == 18u || (r >= 19u && r <= 27u);
}

/* Callee-saved physical argument registers that the caller must preserve
   around a direct call. Return the register mask and its population count. */
static uint32_t riscv_ssa_callee_arg_saved_mask(const EspbFunctionBody *callee,
                                                uint8_t arg_count,
                                                uint8_t *count_out) {
    uint32_t mask = 0u;
    for (uint8_t ai = 0; ai < arg_count; ++ai) {
        const uint8_t lo = callee->jit_vreg_phys_lo[ai];
        const uint8_t hi = callee->jit_vreg_phys_hi[ai];
        if (riscv_ssa_callee_saved_reg(lo)) mask |= UINT32_C(1) << lo;
        if (hi != 0u && riscv_ssa_callee_saved_reg(hi))
            mask |= UINT32_C(1) << hi;
    }
    const uint32_t saved_mask = mask;
    uint8_t count = 0u;
    while (mask != 0u) {
        mask &= mask - 1u;
        ++count;
    }
    if (count_out) *count_out = count;
    return saved_mask;
}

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
        case 0xD7: case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC:
        case 0xDD: case 0xDE: case 0xDF: /* ATOMIC I32: helper calls */
        case 0xEC: case 0xED: /* ATOMIC.LOAD/STORE.I64: helper calls */
        case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5:
        case 0xF6: /* ATOMIC I64 RMW/CMPXCHG: helper calls */
        case 0x09: /* CALL_IMPORT: espb_jit_call_import helper */
        case 0x0B: case 0x0D: /* CALL_INDIRECT[_PTR]: helper calls */
        case 0x1D: /* LD_GLOBAL_ADDR: espb_jit_ld_global_addr helper */
        case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65:
        case 0x67: /* F32 arithmetic/sqrt: soft-float helpers */
        case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D:
        case 0x6F: /* F64 arithmetic/sqrt: soft-float helpers */
        case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xA8: case 0xA9:
        case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
        case 0xB0: case 0xB1: case 0xB3: case 0xB4: case 0xB5:
        case 0xB2: /* float/int conversions: helper calls */
        case 0xCC: case 0xCD: case 0xCE: case 0xCF: /* CMP.I64 signed: helper calls */
        case 0xD0: case 0xD1: case 0xD2: case 0xD3: /* CMP.I64 unsigned: helper calls */
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
        case 0xE6: case 0xE7: case 0xE8: case 0xE9: case 0xEA: case 0xEB:
            /* F32/F64 comparisons: helper calls */
        case 0xFC: /* PREFIX: extended ops all route through helpers */
            return true;
        default:
            return false;
    }
}

static bool jit_riscv_try_compile_ssa_native(
    EspbInstance *instance, uint32_t func_idx, const EspbFunctionBody *body,
    JitContext *ctx, uint8_t *exec_buffer, uint8_t num_args, uint8_t num_returns) {
    if (!instance || !body || !body->code || !ctx || !exec_buffer) RISCV_SSA_REJECT();
    if (body->code_size == 0u || body->code_size > 2048u) RISCV_SSA_REJECT();
    if (body->header.frame_size != 0u || body->header.max_reg_used >= RISCV_SSA_MAX_REGS ||
        num_args > RISCV_SSA_MAX_REGS) RISCV_SSA_REJECT();

    uint8_t reg_count = (uint8_t)(body->header.max_reg_used + 1u);
    if (num_args > reg_count) reg_count = num_args;
    if (reg_count == 0u || reg_count > RISCV_SSA_MAX_REGS) RISCV_SSA_REJECT();
    uint8_t max_reg_used = (uint8_t)(reg_count - 1u);

    RiscvSsaCompileScratch *sc = riscv_ssa_scratch_acquire(func_idx);
    if (!sc) RISCV_SSA_REJECT();

    /*
     * 1-3. Shared SSA frontend: decode, analysis, pruned SSA build,
     * liveness-extended intervals, call crossings and linear-scan physical
     * allocation. See espb_jit_ssa_pipeline.h.
     */
    uint16_t insn_count = 0u, block_count = 0u, value_count = 0u;
    uint16_t spill_count = 0u;
    uint32_t used_callee_saved = 0u;
    uint64_t entry_mask = 0u, zero_mask = 0u, agg_i64_mask = 0u;
    EspbJitIR ir = {0};
    ESPB_JIT_SSA_FRONTEND(sc, body, instance, func_idx, num_args, num_returns,
        reg_count, max_reg_used, insn_count, block_count, value_count,
        entry_mask, zero_mask, spill_count, used_callee_saved, agg_i64_mask, ir);


    static const uint8_t callee_saved_regs[12] = {
        19u, 20u, 21u, 22u, 23u, 24u, 25u, 26u,
        8u, 9u, 18u, 27u
    };
    uint8_t saved_regs[12] = {0};
    uint8_t saved_count = 0u;
    for (uint8_t i = 0u; i < 12u; ++i) {
        const uint8_t r = callee_saved_regs[i];
        if (used_callee_saved & (UINT32_C(1) << r)) saved_regs[saved_count++] = r;
    }

    const uint16_t spill_bytes = (uint16_t)(spill_count * 8u);
    /*
     * Local direct calls may target arguments allocated in callee-saved
     * registers. Reserve a reusable save area for those registers so the
     * caller can preserve its own live-through values while staging arguments.
     */
    uint8_t max_call_arg_save_count = 0u;
    bool body_touches_vregs = false;
    const EspbModule *call_module = instance->module;
    /*
     * One pass determines both direct-call save requirements and whether the
     * function needs the v_regs compatibility entry. Continue after barriers
     * so later direct calls still contribute to the reusable save area.
     */
    for (uint16_t ii = 0; ii < insn_count; ++ii) {
        const uint8_t dop = sc->insns[ii].decoded.opcode;
        if (dop == 0x0Au) {
            uint16_t callee_local;
            memcpy(&callee_local, body->code + sc->insns[ii].offset + 1u,
                   sizeof(callee_local));
            bool direct_ok = false;
            if (call_module && callee_local < call_module->num_functions) {
                const EspbFunctionBody *callee =
                    &call_module->function_bodies[callee_local];
                const uint16_t sig_idx =
                    call_module->function_signature_indices[callee_local];
                const EspbFuncSignature *call_sig = &call_module->signatures[sig_idx];
                const uint8_t call_arg_count = ir.insns[ii].operand_count;
                if (callee->is_jit_compiled && callee->jit_internal_abi &&
                    callee->jit_code_internal &&
                    call_arg_count == callee->jit_num_args &&
                    call_arg_count <= 4u && call_sig->num_returns <= 1u) {
                    uint8_t save_count = 0u;
                    (void)riscv_ssa_callee_arg_saved_mask(callee, call_arg_count, &save_count);
                    if (save_count > max_call_arg_save_count)
                        max_call_arg_save_count = save_count;
                    direct_ok = true;
                }
            }
            if (!direct_ok) body_touches_vregs = true;
            continue;
        }
        if (dop == 0x09u || dop == 0x0Bu || dop == 0x0Du ||
            dop == 0x8Eu || dop == 0x8Fu) {
            body_touches_vregs = true;
            continue;
        }
        if ((dop == 0x1Eu || dop == 0x1Fu) &&
            !riscv_ssa_global_op_inline(instance, dop,
                                        body->code + sc->insns[ii].offset)) {
            body_touches_vregs = true;
        }
        if (dop == 0x1Du &&
            !riscv_ssa_ld_global_addr_inline(instance,
                                             body->code + sc->insns[ii].offset)) {
            body_touches_vregs = true;
        }
    }
    /*
     * Functions with CALL keep three extra frame words: v_regs base, instance
     * pointer and original ra. The extra argument-save area is reused by every
     * direct local call in this function.
     */
    const uint16_t call_save_bytes = sc->has_call ? 12u : 0u;
    const uint16_t base_raw_frame =
        (uint16_t)(spill_bytes + saved_count * 4u + call_save_bytes);
    uint16_t call_arg_save_bytes = (uint16_t)(max_call_arg_save_count * 4u);
    if ((uint16_t)(((base_raw_frame + call_arg_save_bytes + 15u) & ~15u)) > 2047u) {
        if (max_call_arg_save_count != 0u) body_touches_vregs = true;
        max_call_arg_save_count = 0u;
        call_arg_save_bytes = 0u;
    }
    const uint16_t raw_frame = (uint16_t)(base_raw_frame + call_arg_save_bytes);
    const uint16_t total_frame_size = (uint16_t)((raw_frame + 15u) & ~15u);
    const int16_t call_vregs_off = (int16_t)(spill_bytes + saved_count * 4u);
    sc->vregs_base_off = call_vregs_off;
    const int16_t call_inst_off = (int16_t)(call_vregs_off + 4);
    const int16_t call_ra_off = (int16_t)(call_inst_off + 4);
    const int16_t call_arg_save_off = (int16_t)(call_ra_off + 4);
    if (total_frame_size > 2047u) { RISCV_SSA_REJECT(); }

    /* Recover initial SSA value IDs per entry register. */
    uint16_t entry_vals[RISCV_SSA_MAX_REGS];
    for (uint8_t r = 0; r < RISCV_SSA_MAX_REGS; ++r) entry_vals[r] = ESPB_JIT_IR_NO_VALUE;
    {
        uint16_t av = 0u;
        for (uint8_t r = 0; r < reg_count; ++r) {
            if (!(entry_mask & (UINT64_C(1) << r))) continue;
            while (av < value_count && !(ir.values[av].flags & ESPB_JIT_IR_VALUE_ARGUMENT)) ++av;
            if (av >= value_count) { RISCV_SSA_REJECT(); }
            entry_vals[r] = av++;
        }
    }

    EspbFunctionBody *jit_body = (EspbFunctionBody *)body;
    /* Internal register-ABI entry is allowed for framed bodies as well: the
       entry point is the function start, so the prologue always runs. The
       entry mode is a1 == 0 (direct callers stage arguments in physical
       registers); the public path always receives a valid v_regs in a1. */
    bool internal_abi = (num_args <= 4u && num_returns <= 1u && !body_touches_vregs);
    if (internal_abi) {
        /* Keep the a1 == 0 entry-mode check only when a 0x0A CALL in this
           module can reach the function: the direct-call path is the only
           user of the internal entry. The byte scan is conservative --
           immediate bytes may match, which merely keeps the check. */
        const EspbModule *scan_mod = instance->module;
        const uint16_t scan_local =
            (uint16_t)(func_idx - scan_mod->num_imported_funcs);
        bool call_ref = false;
        for (uint32_t fi = 0; fi < scan_mod->num_functions && !call_ref; ++fi) {
            const uint8_t *fcode = scan_mod->function_bodies[fi].code;
            const uint32_t fsize = scan_mod->function_bodies[fi].code_size;
            for (uint32_t p = 0; p + 2u < fsize; ++p) {
                if (fcode[p] != 0x0Au) continue;
                uint16_t cref;
                memcpy(&cref, fcode + p + 1, sizeof(cref));
                if (cref == scan_local) {
                    call_ref = true;
                    break;
                }
            }
        }
        if (!call_ref) internal_abi = false;
    }
    if (internal_abi) {
        /* Internal callers stage arguments directly into the callee's
           physical homes. Callee-saved homes are valid; spilled arguments
           remain on the compatibility path. */
        for (uint8_t a = 0; a < num_args; ++a) {
            const uint16_t ev = entry_vals[a];
            if (ev == ESPB_JIT_IR_NO_VALUE ||
                sc->physical_lo[ev] == ESPB_JIT_SSA_NO_PHYS ||
                sc->physical_lo[ev] == 10u || sc->physical_lo[ev] == 11u) {
                internal_abi = false;
                break;
            }
            if (sc->intervals[ev].width == 64u &&
                (sc->physical_hi[ev] == ESPB_JIT_SSA_NO_PHYS ||
                 sc->physical_hi[ev] == 10u || sc->physical_hi[ev] == 11u)) {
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
        /* Entry a1: the v_regs base for public entries, 0 for internal
           register-ABI entries. The epilogue reloads it for the result
           writeback, so x31 is free scratch during the body. */
        emit_sw_phys(ctx, 11, call_vregs_off, 2);
        emit_sw_phys(ctx, 1, call_ra_off, 2);    /* ra = return into dispatcher */
    }

    /* x31 holds the public v_regs base; internal register-only entries use
       zero. Leaf entries may begin after public argument loads. Call-taking
       bodies reload the base from their frame slot. */
    size_t internal_entry_offset = SIZE_MAX;
    uint32_t a1_skip_off = UINT32_MAX;
    const bool leaf_fast_entry = internal_abi && !sc->has_call &&
        total_frame_size == 0u && saved_count == 0u;
    if (!sc->has_call && !leaf_fast_entry) emit_c_mv(ctx, 31, 11);
    if (internal_abi) {
        a1_skip_off = (uint32_t)ctx->offset;
        emit_beq_phys(ctx, 11, 0, 0); /* a1 == 0: internal entry, skip v_regs arg loads */
    }
    for (uint8_t a = 0; a < num_args; ++a) {
        const uint16_t ev = entry_vals[a];
        if (ev == ESPB_JIT_IR_NO_VALUE) continue;
        if (sc->physical_lo[ev] != ESPB_JIT_SSA_NO_PHYS) {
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

    if (internal_abi) {
        /* Leaf functions with no frame or saved registers can expose a second
           entry directly after public argument loads. Direct callers already
           stage arguments in their physical homes, so this skips the branch
           and v_regs loads without bypassing any required prologue. */
        const uint32_t internal_body_off = (uint32_t)ctx->offset;
        internal_entry_offset = leaf_fast_entry ? internal_body_off : 0u;
        /* This instruction is shared by public and internal entry paths. */
        if (leaf_fast_entry) emit_c_mv(ctx, 31, 11);
        const int32_t a1_rel = (int32_t)internal_body_off - (int32_t)a1_skip_off;
        if (a1_rel < -4096 || a1_rel >= 4096) {
            RISCV_SSA_REJECT();
        }
        const uint32_t beq_ins = encode_branch_instr(0b000u, 11u, 0u, (int16_t)a1_rel);
        memcpy(ctx->buffer + a1_skip_off, &beq_ins, sizeof(beq_ins));
    }

    for (uint8_t r = num_args; r < reg_count; ++r) {
        if (!(zero_mask & (UINT64_C(1) << r))) continue;
        const uint16_t ev = entry_vals[r];
        if (ev == ESPB_JIT_IR_NO_VALUE) continue;
        if (sc->physical_lo[ev] != ESPB_JIT_SSA_NO_PHYS) {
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

    /* Track LDC.I32 constants 0/-1 and mark CMPs that will fuse with BR_IF,
       so constant-only operands become x0 and their defining LDC is skipped. */
    for (uint16_t idx = 0; idx < insn_count; ++idx) {
        const uint8_t dop = sc->insns[idx].decoded.opcode;
        if (dop != 0x16u && dop != 0x18u) continue;
        int32_t imm;
        if (dop == 0x16u) {
            int16_t imm16;
            memcpy(&imm16, body->code + sc->insns[idx].offset + 2u, sizeof(imm16));
            imm = imm16;
        } else {
            memcpy(&imm, body->code + sc->insns[idx].offset + 2u, sizeof(imm));
        }
        const uint16_t v = ir.insns[idx].result;
        if (v < value_count) {
            if (imm == 0) sc->const_kind[v] = 1u;
            else if (imm == -1) sc->const_kind[v] = 2u;
        }
    }
    for (uint16_t idx = 0; idx < insn_count; ++idx) {
        const uint8_t op = sc->insns[idx].decoded.opcode;
        if (op < 0xC0u || op > 0xC9u) continue;
        const uint16_t blk_id = sc->insn_to_block[idx];
        if (blk_id == ESPB_JIT_IR_NO_BLOCK || blk_id >= block_count) continue;
        const EspbJitIRBlock *blk = &ir.blocks[blk_id];
        if (idx + 1u != (uint16_t)(blk->first_insn + blk->insn_count - 1u)) continue;
        const EspbJitIRInsn *in = &ir.insns[idx];
        if (in->result >= value_count || sc->use_counts[in->result] != 1u) continue;
        if (ir.insns[blk->first_insn + blk->insn_count - 1u].opcode != 0x03u ||
            ir.insns[blk->first_insn + blk->insn_count - 1u].operand[0] != in->result) continue;
        sc->insn_fused_cmp[idx] = 1u;
    }
    for (uint16_t idx = 0; idx < insn_count; ++idx) {
        const uint8_t dop = sc->insns[idx].decoded.opcode;
        if (dop != 0x16u && dop != 0x18u) continue;
        const uint16_t v = ir.insns[idx].result;
        const uint8_t kind = (v < value_count) ? sc->const_kind[v] : 0u;
        if (kind == 0u) continue;
        uint16_t fused_reads = 0u;
        bool skippable = true;
        for (uint16_t j = 0; j < insn_count && skippable; ++j) {
            const EspbJitIRInsn *u = &ir.insns[j];
            uint8_t reads = 0u;
            for (uint8_t k = 0; k < u->operand_count; ++k) {
                if (u->operand[k] == v) ++reads;
            }
            if (reads == 0u) continue;
            if (!sc->insn_fused_cmp[j]) { skippable = false; break; }
            const uint16_t v0 = u->operand[0], v1 = u->operand[1];
            const uint8_t k0 = (v0 < value_count) ? sc->const_kind[v0] : 0u;
            const uint8_t k1 = (v1 == v0) ? k0 : ((v1 < value_count) ? sc->const_kind[v1] : 0u);
            uint8_t f3, var_side;
            if (!ssa_cmp_branch_x0(sc->insns[j].decoded.opcode, k0, k1, &f3, &var_side) ||
                u->operand[var_side] == v) {
                skippable = false;
                break;
            }
            fused_reads = (uint16_t)(fused_reads + reads);
        }
        /* use_counts covers every reader (insns and PHI edge moves alike): skip
           the defining LDC only when fused branches read the value exactly as
           often as it is used, so no PHI/copy ever reads its home register. */
        if (skippable && fused_reads == sc->use_counts[v]) {
            sc->insn_skip_ldc[idx] = 1u;
            sc->value_force_x0[v] = kind;
        }
    }

    (void)ssa_reorder_loop_fallthrough(sc, &ir, body, insn_count, block_count);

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
            if (idx + 1u == last && op >= 0xC0u && op <= 0xC9u &&
                in->result < value_count && sc->use_counts[in->result] == 1u &&
                ir.insns[last].opcode == 0x03u && ir.insns[last].operand[0] == in->result) {
                const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                const uint8_t k0 = (v0 < value_count) ? sc->const_kind[v0] : 0u;
                const uint8_t k1 = (v1 == v0) ? k0 : ((v1 < value_count) ? sc->const_kind[v1] : 0u);
                uint8_t f3 = 0, lhs = 0, rhs = 0, var_side = 0;
                const bool x0_path = ssa_cmp_branch_x0(op, k0, k1, &f3, &var_side);
                if (x0_path) {
                    lhs = ssa_read_lo(ctx, sc, var_side ? v1 : v0, 5);
                } else {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, v0, 5);
                    const uint8_t p2 = (v1 == v0) ? p1 : ssa_read_lo(ctx, sc, v1, 6);
                    if (!ssa_cmp_branch_params(op, p1, p2, &f3, &lhs, &rhs)) { ok = false; break; }
                }

                const EspbJitAnalysisInsn *br_an = &sc->insns[last];
                const EspbJitIRInsn *br_in = &ir.insns[last];
                const bool taken_is_exit = (br_an->target_offset == body->code_size);
                const uint16_t taken_blk = taken_is_exit ? UINT16_MAX : blk->succ0;
                const uint16_t fall_blk = (last + 1u < insn_count && sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                    ? sc->insn_to_block[last + 1u] : UINT16_MAX;
                uint16_t taken_moves = (!taken_is_exit)
                    ? ssa_collect_edge_moves(sc, &ir, b, taken_blk, moves) : 0u;
                bool branch_inverted_for_fallthrough = false;

                /* If the taken successor is laid out next (typically the loop
                   body) and the cold fall edge needs no copies, invert the
                   condition: hot taken execution becomes straight-line code. */
                if (!taken_is_exit && taken_blk == next_emitted_block &&
                    fall_blk != UINT16_MAX) {
                    const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                    if (fall_moves == 0u) {
                        const uint8_t inv_f3 = (uint8_t)(f3 ^ 1u);
                        const uint32_t br_off = (uint32_t)ctx->offset;
                        emit_instr(ctx, encode_branch_instr(inv_f3, lhs, rhs, 0));
                        if (!ssa_add_patch(sc, br_off, fall_blk, 1u, inv_f3, lhs, rhs)) {
                            ok = false;
                            break;
                        }
                        const uint16_t hot_moves = ssa_collect_edge_moves(sc, &ir, b, taken_blk, moves);
                        ssa_emit_parallel_moves(ctx, moves, hot_moves);
                        branch_inverted_for_fallthrough = true;

                    }
                }

                if (!branch_inverted_for_fallthrough) {
                    /* The inversion probe may have reused the edge-move buffer
                       for the cold edge. Rebuild the taken-edge list for fallback. */
                    if (!taken_is_exit)
                        taken_moves = ssa_collect_edge_moves(sc, &ir, b, taken_blk, moves);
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
                            if (!ssa_emit_uncond_edge(ctx, sc, UINT16_MAX, emit_index)) { ok = false; break; }
                        } else {
                            ssa_emit_parallel_moves(ctx, moves, taken_moves);
                            if (!ssa_emit_uncond_edge(ctx, sc, taken_blk, emit_index)) { ok = false; break; }
                        }
                        const int32_t skip_rel = (int32_t)(ctx->offset - inv_off);
                        if (skip_rel >= 4096) { ok = false; break; }
                        uint32_t inv_ins = encode_branch_instr((uint8_t)(f3 ^ 1u), lhs, rhs, (int16_t)skip_rel);
                        memcpy(ctx->buffer + inv_off, &inv_ins, sizeof(inv_ins));
                    }
                }

                if (!branch_inverted_for_fallthrough) {
                    if (fall_blk == UINT16_MAX) {
                        emit_addi_phys(ctx, 10, 0, 0);
                        emit_addi_phys(ctx, 11, 0, 0);
                        if (!ssa_emit_uncond_edge(ctx, sc, UINT16_MAX, emit_index)) { ok = false; break; }
                    } else {
                        const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                        ssa_emit_parallel_moves(ctx, moves, fall_moves);
                        if (fall_blk != next_emitted_block) {
                            if (!ssa_emit_uncond_edge(ctx, sc, fall_blk, emit_index)) { ok = false; break; }
                        }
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
                        if (!ssa_emit_uncond_edge(ctx, sc, UINT16_MAX, emit_index)) ok = false;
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
                            if (!ssa_emit_uncond_edge(ctx, sc, UINT16_MAX, emit_index)) ok = false;
                        }
                    } else {
                        const uint16_t succ = blk->succ0;
                        const uint16_t mc = ssa_collect_edge_moves(sc, &ir, b, succ, moves);
                        ssa_emit_parallel_moves(ctx, moves, mc);
                        if (succ != next_emitted_block &&
                            !ssa_emit_uncond_edge(ctx, sc, succ, emit_index)) ok = false;
                    }
                    break;
                }
                case 0x03: {
                    const uint8_t cond_r = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const bool taken_is_exit = (an->target_offset == body->code_size);
                    const uint16_t taken_blk = taken_is_exit ? UINT16_MAX : blk->succ0;
                    const uint16_t fall_blk = (last + 1u < insn_count && sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                        ? sc->insn_to_block[last + 1u] : UINT16_MAX;
                    uint16_t taken_moves = (!taken_is_exit)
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
                            if (!ssa_emit_uncond_edge(ctx, sc, UINT16_MAX, emit_index)) { ok = false; break; }
                        } else {
                            ssa_emit_parallel_moves(ctx, moves, taken_moves);
                            if (!ssa_emit_uncond_edge(ctx, sc, taken_blk, emit_index)) { ok = false; break; }
                        }
                        const int32_t skip_rel = (int32_t)(ctx->offset - beq_off);
                        if (skip_rel >= 4096) { ok = false; break; }
                        uint32_t beq_ins = encode_branch_instr(0b000u, cond_r, 0u, (int16_t)skip_rel);
                        memcpy(ctx->buffer + beq_off, &beq_ins, sizeof(beq_ins));
                    }
                    if (fall_blk == UINT16_MAX) {
                        emit_addi_phys(ctx, 10, 0, 0);
                        emit_addi_phys(ctx, 11, 0, 0);
                        if (!ssa_emit_uncond_edge(ctx, sc, UINT16_MAX, emit_index)) { ok = false; break; }
                    } else {
                        const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                        ssa_emit_parallel_moves(ctx, moves, fall_moves);
                        if (fall_blk != next_emitted_block) {
                            if (!ssa_emit_uncond_edge(ctx, sc, fall_blk, emit_index)) ok = false;
                        }
                    }
                    break;
                }
                case 0x04: { /* BR_TABLE: compare the index against each case value */
                    const uint8_t idx_r = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const uint16_t case_count = an->decoded.branch_target_count;
                    for (uint16_t k = 0; k < case_count; ++k) {
                        const uint8_t case_rs2 = (k == 0u) ? 0u : 6u;
                        if (k != 0u) emit_addi_phys(ctx, 6, 0, (int16_t)k);
                        const uint32_t bne_off = (uint32_t)ctx->offset;
                        emit_bne_phys(ctx, idx_r, case_rs2, 0);
                        const uint16_t case_blk = blk->extra_succ[k];
                        const uint16_t case_moves = ssa_collect_edge_moves(sc, &ir, b, case_blk, moves);
                        ssa_emit_parallel_moves(ctx, moves, case_moves);
                        if (!ssa_emit_uncond_edge(ctx, sc, case_blk, emit_index)) { ok = false; break; }
                        const int32_t skip_rel = (int32_t)(ctx->offset - bne_off);
                        if (skip_rel >= 4096) { ok = false; break; }
                        const uint32_t bne_ins =
                            encode_branch_instr(0b001u, idx_r, case_rs2, (int16_t)skip_rel);
                        memcpy(ctx->buffer + bne_off, &bne_ins, sizeof(bne_ins));
                    }
                    if (!ok) break;
                    const uint16_t dflt_blk = blk->succ0;
                    const uint16_t dflt_moves = ssa_collect_edge_moves(sc, &ir, b, dflt_blk, moves);
                    ssa_emit_parallel_moves(ctx, moves, dflt_moves);
                    if (dflt_blk != next_emitted_block) {
                        if (!ssa_emit_uncond_edge(ctx, sc, dflt_blk, emit_index)) ok = false;
                    }
                    break;
                }
                case 0x05: { /* UNREACHABLE: trap (matches interpreter TRAP path) */
                    emit_instr(ctx, 0x00100073u); /* ebreak */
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
                    if (sc->insn_skip_ldc[idx]) break;
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    emit_addi_phys(ctx, pd, 0, imm16);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x18:
                case 0x1C: {
                    int32_t imm32;
                    memcpy(&imm32, opc_bytes + 2, sizeof(imm32));
                    if (op == 0x18u && sc->insn_skip_ldc[idx]) break;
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
                            uint8_t call_saved_count = 0u;
                            const uint32_t arg_saved_mask =
                                riscv_ssa_callee_arg_saved_mask(callee, call_arg_count,
                                                                &call_saved_count);
                            if (call_saved_count <= max_call_arg_save_count) {
                                uint8_t save_slot = 0u;
                                for (uint8_t k = 0; k < 12u; ++k) {
                                    const uint8_t r = callee_saved_regs[k];
                                    if (arg_saved_mask & (UINT32_C(1) << r)) {
                                        emit_sw_phys(ctx, r,
                                                     (int16_t)(call_arg_save_off + save_slot * 4u), 2);
                                        ++save_slot;
                                    }
                                }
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
                                /* Internal entry contract: a0 = instance, a1 = 0
                                   (entry-mode discriminator; the callee's
                                   epilogue recovers its own saved copy for the
                                   v_regs writeback decision). */
                                emit_lw_phys(ctx, 10, call_inst_off, 2);
                                emit_addi_phys(ctx, 11, 0, 0);
                                const uintptr_t direct_target =
                                    (uintptr_t)callee->jit_code_internal;
                                const uint32_t direct_call_off = (uint32_t)ctx->offset;
                                (void)direct_call_off;
                                /* Absolute call only (emit_call_helper):
                                 * a PC-relative JAL would break when this
                                 * buffer is trimmed (heap_caps_realloc) and
                                 * moved after emission, landing at
                                 * direct_target + move_delta. The callee was
                                 * fully compiled and trimmed before this
                                 * caller, so its internal entry address is
                                 * final and safe to encode absolutely. */
#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
                                if (espb_aot_codegen_is_active()) {
                                    const int32_t delta = (int32_t)((intptr_t)direct_target - (intptr_t)(ctx->buffer + ctx->offset));
                                    if ((delta & 1) == 0 && delta >= -1048576 && delta <= 1048574) {
                                        const uint32_t u = (uint32_t)delta;
                                        const uint32_t insn = (((u >> 20) & 1u) << 31) |
                                                              (((u >> 1) & 0x3FFu) << 21) |
                                                              (((u >> 11) & 1u) << 20) |
                                                              (((u >> 12) & 0xFFu) << 12) |
                                                              (1u << 7) | 0x6Fu;
                                        emit_instr(ctx, insn);
                                    } else {
                                        ctx->error = true;
                                    }
                                } else {
                                    emit_call_helper(ctx, direct_target);
                                }
#else
                                emit_call_helper(ctx, direct_target);
#endif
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
                                save_slot = 0u;
                                for (uint8_t k = 0; k < 12u; ++k) {
                                    const uint8_t r = callee_saved_regs[k];
                                    if (arg_saved_mask & (UINT32_C(1) << r)) {
                                        emit_lw_phys(ctx, r,
                                                     (int16_t)(call_arg_save_off + save_slot * 4u), 2);
                                        ++save_slot;
                                    }
                                }
                            }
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

                    emit_lw_phys(ctx, 31, call_vregs_off, 2); /* v_regs base */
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
                    emit_lw_phys(ctx, 31, call_vregs_off, 2); /* v_regs base */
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
                case 0x8E: { /* ADDR_OF: sync the source slot, return &v_regs[rs] */
                    const uint8_t rs_byte = an->decoded.operand_reg[0];
                    const uint16_t sv = in->operand[0];
                    if (sv == ESPB_JIT_IR_NO_VALUE) { ok = false; break; }
                    ssa_vregs_base(ctx, sc);
                    const uint8_t ps_lo = ssa_read_lo(ctx, sc, sv, 5);
                    emit_sw_phys(ctx, ps_lo, (int16_t)(rs_byte * 8u), 31);
                    if (sc->intervals[sv].width == 64u) {
                        const uint8_t ps_hi = ssa_read_hi(ctx, sc, sv, 6);
                        emit_sw_phys(ctx, ps_hi, (int16_t)(rs_byte * 8u + 4u), 31);
                    } else {
                        emit_sw_phys(ctx, 0, (int16_t)(rs_byte * 8u + 4u), 31);
                    }
                    /* From here the value's canonical home is v_regs[rs]:
                       callees may write through the pointer, so later reads
                       reload the slot instead of a cached register. */
                    sc->vregs_resident[sv] = (uint8_t)(rs_byte + 1u);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                        if ((int16_t)(rs_byte * 8u) >= -2048 &&
                            rs_byte * 8u <= 2047u) {
                            emit_addi_phys(ctx, pd, 31, (int16_t)(rs_byte * 8u));
                        } else {
                            ssa_emit_li32(ctx, 7, (int32_t)(rs_byte * 8u));
                            emit_add_phys(ctx, pd, 31, 7);
                        }
                        ssa_commit_lo(ctx, sc, in->result, pd);
                    }
                    break;
                }
                case 0x1E: { /* LD_GLOBAL Rd(u8), global_idx(u16) */
                    const uint8_t rd_byte = an->decoded.result_reg[0];
                    uint16_t global_idx;
                    memcpy(&global_idx, opc_bytes + 2, sizeof(global_idx));
                    const EspbModule *cmod = instance->module;
                    const EspbGlobalDesc *cg =
                        (cmod && global_idx < cmod->num_globals)
                            ? &cmod->globals[global_idx] : NULL;
                    if (cg &&
                        riscv_ssa_emit_global_addr(ctx, instance, cg, global_idx,
                                                   call_inst_off)) {
                        /* Inline path: address in x5, loaded/stored directly
                           from SSA physical registers; no v_regs, no helper. */
                        const bool ptr_addr = (cg->type == ESPB_TYPE_PTR &&
                                               cg->init_kind == ESPB_INIT_KIND_DATA_OFFSET);
                        const uint8_t gsz = ptr_addr ? 4u : riscv_ssa_global_size(cg->type);
                        if (in->result != ESPB_JIT_IR_NO_VALUE) {
                            const bool w64 =
                                (sc->intervals[in->result].width == 64u);
                            const bool lo_spill =
                                (sc->physical_lo[in->result] == ESPB_JIT_SSA_NO_PHYS);
                            const uint8_t t_lo = lo_spill ? 6u : sc->physical_lo[in->result];
                            if (ptr_addr) {
                                /* PTR over a data section resolves to the
                                   address itself, not to a loaded value. */
                                if (t_lo != 5u) emit_addi_phys(ctx, t_lo, 5, 0);
                            } else {
                                switch (gsz) {
                                    case 1u: emit_lbu_phys(ctx, t_lo, 0, 5); break;
                                    case 2u: emit_lhu_phys(ctx, t_lo, 0, 5); break;
                                    default: emit_lw_phys(ctx, t_lo, 0, 5); break;
                                }
                            }
                            if (w64) {
                                const uint8_t t_hi = lo_spill ? 7u : sc->physical_hi[in->result];
                                if (!ptr_addr && gsz == 8u) {
                                    emit_lw_phys(ctx, t_hi, 4, 5);
                                } else {
                                    emit_addi_phys(ctx, t_hi, 0, 0);
                                }
                                ssa_commit_hi(ctx, sc, in->result, t_hi);
                            }
                            ssa_commit_lo(ctx, sc, in->result, t_lo);
                        }
                        break;
                    }
                    uint16_t num_regs_allocated = body->header.num_virtual_regs;
                    if (num_regs_allocated == 0u || num_regs_allocated > 256u) {
                        num_regs_allocated = 256u;
                    }
                    if ((uint16_t)(max_reg_used + 1u) > num_regs_allocated) {
                        num_regs_allocated = (uint16_t)(max_reg_used + 1u);
                    }
                    if (num_regs_allocated < 24u) num_regs_allocated = 24u;
                    emit_lw_phys(ctx, 31, call_vregs_off, 2); /* v_regs base */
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
                case 0x1F: { /* ST_GLOBAL global_idx(u16), Rs(u8) */
                    const uint8_t rs_byte = an->decoded.operand_reg[0];
                    uint16_t global_idx;
                    memcpy(&global_idx, opc_bytes + 1, sizeof(global_idx));
                    const uint16_t sv = in->operand[0];
                    const EspbModule *cmod = instance->module;
                    const EspbGlobalDesc *cg =
                        (cmod && global_idx < cmod->num_globals)
                            ? &cmod->globals[global_idx] : NULL;
                    if (cg && cg->mutability &&
                        riscv_ssa_emit_global_addr(ctx, instance, cg, global_idx,
                                                   call_inst_off)) {
                        /* Inline path: address in x5, source read from its
                           SSA home (scratch x7 when spilled); stores only the
                           global's declared width. */
                        const uint8_t gsz = riscv_ssa_global_size(cg->type);
                        const uint8_t s_lo = ssa_read_lo(ctx, sc, sv, 7);
                        switch (gsz) {
                            case 1u: emit_sb_phys(ctx, s_lo, 0, 5); break;
                            case 2u: emit_sh_phys(ctx, s_lo, 0, 5); break;
                            case 4u: emit_sw_phys(ctx, s_lo, 0, 5); break;
                            default: {
                                emit_sw_phys(ctx, s_lo, 0, 5);
                                const uint8_t s_hi = (sc->intervals[sv].width == 64u)
                                    ? ssa_read_hi(ctx, sc, sv, 11) : 0u;
                                emit_sw_phys(ctx, s_hi, 4, 5);
                                break;
                            }
                        }
                        break;
                    }
                    emit_lw_phys(ctx, 31, call_vregs_off, 2); /* v_regs base */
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
                    emit_lw_phys(ctx, 10, call_inst_off, 2);
                    ssa_emit_li32(ctx, 11, (int32_t)global_idx);
                    emit_addi_phys(ctx, 12, 31, 0);
                    ssa_emit_li32(ctx, 13, (int32_t)num_regs_allocated);
                    ssa_emit_li32(ctx, 14, (int32_t)rs_byte);
                    emit_call_helper(ctx, (uintptr_t)&espb_jit_st_global);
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
                    } else if (sc->physical_lo[in->operand[1]] == ESPB_JIT_SSA_NO_PHYS) {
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
                        const bool op0_spill = (sc->physical_lo[in->operand[0]] == ESPB_JIT_SSA_NO_PHYS);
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
                        (sc->physical_lo[in->result] == ESPB_JIT_SSA_NO_PHYS) ||
                        (sc->physical_lo[in->operand[0]] == ESPB_JIT_SSA_NO_PHYS) ||
                        (sc->physical_lo[in->operand[1]] == ESPB_JIT_SSA_NO_PHYS);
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
                        (sc->physical_lo[in->operand[0]] == ESPB_JIT_SSA_NO_PHYS);
                    const bool op1_spill =
                        (sc->physical_lo[in->operand[1]] == ESPB_JIT_SSA_NO_PHYS);
                    const bool res_spill =
                        (sc->physical_lo[in->result] == ESPB_JIT_SSA_NO_PHYS);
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
                    if (sc->physical_lo[in->operand[0]] == ESPB_JIT_SSA_NO_PHYS) {
                        const int16_t s0 = (int16_t)(sc->spill_slots[in->operand[0]] * 8u);
                        emit_lw_phys(ctx, 5, s0, 2);
                        emit_lw_phys(ctx, 6, (int16_t)(s0 + 4), 2);
                    } else {
                        emit_addi_phys(ctx, 5, sc->physical_lo[in->operand[0]], 0);
                        emit_addi_phys(ctx, 6, sc->physical_hi[in->operand[0]], 0);
                    }
                    if (sc->physical_lo[in->operand[1]] == ESPB_JIT_SSA_NO_PHYS) {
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

                    /* GE32: includes sh == 32, for which (sh-32) is zero. */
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

                    /* LT32: sh is known non-zero from the first branch. */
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

                    const uint32_t lt32_off = j1_off + 4u;
                    const uint32_t end_off = (uint32_t)ctx->offset;
                    const int32_t brz_rel = (int32_t)(end_off - brz_off);
                    const int32_t brlt_rel = (int32_t)(lt32_off - brlt_off);
                    if (brz_rel >= 4096 || brlt_rel >= 4096) {
                        ok = false;
                        break;
                    }
                    uint32_t ins = encode_branch_instr(0b000, 7, 0, (int16_t)brz_rel);
                    memcpy(ctx->buffer + brz_off, &ins, sizeof(ins));
                    ins = encode_branch_instr(0b110, 7, 10, (int16_t)brlt_rel);
                    memcpy(ctx->buffer + brlt_off, &ins, sizeof(ins));
                    ins = encode_jal_instr(0, (int32_t)(end_off - j1_off));
                    memcpy(ctx->buffer + j1_off, &ins, sizeof(ins));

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
                        (sc->physical_lo[in->result] == ESPB_JIT_SSA_NO_PHYS) ||
                        (sc->physical_lo[in->operand[0]] == ESPB_JIT_SSA_NO_PHYS) ||
                        (sc->physical_lo[in->operand[1]] == ESPB_JIT_SSA_NO_PHYS);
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
                        (sc->physical_lo[in->operand[0]] == ESPB_JIT_SSA_NO_PHYS);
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
                case 0x7B: { /* STORE.BOOL: normalize to 0/1, store a byte */
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base = ssa_read_lo(ctx, sc, in->operand[1], 5);
                    const uint8_t val = ssa_read_lo(ctx, sc, in->operand[0], 6);
                    emit_sltu_phys(ctx, val, 0u, val); /* SNEZ: val = (val != 0) */
                    ssa_emit_mem_store(ctx, 0u, val, base, off);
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
                    const uint16_t cv0 = in->operand[0], cv1 = in->operand[1];
                    const uint8_t ck0 = (cv0 < value_count) ? sc->const_kind[cv0] : 0u;
                    const uint8_t ck1 = (cv1 == cv0) ? ck0 : ((cv1 < value_count) ? sc->const_kind[cv1] : 0u);
                    const uint8_t p1 = ssa_read_lo(ctx, sc, cv0, 5);
                    const uint8_t p2 = (cv1 == cv0) ? p1 : ssa_read_lo(ctx, sc, cv1, 6);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    switch (op) {
                        case 0xC0:
                            if (ck1 == 1u) { ssa_emit_sltiu(ctx, pd, p1, 1); break; }
                            if (ck0 == 1u) { ssa_emit_sltiu(ctx, pd, p2, 1); break; }
                            ssa_emit_xor(ctx, 7, p1, p2); ssa_emit_sltiu(ctx, pd, 7, 1); break;
                        case 0xC1:
                            if (ck1 == 1u) { emit_sltu_phys(ctx, pd, 0u, p1); break; }
                            if (ck0 == 1u) { emit_sltu_phys(ctx, pd, 0u, p2); break; }
                            ssa_emit_xor(ctx, 7, p1, p2); emit_sltu_phys(ctx, pd, 0u, 7u); break;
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
                case 0xD7: case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: {
                    /* ATOMIC.RMW.*.I32: helper(ptr, val) -> old in a0. */
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    const uint8_t pv = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 11, pv, 0);
                    switch (op) {
                        case 0xD7: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_add_4); break;
                        case 0xD8: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_sub_4); break;
                        case 0xD9: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_and_4); break;
                        case 0xDA: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_or_4); break;
                        case 0xDB: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_xor_4); break;
                        default: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_xchg_4); break;
                    }
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xDE: { /* ATOMIC.LOAD.I32: helper(ptr) -> value in a0 */
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    emit_call_helper(ctx, (uintptr_t)&jit_atomic_load_4);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xDF: { /* ATOMIC.STORE.I32: helper(ptr, val) */
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    const uint8_t pv = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 11, pv, 0);
                    emit_call_helper(ctx, (uintptr_t)&jit_atomic_store_4);
                    break;
                }
                case 0xEE: { /* ATOMIC.FENCE: fence iorw, iorw */
                    emit_instr(ctx, 0x0FF0000Fu);
                    break;
                }
                case 0xDD: case 0xF6: {
                    /* ATOMIC.RMW.CMPXCHG: helper(ptr, exp..., des...) -> old in
                       a0 (lo) and a1 (hi, I64 only). The success flag (old ==
                       expected) is written back into the expected register. */
                    const bool cx64 = (op == 0xF6u);
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    const uint8_t pe_lo = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 11, pe_lo, 0);
                    if (cx64) {
                        const uint8_t pe_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                        emit_addi_phys(ctx, 12, pe_hi, 0);
                        const uint8_t pv_lo = ssa_read_lo(ctx, sc, in->operand[2], 7);
                        emit_addi_phys(ctx, 13, pv_lo, 0);
                        const uint8_t pv_hi = ssa_read_hi(ctx, sc, in->operand[2], 7);
                        emit_addi_phys(ctx, 14, pv_hi, 0);
                    } else {
                        const uint8_t pv = ssa_read_lo(ctx, sc, in->operand[2], 7);
                        emit_addi_phys(ctx, 12, pv, 0);
                    }
                    emit_call_helper(ctx, (uintptr_t)(cx64 ? (const void *)&jit_atomic_cmpxchg_8 : (const void *)&jit_atomic_cmpxchg_4));
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    if (cx64) {
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                        if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    /* success = (old == expected) -> expected register */
                    const uint8_t pe_now = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    ssa_emit_xor(ctx, 7, 10, pe_now);
                    const uint8_t px = ssa_dest_lo(sc, in->operand[1], 6);
                    ssa_emit_sltiu(ctx, px, 7, 1);
                    ssa_commit_lo(ctx, sc, in->operand[1], px);
                    if (cx64) {
                        const uint8_t px_hi = ssa_dest_hi(sc, in->operand[1], 6);
                        emit_addi_phys(ctx, px_hi, 0, 0);
                        ssa_commit_hi(ctx, sc, in->operand[1], px_hi);
                    }
                    break;
                }
                case 0xEC: { /* ATOMIC.LOAD.I64: helper(ptr) -> value in a0:a1 */
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    emit_call_helper(ctx, (uintptr_t)&jit_atomic_load_8);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                    if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0xED: { /* ATOMIC.STORE.I64: helper(ptr, val_lo, val_hi) */
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    const uint8_t pv_lo = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 11, pv_lo, 0);
                    const uint8_t pv_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 12, pv_hi, 0);
                    emit_call_helper(ctx, (uintptr_t)&jit_atomic_store_8);
                    break;
                }
                case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: {
                    /* ATOMIC.RMW.*.I64: helper(ptr, val_lo, val_hi) -> old in a0:a1 */
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    const uint8_t pv_lo = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 11, pv_lo, 0);
                    const uint8_t pv_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 12, pv_hi, 0);
                    switch (op) {
                        case 0xF0: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_add_8); break;
                        case 0xF1: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_sub_8); break;
                        case 0xF2: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_and_8); break;
                        case 0xF3: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_or_8); break;
                        case 0xF4: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_xor_8); break;
                        default: emit_call_helper(ctx, (uintptr_t)&jit_atomic_rmw_xchg_8); break;
                    }
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                    if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x1A: { /* LDC.F32.IMM: materialize the bit pattern */
                    uint32_t f32_bits;
                    memcpy(&f32_bits, opc_bytes + 2, sizeof(f32_bits));
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    ssa_emit_li32(ctx, pd, (int32_t)f32_bits);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x1B: { /* LDC.F64.IMM: materialize both words */
                    uint32_t lo_word, hi_word;
                    memcpy(&lo_word, opc_bytes + 2, sizeof(lo_word));
                    memcpy(&hi_word, opc_bytes + 6, sizeof(hi_word));
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    ssa_emit_li32(ctx, pd_lo, (int32_t)lo_word);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                    ssa_emit_li32(ctx, pd_hi, (int32_t)hi_word);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x1D: { /* LD_GLOBAL_ADDR Rd(u8), symbol_idx(u16) */
                    uint16_t ga_symbol_idx;
                    memcpy(&ga_symbol_idx, opc_bytes + 2, sizeof(ga_symbol_idx));
                    const EspbModule *ga_mod = instance->module;
                    bool ga_inline = false;
                    if (ga_symbol_idx & 0x8000u) {
                        /* Function pointer: the map was resolved at parse
                           time, so the data offset is baked in here. */
                        const uint32_t ga_func_idx = (uint32_t)(ga_symbol_idx & 0x7FFFu);
                        if (ga_mod && ga_mod->func_ptr_map_by_index &&
                            ga_func_idx < ga_mod->func_ptr_map_by_index_size &&
                            ga_mod->func_ptr_map_by_index[ga_func_idx] != UINT32_MAX) {
                            const uint32_t ga_dso =
                                ga_mod->func_ptr_map_by_index[ga_func_idx];
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            emit_lw_phys(ctx, 5,
                                         (int16_t)offsetof(EspbInstance, memory_data), 10);
                            if (ga_dso != 0u) {
                                if (ga_dso <= 2047u) {
                                    emit_addi_phys(ctx, 5, 5, (int16_t)ga_dso);
                                } else {
                                    ssa_emit_li32(ctx, 6, (int32_t)ga_dso);
                                    emit_add_phys(ctx, 5, 5, 6);
                                }
                            }
                            ga_inline = true;
                        }
                    } else if (ga_mod && ga_symbol_idx < ga_mod->num_globals) {
                        ga_inline = riscv_ssa_emit_global_addr(
                            ctx, instance, &ga_mod->globals[ga_symbol_idx],
                            ga_symbol_idx, call_inst_off);
                    }
                    if (ga_inline) {
                        if (in->result != ESPB_JIT_IR_NO_VALUE) {
                            const uint8_t ga_t =
                                (sc->physical_lo[in->result] == ESPB_JIT_SSA_NO_PHYS)
                                    ? 6u : sc->physical_lo[in->result];
                            if (ga_t != 5u) emit_addi_phys(ctx, ga_t, 5, 0);
                            ssa_commit_lo(ctx, sc, in->result, ga_t);
                        }
                        break;
                    }
                    const uint8_t ga_rd = an->decoded.result_reg[0];
                    uint16_t ga_num_regs = body->header.num_virtual_regs;
                    if (ga_num_regs == 0u || ga_num_regs > 256u) ga_num_regs = 256u;
                    if ((uint16_t)(max_reg_used + 1u) > ga_num_regs)
                        ga_num_regs = (uint16_t)(max_reg_used + 1u);
                    if (ga_num_regs < 24u) ga_num_regs = 24u;
                    emit_lw_phys(ctx, 31, call_vregs_off, 2); /* v_regs base */
                    emit_lw_phys(ctx, 10, call_inst_off, 2);
                    ssa_emit_li32(ctx, 11, (int32_t)ga_symbol_idx);
                    emit_addi_phys(ctx, 12, 31, 0);
                    ssa_emit_li32(ctx, 13, (int32_t)ga_num_regs);
                    ssa_emit_li32(ctx, 14, (int32_t)ga_rd);
                    emit_call_helper(ctx, (uintptr_t)&espb_jit_ld_global_addr);
                    emit_lw_phys(ctx, 31, call_vregs_off, 2);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                        emit_lw_phys(ctx, pd, (int16_t)(ga_rd * 8u), 31);
                        ssa_commit_lo(ctx, sc, in->result, pd);
                    }
                    break;
                }
                case 0x09: { /* CALL_IMPORT: stage args into v_regs, call helper */
                    uint16_t ci_import_idx;
                    memcpy(&ci_import_idx, opc_bytes + 1, sizeof(ci_import_idx));
                    const bool ci_variadic = (an->offset + 3u < body->code_size &&
                                              body->code[an->offset + 3u] == 0xAAu);
                    const uint8_t ci_args = an->decoded.operand_count;
                    emit_lw_phys(ctx, 31, call_vregs_off, 2); /* v_regs base */
                    for (uint8_t ai = 0; ai < ci_args; ++ai) {
                        const uint16_t av = in->operand[ai];
                        const uint8_t plo = ssa_read_lo(ctx, sc, av, 5);
                        emit_sw_phys(ctx, plo, (int16_t)(ai * 8u), 31);
                        if (sc->intervals[av].width == 64u) {
                            const uint8_t phi_w = ssa_read_hi(ctx, sc, av, 6);
                            emit_sw_phys(ctx, phi_w, (int16_t)(ai * 8u + 4u), 31);
                        } else {
                            emit_sw_phys(ctx, 0, (int16_t)(ai * 8u + 4u), 31);
                        }
                    }
                    uint16_t ci_num_regs = body->header.num_virtual_regs;
                    if (ci_num_regs == 0u || ci_num_regs > 256u) ci_num_regs = 256u;
                    if ((uint16_t)(max_reg_used + 1u) > ci_num_regs)
                        ci_num_regs = (uint16_t)(max_reg_used + 1u);
                    if (ci_num_regs < 24u) ci_num_regs = 24u;
                    emit_lw_phys(ctx, 10, call_inst_off, 2);
                    if (ci_variadic) {
                        emit_addi_phys(ctx, 2, 2, -16);
                        const uint8_t tail_args = body->code[an->offset + 4u];
                        for (uint8_t w = 0; w < 4u; ++w) {
                            uint32_t packed = 0u;
                            for (uint8_t b = 0; b < 4u; ++b) {
                                const uint8_t ti = (uint8_t)(w * 4u + b);
                                if (ti < tail_args && ti < 16u) {
                                    packed |=
                                        (uint32_t)body->code[an->offset + 5u + ti] <<
                                        (8u * b);
                                }
                            }
                            ssa_emit_li32(ctx, 5, (int32_t)packed);
                            emit_sw_phys(ctx, 5, (int16_t)(w * 4u), 2);
                        }
                        emit_addi_phys(ctx, 16, 2, 0);
                    } else {
                        emit_addi_phys(ctx, 16, 0, 0);
                    }
                    ssa_emit_li32(ctx, 11, (int32_t)ci_import_idx);
                    emit_addi_phys(ctx, 12, 31, 0);
                    ssa_emit_li32(ctx, 13, (int32_t)ci_num_regs);
                    emit_addi_phys(ctx, 14, 0, ci_variadic ? 1 : 0);
                    emit_addi_phys(ctx, 15, 0, (int16_t)ci_args);
                    emit_call_helper(ctx, (uintptr_t)&espb_jit_call_import);
                    if (ci_variadic) emit_addi_phys(ctx, 2, 2, 16);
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
                case 0x0B: case 0x0D: { /* CALL_INDIRECT[_PTR] via helper */
                    uint16_t cib_type_idx;
                    memcpy(&cib_type_idx, opc_bytes + 2, sizeof(cib_type_idx));
                    const uint8_t cib_func_reg = an->decoded.operand_reg[0];
                    const uint8_t cib_args = (uint8_t)(an->decoded.operand_count - 1u);
                    emit_lw_phys(ctx, 31, call_vregs_off, 2); /* v_regs base */
                    for (uint8_t ai = 0; ai < cib_args; ++ai) {
                        const uint16_t av = in->operand[ai + 1u];
                        /* Store each argument into the v_regs slot the helper
                         * reads: arg i lives at slot i with slot == func_reg
                         * skipped (same skip as the helper's src_reg walk). */
                        const uint8_t cib_slot = an->decoded.operand_reg[ai + 1u];
                        const uint8_t plo = ssa_read_lo(ctx, sc, av, 5);
                        emit_sw_phys(ctx, plo, (int16_t)(cib_slot * 8u), 31);
                        if (sc->intervals[av].width == 64u) {
                            const uint8_t phi_w = ssa_read_hi(ctx, sc, av, 6);
                            emit_sw_phys(ctx, phi_w, (int16_t)(cib_slot * 8u + 4u), 31);
                        } else {
                            emit_sw_phys(ctx, 0, (int16_t)(cib_slot * 8u + 4u), 31);
                        }
                    }
                    const uint8_t pf_val = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 12, pf_val, 0);
                    uint16_t cib_num_regs = body->header.num_virtual_regs;
                    if (cib_num_regs == 0u || cib_num_regs > 256u) cib_num_regs = 256u;
                    if ((uint16_t)(max_reg_used + 1u) > cib_num_regs)
                        cib_num_regs = (uint16_t)(max_reg_used + 1u);
                    if (cib_num_regs < 24u) cib_num_regs = 24u;
                    emit_lw_phys(ctx, 10, call_inst_off, 2);
                    emit_addi_phys(ctx, 11, 12, 0);
                    ssa_emit_li32(ctx, 12, (int32_t)cib_type_idx);
                    emit_addi_phys(ctx, 13, 31, 0);
                    ssa_emit_li32(ctx, 14, (int32_t)cib_num_regs);
                    ssa_emit_li32(ctx, 15, (int32_t)cib_func_reg);
                    emit_call_helper(ctx, (uintptr_t)(op == 0x0Bu ?
                        (const void *)&espb_jit_call_indirect :
                        (const void *)&espb_jit_call_indirect_ptr));
                    /* x31/t6 is caller-saved: the C helper may clobber it. */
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
                case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: {
                    /* F32 binary ops: raw bit patterns in a0/a1, result in a0 */
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    const uint8_t pb = ssa_read_lo(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 11, pb, 0);
                    switch (op) {
                        case 0x60: emit_call_helper(ctx, (uintptr_t)&jit_helper_fadd_f32_bits); break;
                        case 0x61: emit_call_helper(ctx, (uintptr_t)&jit_helper_fsub_f32_bits); break;
                        case 0x62: emit_call_helper(ctx, (uintptr_t)&jit_helper_fmul_f32_bits); break;
                        case 0x63: emit_call_helper(ctx, (uintptr_t)&jit_helper_fdiv_f32_bits); break;
                        case 0x64: emit_call_helper(ctx, (uintptr_t)&jit_helper_fmin_f32_bits); break;
                        default: emit_call_helper(ctx, (uintptr_t)&jit_helper_fmax_f32_bits); break;
                    }
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x66: case 0x6E: { /* ABS: clear the sign bit inline */
                    if (op == 0x66u) {
                        const uint8_t ps = ssa_read_lo(ctx, sc, in->operand[0], 5);
                        const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                        if (pd != ps) emit_addi_phys(ctx, pd, ps, 0);
                        emit_slli_phys(ctx, pd, pd, 1);
                        emit_srli_phys(ctx, pd, pd, 1);
                        ssa_commit_lo(ctx, sc, in->result, pd);
                    } else {
                        const uint8_t ps = ssa_read_lo(ctx, sc, in->operand[0], 5);
                        const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                        if (pd != ps) emit_addi_phys(ctx, pd, ps, 0);
                        ssa_commit_lo(ctx, sc, in->result, pd);
                        const uint8_t ps_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 7);
                        if (pd_hi != ps_hi) emit_addi_phys(ctx, pd_hi, ps_hi, 0);
                        emit_slli_phys(ctx, pd_hi, pd_hi, 1);
                        emit_srli_phys(ctx, pd_hi, pd_hi, 1);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0x67: { /* SQRT.F32 via helper */
                    const uint8_t ps = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, ps, 0);
                    emit_call_helper(ctx, (uintptr_t)&jit_helper_fsqrt_f32_bits);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: {
                    /* F64 binary ops: pairs in a0:a1 / a2:a3, result in a0:a1 */
                    const uint8_t pa_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa_lo, 0);
                    const uint8_t pa_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    emit_addi_phys(ctx, 11, pa_hi, 0);
                    const uint8_t pb_lo = ssa_read_lo(ctx, sc, in->operand[1], 5);
                    emit_addi_phys(ctx, 12, pb_lo, 0);
                    const uint8_t pb_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 13, pb_hi, 0);
                    switch (op) {
                        case 0x68: emit_call_helper(ctx, (uintptr_t)&jit_helper_add_f64); break;
                        case 0x69: emit_call_helper(ctx, (uintptr_t)&jit_helper_sub_f64); break;
                        case 0x6A: emit_call_helper(ctx, (uintptr_t)&jit_helper_mul_f64); break;
                        case 0x6B: emit_call_helper(ctx, (uintptr_t)&jit_helper_div_f64); break;
                        case 0x6C: emit_call_helper(ctx, (uintptr_t)&jit_helper_fmin_f64_bits); break;
                        default: emit_call_helper(ctx, (uintptr_t)&jit_helper_fmax_f64_bits); break;
                    }
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                    if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x6F: { /* SQRT.F64 via helper */
                    const uint8_t ps_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, ps_lo, 0);
                    const uint8_t ps_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    emit_addi_phys(ctx, 11, ps_hi, 0);
                    emit_call_helper(ctx, (uintptr_t)&jit_helper_fsqrt_f64_bits);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                    if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x78: case 0x7A: { /* STORE.F32/PTR: single word, inline */
                    int16_t st_off;
                    memcpy(&st_off, opc_bytes + 3, sizeof(st_off));
                    const uint8_t paddr = ssa_read_lo(ctx, sc, in->operand[1], 5);
                    const uint8_t pval = ssa_read_lo(ctx, sc, in->operand[0], 6);
                    if (st_off >= -2048 && st_off < 2048) {
                        emit_sw_phys(ctx, pval, st_off, paddr);
                    } else {
                        const int32_t st_hi = ((int32_t)st_off + 0x800) & 0xFFFFF000;
                        emit_lui_phys(ctx, 10, (uint32_t)st_hi);
                        const int16_t st_lo = (int16_t)((int32_t)st_off - st_hi);
                        if (st_lo != 0) emit_addi_phys(ctx, 10, 10, st_lo);
                        emit_add_phys(ctx, 10, paddr, 10);
                        emit_sw_phys(ctx, pval, 0, 10);
                    }
                    break;
                }
                case 0x79: { /* STORE.F64: two words, inline */
                    int16_t st_off;
                    memcpy(&st_off, opc_bytes + 3, sizeof(st_off));
                    const uint8_t paddr = ssa_read_lo(ctx, sc, in->operand[1], 5);
                    const uint8_t pval_lo = ssa_read_lo(ctx, sc, in->operand[0], 6);
                    const uint8_t pval_hi = ssa_read_hi(ctx, sc, in->operand[0], 7);
                    if (st_off >= -2044 && st_off < 2044) {
                        emit_sw_phys(ctx, pval_lo, st_off, paddr);
                        emit_sw_phys(ctx, pval_hi, (int16_t)(st_off + 4), paddr);
                    } else {
                        const int32_t st_hi = ((int32_t)st_off + 0x800) & 0xFFFFF000;
                        emit_lui_phys(ctx, 10, (uint32_t)st_hi);
                        const int16_t st_lo = (int16_t)((int32_t)st_off - st_hi);
                        if (st_lo != 0) emit_addi_phys(ctx, 10, 10, st_lo);
                        emit_add_phys(ctx, 10, paddr, 10);
                        emit_sw_phys(ctx, pval_lo, 0, 10);
                        emit_sw_phys(ctx, pval_hi, 4, 10);
                    }
                    break;
                }
                case 0x86: case 0x87: { /* LOAD.F32/F64: inline */
                    int16_t ld_off;
                    memcpy(&ld_off, opc_bytes + 3, sizeof(ld_off));
                    const uint8_t paddr = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    const bool ld_pair = (op == 0x87u);
                    const bool ld_fits = ld_pair
                        ? (ld_off >= -2044 && ld_off < 2044)
                        : (ld_off >= -2048 && ld_off < 2048);
                    uint8_t ld_base = paddr;
                    int16_t ld_use = ld_off;
                    if (!ld_fits) {
                        const int32_t ld_hi = ((int32_t)ld_off + 0x800) & 0xFFFFF000;
                        emit_lui_phys(ctx, 10, (uint32_t)ld_hi);
                        const int16_t ld_lo = (int16_t)((int32_t)ld_off - ld_hi);
                        if (ld_lo != 0) emit_addi_phys(ctx, 10, 10, ld_lo);
                        emit_add_phys(ctx, 10, paddr, 10);
                        ld_base = 10;
                        ld_use = 0;
                    }
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 6);
                    if (ld_pair) {
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 7);
                        if (pd == ld_base && pd_hi != ld_base) {
                            /* lo load would clobber the address register: load hi word first */
                            emit_lw_phys(ctx, pd_hi, (int16_t)(ld_use + 4), ld_base);
                            ssa_commit_hi(ctx, sc, in->result, pd_hi);
                            emit_lw_phys(ctx, pd, ld_use, ld_base);
                            ssa_commit_lo(ctx, sc, in->result, pd);
                        } else {
                            emit_lw_phys(ctx, pd, ld_use, ld_base);
                            ssa_commit_lo(ctx, sc, in->result, pd);
                            emit_lw_phys(ctx, pd_hi, (int16_t)(ld_use + 4), ld_base);
                            ssa_commit_hi(ctx, sc, in->result, pd_hi);
                        }
                    } else {
                        emit_lw_phys(ctx, pd, ld_use, ld_base);
                        ssa_commit_lo(ctx, sc, in->result, pd);
                    }
                    break;
                }
                case 0xA4: case 0xA5: case 0xA6: case 0xAA: case 0xAC: case 0xAE:
                case 0xB2: { /* float/int conversions via soft-float helpers */
                    const bool cvt_src64 = (op == 0xA4u || op == 0xACu);
                    const uint8_t ps_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, ps_lo, 0);
                    if (cvt_src64) {
                        const uint8_t ps_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                        emit_addi_phys(ctx, 11, ps_hi, 0);
                    }
                    switch (op) {
                        case 0xA4: emit_call_helper(ctx, (uintptr_t)&jit_helper_fpround_f64_to_f32_bits); break;
                        case 0xA5: emit_call_helper(ctx, (uintptr_t)&jit_helper_fpromote_f32_to_f64_bits); break;
                        case 0xA6: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_f32_u32); break;
                        case 0xAA: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_f32_i32); break;
                        case 0xAC: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_f64_i32); break;
                        case 0xAE: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_u32_f32_bits); break;
                        default: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_i32_f32_bits); break;
                    }
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    if (op == 0xA5u) {
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                        if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0xB1: { /* I64 -> F64 via helper, f64 bits in a0/a1 */
                    const uint8_t ps_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, ps_lo, 0);
                    const uint8_t ps_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    emit_addi_phys(ctx, 11, ps_hi, 0);
                    emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_i64_f64_bits);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                    if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0xA7: case 0xA8: case 0xA9: case 0xAB: case 0xAD: case 0xAF:
                case 0xB0: case 0xB3: case 0xB4: case 0xB5: {
                    /* remaining float/int conversions via helpers */
                    const bool cvt_src64 =
                        (op == 0xA8u || op == 0xA9u || op == 0xADu ||
                         op == 0xB0u || op == 0xB4u || op == 0xB5u);
                    const bool cvt_dst64 =
                        (op == 0xA7u || op == 0xA9u || op == 0xABu ||
                         op == 0xADu || op == 0xAFu || op == 0xB3u ||
                         op == 0xB5u);
                    const uint8_t ps_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, ps_lo, 0);
                    if (cvt_src64) {
                        const uint8_t ps_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                        emit_addi_phys(ctx, 11, ps_hi, 0);
                    }
                    switch (op) {
                        case 0xA7: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_f32_u64); break;
                        case 0xA8: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_f64_u32); break;
                        case 0xA9: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_f64_u64); break;
                        case 0xAB: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_f32_i64); break;
                        case 0xAD: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_f64_i64); break;
                        case 0xAF: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_u32_f64_bits); break;
                        case 0xB0: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_u64_f32_bits); break;
                        case 0xB3: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_i32_f64_bits); break;
                        case 0xB4: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_i64_f32_bits); break;
                        default: emit_call_helper(ctx, (uintptr_t)&jit_helper_cvt_i64_f64_bits); break;
                    }
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, 5);
                    if (pd_lo != 10u) emit_addi_phys(ctx, pd_lo, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    if (cvt_dst64) {
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, 6);
                        if (pd_hi != 11u) emit_addi_phys(ctx, pd_hi, 11, 0);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0xCC: case 0xCD: case 0xCE: case 0xCF:
                case 0xD0: case 0xD1: case 0xD2: case 0xD3:
                { /* CMP.I64 via helper, result 0/1 */
                    const uint8_t pa_lo = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa_lo, 0);
                    const uint8_t pa_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                    emit_addi_phys(ctx, 11, pa_hi, 0);
                    const uint8_t pb_lo = ssa_read_lo(ctx, sc, in->operand[1], 5);
                    emit_addi_phys(ctx, 12, pb_lo, 0);
                    const uint8_t pb_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                    emit_addi_phys(ctx, 13, pb_hi, 0);
                    uintptr_t cmp_helper;
                    switch (op) {
                        case 0xCC: cmp_helper = (uintptr_t)&jit_helper_cmp_lts_i64; break;
                        case 0xCD: cmp_helper = (uintptr_t)&jit_helper_cmp_gt_i64; break;
                        case 0xCE: cmp_helper = (uintptr_t)&jit_helper_cmp_le_i64; break;
                        case 0xCF: cmp_helper = (uintptr_t)&jit_helper_cmp_ge_i64; break;
                        case 0xD0: cmp_helper = (uintptr_t)&jit_helper_cmp_ltu_i64; break;
                        case 0xD1: cmp_helper = (uintptr_t)&jit_helper_cmp_gtu_i64; break;
                        case 0xD2: cmp_helper = (uintptr_t)&jit_helper_cmp_leu_i64; break;
                        default: cmp_helper = (uintptr_t)&jit_helper_cmp_geu_i64; break;
                    }
                    emit_call_helper(ctx, cmp_helper);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
                case 0xE6: case 0xE7: case 0xE8: case 0xE9: case 0xEA: case 0xEB: {
                    /* F32/F64 comparisons via helpers, result 0/1 in a0 */
                    const bool cmp64 = (op >= 0xE6u);
                    const uint8_t pa = ssa_read_lo(ctx, sc, in->operand[0], 5);
                    emit_addi_phys(ctx, 10, pa, 0);
                    if (!cmp64) {
                        const uint8_t pb = ssa_read_lo(ctx, sc, in->operand[1], 6);
                        emit_addi_phys(ctx, 11, pb, 0);
                    } else {
                        const uint8_t pa_hi = ssa_read_hi(ctx, sc, in->operand[0], 6);
                        emit_addi_phys(ctx, 11, pa_hi, 0);
                        const uint8_t pb_lo = ssa_read_lo(ctx, sc, in->operand[1], 5);
                        emit_addi_phys(ctx, 12, pb_lo, 0);
                        const uint8_t pb_hi = ssa_read_hi(ctx, sc, in->operand[1], 6);
                        emit_addi_phys(ctx, 13, pb_hi, 0);
                    }
                    switch (op) {
                        case 0xE0: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_eq_f32); break;
                        case 0xE1: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_ne_f32); break;
                        case 0xE2: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_lt_f32); break;
                        case 0xE3: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_gt_f32); break;
                        case 0xE4: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_le_f32); break;
                        case 0xE5: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_ge_f32); break;
                        case 0xE6: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_eq_f64); break;
                        case 0xE7: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_ne_f64); break;
                        case 0xE8: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_lt_f64); break;
                        case 0xE9: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_gt_f64); break;
                        case 0xEA: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_le_f64); break;
                        default: emit_call_helper(ctx, (uintptr_t)&jit_helper_cmp_ge_f64); break;
                    }
                    const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                    if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xFC: { /* PREFIX: extended ops via helpers */
                    const uint8_t fc_sub = body->code[an->offset + 1u];
                    switch (fc_sub) {
                        case 0x00: { /* MEMORY.INIT data_seg, Rd, Rs, Rn */
                            uint32_t fc_dseg;
                            memcpy(&fc_dseg, opc_bytes + 2, sizeof(fc_dseg));
                            RiscvSsaMove tm[3];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 12u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 13u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[2] = (RiscvSsaMove){(RiscvSsaLoc){0u, 14u, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, tm, 3u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            ssa_emit_li32(ctx, 11, (int32_t)fc_dseg);
                            emit_call_helper(ctx, (uintptr_t)&jit_helper_memory_init);
                            break;
                        }
                        case 0x01: { /* DATA.DROP data_seg(u32) */
                            uint32_t fc_dseg;
                            memcpy(&fc_dseg, opc_bytes + 2, sizeof(fc_dseg));
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            ssa_emit_li32(ctx, 11, (int32_t)fc_dseg);
                            emit_call_helper(ctx, (uintptr_t)&jit_helper_data_drop);
                            break;
                        }
                        case 0x05: /* ELEM.DROP: no-op, matches interpreter */
                            break;
                        case 0x02: { /* MEMORY.COPY -> memcpy(dst, src, n) */
                            RiscvSsaMove tm[3];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 10u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 11u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[2] = (RiscvSsaMove){(RiscvSsaLoc){0u, 12u, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, tm, 3u);
                            emit_call_helper(ctx, (uintptr_t)&memcpy);
                            break;
                        }
                        case 0x03: { /* MEMORY.FILL -> memset(dst, val, n) */
                            RiscvSsaMove tm[3];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 10u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 11u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[2] = (RiscvSsaMove){(RiscvSsaLoc){0u, 12u, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, tm, 3u);
                            emit_call_helper(ctx, (uintptr_t)&memset);
                            break;
                        }
                        case 0x04: { /* TABLE.INIT table_idx, elem_seg, Rd, Rs, Rn */
                            uint32_t fc_eseg;
                            memcpy(&fc_eseg, opc_bytes + 3, sizeof(fc_eseg));
                            RiscvSsaMove tm[3];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 13u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 14u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[2] = (RiscvSsaMove){(RiscvSsaLoc){0u, 15u, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, tm, 3u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            ssa_emit_li32(ctx, 11, (int32_t)body->code[an->offset + 2u]);
                            ssa_emit_li32(ctx, 12, (int32_t)fc_eseg);
                            emit_call_helper(ctx, (uintptr_t)&jit_helper_table_init);
                            break;
                        }
                        case 0x06: { /* HEAP_REALLOC Rd, Rptr, Rsize */
                            RiscvSsaMove tm[2];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 11u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 12u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            ssa_emit_parallel_moves(ctx, tm, 2u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            emit_call_helper(ctx, (uintptr_t)&espb_heap_realloc);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                                if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x07: { /* HEAP_FREE Rp */
                            RiscvSsaMove tm[1];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 11u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            ssa_emit_parallel_moves(ctx, tm, 1u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            emit_call_helper(ctx, (uintptr_t)&espb_heap_free);
                            break;
                        }
                        case 0x08: { /* TABLE.SIZE Rd, table_idx */
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            emit_call_helper(ctx, (uintptr_t)&jit_helper_table_size);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                                if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x09: { /* HEAP_CALLOC Rd, Rcount, Rsize */
                            RiscvSsaMove tm[2];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 11u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 12u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            ssa_emit_parallel_moves(ctx, tm, 2u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            emit_call_helper(ctx, (uintptr_t)&espb_jit_heap_calloc);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                                if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x0B: { /* HEAP_MALLOC Rd, Rs */
                            RiscvSsaMove tm[1];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 11u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            ssa_emit_parallel_moves(ctx, tm, 1u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            emit_call_helper(ctx, (uintptr_t)&espb_heap_malloc);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                                if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x16: { /* TABLE.COPY tD, tS, Rd, Rs, Rn */
                            RiscvSsaMove tm[3];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 13u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 14u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[2] = (RiscvSsaMove){(RiscvSsaLoc){0u, 15u, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, tm, 3u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            ssa_emit_li32(ctx, 11, (int32_t)body->code[an->offset + 2u]);
                            ssa_emit_li32(ctx, 12, (int32_t)body->code[an->offset + 3u]);
                            emit_call_helper(ctx, (uintptr_t)&jit_helper_table_copy);
                            break;
                        }
                        case 0x17: { /* TABLE.FILL t, Rd, Rval, Rn */
                            RiscvSsaMove tm[3];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 12u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 13u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[2] = (RiscvSsaMove){(RiscvSsaLoc){0u, 14u, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, tm, 3u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            ssa_emit_li32(ctx, 11, (int32_t)body->code[an->offset + 2u]);
                            emit_call_helper(ctx, (uintptr_t)&jit_helper_table_fill);
                            break;
                        }
                        case 0x18: { /* TABLE.GET Rd, t, Rs */
                            RiscvSsaMove tm[1];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 12u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            ssa_emit_parallel_moves(ctx, tm, 1u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            ssa_emit_li32(ctx, 11, (int32_t)body->code[an->offset + 3u]);
                            emit_call_helper(ctx, (uintptr_t)&jit_helper_table_get);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, 5);
                                if (pd != 10u) emit_addi_phys(ctx, pd, 10, 0);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x19: { /* TABLE.SET t, Rd, Rval */
                            RiscvSsaMove tm[2];
                            tm[0] = (RiscvSsaMove){(RiscvSsaLoc){0u, 12u, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[1] = (RiscvSsaMove){(RiscvSsaLoc){0u, 13u, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            ssa_emit_parallel_moves(ctx, tm, 2u);
                            emit_lw_phys(ctx, 10, call_inst_off, 2);
                            ssa_emit_li32(ctx, 11, (int32_t)body->code[an->offset + 2u]);
                            emit_call_helper(ctx, (uintptr_t)&jit_helper_table_set);
                            break;
                        }
                        default:
                            ok = false;
                            break;
                    }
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
                        if (!ssa_emit_uncond_edge(ctx, sc, UINT16_MAX, emit_index)) ok = false;
                    }
                } else {
                    const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                    ssa_emit_parallel_moves(ctx, moves, fall_moves);
                    if (fall_blk != next_emitted_block) {
                        if (!ssa_emit_uncond_edge(ctx, sc, fall_blk, emit_index)) ok = false;
                    }
                }
            }
        }
    }

    if (!ok || ctx->offset + 48u > ctx->capacity) {
        RISCV_SSA_REJECT();
    }

    /* 5. Shared epilogue + branch patching. */
    const uint32_t epilogue_off = (uint32_t)ctx->offset;
    uint32_t skip_wb_off = UINT32_MAX;
    if (sc->has_call) {
        /* Reload the entry a1 (v_regs base or 0) saved by the prologue;
           the body and every callee were free to clobber x31. */
        emit_lw_phys(ctx, 31, call_vregs_off, 2);
    }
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
                RISCV_SSA_REJECT();
            }
            uint32_t ins = encode_branch_instr(
                sc->patches[p].funct3, sc->patches[p].rs1, sc->patches[p].rs2, (int16_t)rel);
            memcpy(ctx->buffer + sc->patches[p].patch_off, &ins, sizeof(ins));
        } else {
            if (rel < -1048576 || rel >= 1048576) {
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
            sc->physical_lo[entry_vals[v]] != ESPB_JIT_SSA_NO_PHYS) {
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
    /* Keep the cached workspace for the next compile; it is released by
     * espb_jit_ssa_scratch_release() after the precompile loop / cache free. */
    return true;
}
#undef RISCV_SSA_REJECT
EspbResult espb_jit_compile_function(EspbInstance* instance, uint32_t func_idx, const EspbFunctionBody *body, void **out_code, size_t *out_size) {
    if (!instance || !body || !out_code || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    if (body->is_jit_compiled) {
        *out_code = body->jit_code;
        *out_size = body->jit_code_size;
        return ESPB_OK;
    }

    if (body->jit_compile_failed) {
        *out_code = NULL;
        *out_size = 0;
        return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
    }

    ((EspbFunctionBody*)body)->jit_compact_call_frame = false;
    ((EspbFunctionBody*)body)->jit_call_zero_mask = 0xFF;
    ((EspbFunctionBody*)body)->jit_i32_high_clear_mask = 0xFF;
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
    
    /* espb_exec_alloc() already requests MALLOC_CAP_EXEC from
     * heap_caps_malloc; the allocator guarantees executable memory. Do not
     * re-check the region here: esp_ptr_in_iram()/rom() false-negative valid
     * exec-heap regions on QEMU/remapped targets (ESP32-C3 RTC fast at
     * 0x50000000 is tagged INTERNAL|EXEC but is neither IRAM nor ROM), which
     * both rejected good buffers (error -8 storm once the IRAM exec pool
     * emptied) and crashed heap_caps_free on the freed pointer. The Xtensa
     * backend already trusts the allocator the same way. */
    
    // Проверяем выравнивание (RISC-V требует 4-byte alignment)
    if (((uintptr_t)exec_buffer & 0x3) != 0) {
        printf("JIT WARNING: exec_buffer not 4-byte aligned: %p\n", exec_buffer);
    }

    JitContext ctx;
    jit_context_init(&ctx, exec_buffer, jit_buffer_size);
    // Use the actual function signature: arguments are live at entry; the verifier
    // adds any non-argument vregs that are read before their first definition.
    uint8_t sig_num_args = 0;
    uint8_t sig_num_returns = 0;
    if (instance && instance->module && instance->module->function_signature_indices &&
        func_idx >= instance->module->num_imported_funcs) {
        const uint32_t local_func_idx = func_idx - instance->module->num_imported_funcs;
        if (local_func_idx < instance->module->num_functions) {
            const uint16_t sig_idx = instance->module->function_signature_indices[local_func_idx];
            if (sig_idx < instance->module->num_signatures) {
                sig_num_args = instance->module->signatures[sig_idx].num_params;
                sig_num_returns = instance->module->signatures[sig_idx].num_returns;
            }
        }
    }
    if (jit_riscv_try_compile_ssa_native(instance, func_idx, body, &ctx, exec_buffer,
                                         sig_num_args, sig_num_returns)) {
        jit_context_free(&ctx);
        if (ctx.offset >= 4) {
            uint32_t first_instr;
            memcpy(&first_instr, exec_buffer, 4);
            if (first_instr == 0 || first_instr == 0xFFFFFFFF) {
                espb_exec_free(exec_buffer);
                *out_code = NULL;
                *out_size = 0;
                return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
            }
        }
#if defined(ESP_PLATFORM) && !defined(HOST_JIT_DEBUG)
        __asm__ volatile("fence.i" ::: "memory");
#endif
        /*
         * The initial buffer is deliberately over-provisioned while emitting,
         * but retaining code_size * 20 bytes for every compiled function wastes
         * executable heap. Keep only the emitted machine code once compilation
         * has completed; this is especially important on ESP32-C3 where the
         * executable heap is a small shared resource.
         */
#if defined(CONFIG_IDF_TARGET_ESP32C3) && defined(ESP_PLATFORM)
        /* On the ESP32-C3 QEMU image the RTCRAM segment (0x50000000, ~7 KiB)
         * is part of the EXEC-capable heap and heap_caps_free() on its blocks
         * faults (Store access fault, see espb_exec_free()). heap_caps_realloc()
         * frees the old block whenever it moves one, so only IRAM-resident
         * buffers may be trimmed; RTCRAM-resident buffers keep their
         * over-provisioned size (rare fallback path). */
        const bool trim_allowed = esp_ptr_in_iram(exec_buffer);
#else
        const bool trim_allowed = true;
#endif
        if (trim_allowed && ctx.offset != 0u && ctx.offset < jit_buffer_size) {
            /* jit_code_internal is an interior pointer into exec_buffer. A
             * shrinking realloc may move the allocation, so preserve its
             * offset and rebase it before publishing the compiled function.
             * The emitted code tolerates the move: emit_call_helper() and the
             * direct SSA call path encode absolute targets only, so no
             * PC-relative reference goes stale. */
            EspbFunctionBody *mutable_body = (EspbFunctionBody *)body;
            uintptr_t internal_offset = UINTPTR_MAX;
            uintptr_t old_base = (uintptr_t)exec_buffer;
            uintptr_t internal_addr = (uintptr_t)mutable_body->jit_code_internal;
            if (mutable_body->jit_code_internal &&
                internal_addr >= old_base &&
                internal_addr < old_base + ctx.offset) {
                internal_offset = internal_addr - old_base;
            }

            void *compact = heap_caps_realloc(exec_buffer, ctx.offset, MALLOC_CAP_EXEC);
            if (compact) {
                exec_buffer = (uint8_t *)compact;
                if (internal_offset != UINTPTR_MAX) {
                    mutable_body->jit_code_internal = exec_buffer + internal_offset;
                }
            }
        }
        *out_code = exec_buffer;
        *out_size = ctx.offset;
        return ESPB_OK;
    }
    ctx.offset = 0;
    jit_context_free(&ctx);
    ((EspbFunctionBody*)body)->jit_compile_failed = true;
    printf("[RISCV-SSA] func=%u rejected by SSA pipeline, using interpreter\n", (unsigned)func_idx);
    espb_exec_free(exec_buffer);
    *out_code = NULL;
    *out_size = 0;
    return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
}

#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
#include "espb_aot.h"

void espb_aot_got_fill_riscv_static(void **got) {
    got[ESPB_AOT_GOT_JIT_HELPER_DIVS64] = (void *)&jit_helper_divs64;
    got[ESPB_AOT_GOT_JIT_HELPER_DIVU64] = (void *)&jit_helper_divu64;
    got[ESPB_AOT_GOT_JIT_HELPER_REMS64] = (void *)&jit_helper_rems64;
    got[ESPB_AOT_GOT_JIT_HELPER_REMU64] = (void *)&jit_helper_remu64;
    got[ESPB_AOT_GOT_JIT_HELPER_MEMORY_INIT] = (void *)&jit_helper_memory_init;
    got[ESPB_AOT_GOT_JIT_HELPER_DATA_DROP] = (void *)&jit_helper_data_drop;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_COPY] = (void *)&jit_helper_table_copy;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_FILL] = (void *)&jit_helper_table_fill;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_GET] = (void *)&jit_helper_table_get;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_INIT] = (void *)&jit_helper_table_init;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_SET] = (void *)&jit_helper_table_set;
    got[ESPB_AOT_GOT_JIT_HELPER_TABLE_SIZE] = (void *)&jit_helper_table_size;
    got[ESPB_AOT_GOT_JIT_HELPER_FADD_F32_BITS] = (void *)&jit_helper_fadd_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FSUB_F32_BITS] = (void *)&jit_helper_fsub_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMUL_F32_BITS] = (void *)&jit_helper_fmul_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FDIV_F32_BITS] = (void *)&jit_helper_fdiv_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMIN_F32_BITS] = (void *)&jit_helper_fmin_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMAX_F32_BITS] = (void *)&jit_helper_fmax_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FSQRT_F32_BITS] = (void *)&jit_helper_fsqrt_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMIN_F64_BITS] = (void *)&jit_helper_fmin_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FMAX_F64_BITS] = (void *)&jit_helper_fmax_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FSQRT_F64_BITS] = (void *)&jit_helper_fsqrt_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FPROMOTE_F32_TO_F64_BITS] = (void *)&jit_helper_fpromote_f32_to_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_FPROUND_F64_TO_F32_BITS] = (void *)&jit_helper_fpround_f64_to_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_EQ_F32] = (void *)&jit_helper_cmp_eq_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_NE_F32] = (void *)&jit_helper_cmp_ne_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LT_F32] = (void *)&jit_helper_cmp_lt_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GT_F32] = (void *)&jit_helper_cmp_gt_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LE_F32] = (void *)&jit_helper_cmp_le_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GE_F32] = (void *)&jit_helper_cmp_ge_f32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_EQ_F64] = (void *)&jit_helper_cmp_eq_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_NE_F64] = (void *)&jit_helper_cmp_ne_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LT_F64] = (void *)&jit_helper_cmp_lt_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GT_F64] = (void *)&jit_helper_cmp_gt_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LE_F64] = (void *)&jit_helper_cmp_le_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GE_F64] = (void *)&jit_helper_cmp_ge_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F64_I64] = (void *)&jit_helper_cvt_f64_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F64_U32] = (void *)&jit_helper_cvt_f64_u32;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F64_U64] = (void *)&jit_helper_cvt_f64_u64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_I32_F32_BITS] = (void *)&jit_helper_cvt_i32_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_I32_F64_BITS] = (void *)&jit_helper_cvt_i32_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_I64_F32_BITS] = (void *)&jit_helper_cvt_i64_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_I64_F64_BITS] = (void *)&jit_helper_cvt_i64_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_U32_F32_BITS] = (void *)&jit_helper_cvt_u32_f32_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_U32_F64_BITS] = (void *)&jit_helper_cvt_u32_f64_bits;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_U64_F32_BITS] = (void *)&jit_helper_cvt_u64_f32_bits;
    got[ESPB_AOT_GOT_ESPB_JIT_ALLOCA_EX_RETURN_REGS] = (void *)&espb_jit_alloca_ex_return_regs;
    got[ESPB_AOT_GOT_JIT_HELPER_ADD_F64] = (void *)&jit_helper_add_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_SUB_F64] = (void *)&jit_helper_sub_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_MUL_F64] = (void *)&jit_helper_mul_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_DIV_F64] = (void *)&jit_helper_div_f64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F32_I32] = (void *)&jit_helper_cvt_f32_i32;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F32_I64] = (void *)&jit_helper_cvt_f32_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F32_U32] = (void *)&jit_helper_cvt_f32_u32;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F32_U64] = (void *)&jit_helper_cvt_f32_u64;
    got[ESPB_AOT_GOT_JIT_HELPER_CVT_F64_I32] = (void *)&jit_helper_cvt_f64_i32;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LTS_I64] = (void *)&jit_helper_cmp_lts_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LTU_I64] = (void *)&jit_helper_cmp_ltu_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GT_I64] = (void *)&jit_helper_cmp_gt_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GTU_I64] = (void *)&jit_helper_cmp_gtu_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LE_I64] = (void *)&jit_helper_cmp_le_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_LEU_I64] = (void *)&jit_helper_cmp_leu_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GE_I64] = (void *)&jit_helper_cmp_ge_i64;
    got[ESPB_AOT_GOT_JIT_HELPER_CMP_GEU_I64] = (void *)&jit_helper_cmp_geu_i64;

    /* RISC-V atomic helpers must be addressable through the fixed AOT GOT.
     * The non-AOT JIT emits direct absolute calls, so missing entries only
     * surfaced in AOT codegen as ctx.error / ESPB_ERR_JIT_UNSUPPORTED_OPCODE. */
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_ADD_4] = (void *)&jit_atomic_rmw_add_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_SUB_4] = (void *)&jit_atomic_rmw_sub_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_AND_4] = (void *)&jit_atomic_rmw_and_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_OR_4] = (void *)&jit_atomic_rmw_or_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_XOR_4] = (void *)&jit_atomic_rmw_xor_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_XCHG_4] = (void *)&jit_atomic_rmw_xchg_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_LOAD_4] = (void *)&jit_atomic_load_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_STORE_4] = (void *)&jit_atomic_store_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_LOAD_8] = (void *)&jit_atomic_load_8;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_STORE_8] = (void *)&jit_atomic_store_8;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_ADD_8] = (void *)&jit_atomic_rmw_add_8;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_SUB_8] = (void *)&jit_atomic_rmw_sub_8;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_AND_8] = (void *)&jit_atomic_rmw_and_8;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_OR_8] = (void *)&jit_atomic_rmw_or_8;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_XOR_8] = (void *)&jit_atomic_rmw_xor_8;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_RMW_XCHG_8] = (void *)&jit_atomic_rmw_xchg_8;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_CMPXCHG_4] = (void *)&jit_atomic_cmpxchg_4;
    got[ESPB_AOT_GOT_RISCV_ATOMIC_CMPXCHG_8] = (void *)&jit_atomic_cmpxchg_8;
}
#endif /* ESPB_ENABLE_AOT_GOT */

#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
EspbResult espb_jit_compile_into_buf(EspbInstance *instance,
                                     uint32_t func_idx,
                                     const EspbFunctionBody *body,
                                     uint8_t *buf,
                                     size_t cap,
                                     size_t *out_size) {
    if (!instance || !body || !buf || cap < 64u || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    *out_size = 0u;
    JitContext ctx;
    jit_context_init(&ctx, buf, cap);
    uint8_t sig_num_args = 0u;
    uint8_t sig_num_returns = 0u;
    if (instance->module && instance->module->function_signature_indices &&
        func_idx >= instance->module->num_imported_funcs) {
        const uint32_t local_func_idx = func_idx - instance->module->num_imported_funcs;
        if (local_func_idx < instance->module->num_functions) {
            const uint16_t sig_idx = instance->module->function_signature_indices[local_func_idx];
            if (sig_idx < instance->module->num_signatures) {
                sig_num_args = instance->module->signatures[sig_idx].num_params;
                sig_num_returns = instance->module->signatures[sig_idx].num_returns;
            }
        }
    }
    const bool ok = jit_riscv_try_compile_ssa_native(instance, func_idx, body, &ctx, buf,
                                                     sig_num_args, sig_num_returns);
    const size_t emitted = ctx.offset;
    const bool err = ctx.error;
    jit_context_free(&ctx);
    if (!ok || err || emitted == 0u || emitted > cap) {
        return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
    }
    *out_size = emitted;
    return ESPB_OK;
}
#endif /* ESPB_ENABLE_AOT_GOT */
