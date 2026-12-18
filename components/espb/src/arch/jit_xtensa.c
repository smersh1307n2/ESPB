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
// Thin arch dispatcher: the SSA physical-register pipeline in
// jit_xtensa_ssa.c (shared frontend + allocator with the RISC-V JIT)
// does the actual compilation and falls back to the interpreter on reject.

#include "espb_interpreter_common_types.h"
#include "espb_jit.h"

EspbResult espb_jit_compile_function_xtensa(
    EspbInstance *instance,
    uint32_t func_idx,
    const EspbFunctionBody *body,
    void **out_code,
    size_t *out_size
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
    return espb_jit_compile_function_xtensa(instance, func_idx, body, out_code, out_size);
}
