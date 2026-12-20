#ifndef ESPB_JIT_SSA_PIPELINE_H
#define ESPB_JIT_SSA_PIPELINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "espb_jit_ir.h"

/*
 * ISA-neutral SSA frontend, shared verbatim by the RISC-V and Xtensa native
 * compilers: bytecode decode -> operand validation -> branch target
 * resolution -> reachable/definite-init analysis -> pruned SSA build ->
 * CFG idom/RPO -> sub-slot live intervals -> liveness extension across loop
 * backedges -> call crossing marks -> linear-scan physical allocation with
 * validation. One expansion site per ISA; no machine code is emitted here.
 *
 * Expansion-site requirements:
 *   - `sc`: pointer to the ISA scratch struct; the shared arrays are read
 *     through identical field names (insns, blocks, reachable_insns,
 *     leaders, initialized, phi_queued, processed, queue, insn_to_block,
 *     idom, cfg_*, rpo_index, def_mask, phi_mask, phi_worklist, phi_regs,
 *     current, out_values, frontier_*, use_masks, live_in_masks, ir_insns,
 *     semantics, phis, phi_inputs, values, register_types, register_widths,
 *     block_positions, intervals, order, active, spill_slots, physical_lo,
 *     physical_hi, crosses_call, use_counts, in_mask, has_call, ws).
 *   - in:  `body`, `instance`, `func_idx`, `num_args`, `num_returns`,
 *          `reg_count`, `max_reg_used`
 *   - out: `reg_count`, `max_reg_used`, `insn_count`, `block_count`,
 *          `value_count`, `entry_mask`, `zero_mask`, `spill_count`,
 *          `used_callee_saved`, `ir`
 *   - macros: ESPB_SSA_MAX_{INSNS,BLOCKS,REGS,VALUES,PHIS,PHI_INPUTS,FRONTIER};
 *     ESPB_SSA_REJECT (full statement, must not fall through);
 *     ESPB_SSA_LOGD(fmt, ...); ESPB_SSA_MAY_CALL_FN (opcode predicate);
 *     ESPB_SSA_ALLOCATE_FN (allocator called as
 *     ESPB_SSA_ALLOCATE_FN(&fe_ir, sc->intervals, fe_value_count,
 *     sc->crosses_call, sc->order, ESPB_SSA_MAX_VALUES, sc->active,
 *     ESPB_SSA_MAX_VALUES, sc->physical_lo, sc->physical_hi,
 *     ESPB_SSA_MAX_VALUES, sc->spill_slots, ESPB_SSA_MAX_VALUES,
 *     &fe_spill_count, &fe_used_callee_saved)).
 */

#ifndef ESPB_JIT_SSA_OUT_VALUE_CAPACITY
#define ESPB_JIT_SSA_OUT_VALUE_CAPACITY(sc) \
    (sizeof((sc)->out_values) / sizeof((sc)->out_values[0]))
#endif

#define ESPB_JIT_SSA_FRONTEND(sc, body, instance, func_idx, num_args, num_returns, \
    reg_count, max_reg_used, insn_count, block_count, value_count, \
    entry_mask, zero_mask, spill_count, used_callee_saved, agg_i64_mask, ir) \
do { \
    uint8_t fe_reg_count = (uint8_t)(reg_count); \
    uint8_t fe_max_reg_used = (uint8_t)(max_reg_used); \
    uint64_t fe_agg_i64_mask = 0u; \
        /* 1. Decode bytecode into EspbJitAnalysisInsn records. */ \
        uint16_t fe_insn_count = 0u; \
        const uint8_t *pc = body->code; \
        const uint8_t *const end = body->code + body->code_size; \
        while (pc < end) { \
            if (fe_insn_count >= ESPB_SSA_MAX_INSNS) { ESPB_SSA_REJECT; } \
            EspbJitAnalysisInsn *in = &sc->insns[fe_insn_count++]; \
            memset(in, 0, sizeof(*in)); \
            in->offset = (uint16_t)(pc - body->code); \
            in->decoded.target_index = -1; \
            const uint8_t op = *pc++; \
            in->decoded.opcode = op; \
            uint8_t rd = 0, r1 = 0, r2 = 0, r3 = 0; \
            int16_t rel = 0; \
            switch (op) { \
                case 0x00: \
                case 0x01: \
                    break; \
                case 0x0F: \
                    in->read_mask |= 0x0001u; \
                    in->decoded.operand_reg[0] = 0u; \
                    in->decoded.operand_count = 1u; \
                    in->high_read_mask |= 0x01u; \
                    in->decoded.branch_kind = 3u; \
                    break; \
                case 0x02: \
                    if ((size_t)(end - pc) < 2u) { ESPB_SSA_REJECT; } \
                    memcpy(&rel, pc, sizeof(rel)); \
                    pc += 2; \
                    in->decoded.branch_kind = 1u; \
                    break; \
                case 0x03: \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS) { ESPB_SSA_REJECT; } \
                    r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    memcpy(&rel, pc, sizeof(rel)); \
                    pc += 2; \
                    in->decoded.branch_kind = 2u; \
                    break; \
                case 0x04: { /* BR_TABLE Ridx(u8), count(u16), [(count+1) x i16], last = default */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS) { ESPB_SSA_REJECT; } \
                    const uint8_t ridx = pc[0]; \
                    uint16_t num_targets; \
                    memcpy(&num_targets, pc + 1u, sizeof(num_targets)); \
                    if (num_targets > ESPB_JIT_IR_MAX_BRANCH_TARGETS) { ESPB_SSA_REJECT; } \
                    if ((size_t)(end - pc) < 3u + (size_t)num_targets * 2u + 2u) { \
                        ESPB_SSA_REJECT; \
                    } \
                    in->read_mask |= (UINT64_C(1) << ridx); \
                    in->decoded.operand_reg[0] = ridx; \
                    in->decoded.operand_count = 1u; \
                    in->decoded.branch_kind = ESPB_JIT_IR_BRANCH_KIND_TABLE; \
                    in->decoded.branch_target_count = (uint8_t)num_targets; \
                    /* Case/default byte offsets resolve to instruction indices in \
                       the dedicated pass below, from the bytecode stream. */ \
                    pc += 3u + (size_t)num_targets * 2u + 2u; \
                    break; \
                } \
                case 0x10: \
                case 0x11: \
                case 0x12: \
                case 0x2E: \
                case 0x92: case 0x93: case 0x94: case 0x95: \
                case 0x96: case 0x97: case 0x99: \
                case 0x9C: case 0x9D: case 0x9F: \
                case 0xBC: case 0xBD: \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x13: \
                case 0x3E: \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->high_read_mask |= (UINT64_C(1) << r1); \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r1)); \
                    break; \
                case 0x1E: { /* LD_GLOBAL Rd(u8), global_idx(u16) */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS) { ESPB_SSA_REJECT; } \
                    sc->has_call = 1u; \
                    rd = *pc++; \
                    in->decoded.result_reg[0] = rd; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    /* Globals are stored as full 64-bit Values. */ \
                    in->i64_mask |= (UINT64_C(1) << rd); \
                    pc += 2; \
                    break; \
                } \
                case 0x1F: { /* ST_GLOBAL global_idx(u16), Rs(u8) */ \
                    if ((size_t)(end - pc) < 3u || pc[2] >= ESPB_SSA_MAX_REGS) { ESPB_SSA_REJECT; } \
                    sc->has_call = 1u; \
                    r1 = pc[2]; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    pc += 3; \
                    break; \
                } \
                case 0x90: /* TRUNC.I64.I32 Rd, Rs */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->high_read_mask |= (UINT64_C(1) << r1); \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= (UINT64_C(1) << r1); \
                    break; \
                case 0x98: \
                case 0x9B: \
                case 0x9E: \
                case 0xA0: \
                case 0xA1: /* I32 -> I64 */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x16: /* LDC.I16.IMM Rd, imm16 */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS) { ESPB_SSA_REJECT; } \
                    rd = *pc++; pc += 2; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x18: /* LDC.I32.IMM Rd, imm32 */ \
                case 0x1C: /* LDC.PTR.IMM Rd, ptr32 */ \
                    if ((size_t)(end - pc) < 5u || pc[0] >= ESPB_SSA_MAX_REGS) { ESPB_SSA_REJECT; } \
                    rd = *pc++; pc += 4; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x19: /* LDC.I64.IMM Rd, imm64 */ \
                    if ((size_t)(end - pc) < 9u || pc[0] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; pc += 8; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: \
                case 0x26: case 0x27: case 0x28: case 0x29: case 0x2A: \
                case 0x2B: case 0x2C: case 0x2D: \
                case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4: \
                case 0xC5: case 0xC6: case 0xC7: case 0xC8: case 0xC9: \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x30: case 0x31: case 0x32: case 0x38: case 0x39: case 0x3A: \
                case 0x3B: case 0x3C: case 0x3D: \
                case 0x33: case 0x34: case 0x36: case 0x37: \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    in->high_read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    /* DIV/REM lowerings route through 64-bit division helpers. */ \
                    if (op == 0x33u || op == 0x34u || op == 0x36u || op == 0x37u) \
                        sc->has_call = 1u; \
                    break; \
                case 0xCA: case 0xCB: \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    in->high_read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    break; \
                case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: \
                case 0x45: case 0x46: case 0x47: case 0x48: case 0x49: \
                case 0x4A: case 0x4B: \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x50: case 0x51: case 0x52: case 0x58: \
                case 0x53: case 0x54: case 0x55: case 0x56: \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->high_read_mask |= (UINT64_C(1) << r1); \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r1)); \
                    /* DIV/REM lowerings route through 64-bit division helpers. */ \
                    if (op == 0x53u || op == 0x54u || op == 0x55u || op == 0x56u) \
                        sc->has_call = 1u; \
                    break; \
                case 0x80: case 0x81: case 0x82: case 0x83: \
                case 0x84: case 0x88: case 0x89: \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; pc += 2; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x85: /* LOAD.I64 */ \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; pc += 2; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0x8F: /* ALLOCA Rd, size_reg, alignment */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; \
                    r1 = *pc++; \
                    pc++; /* alignment immediate */ \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    /* The ALLOCA lowering routes through the Value[] helper, so \
                       the call-barrier frame words (t6/a0/ra) are required and \
                       every value live across it must be callee-saved or spilled. */ \
                    sc->has_call = 1u; \
                    break; \
                case 0x8E: { /* ADDR_OF Rd, Rs — result aliases &v_regs[Rs] */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                } \
                case 0x05: /* UNREACHABLE: no operands, traps at runtime */ \
                    break; \
 \
                case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: \
                case 0x7B: /* STORE.BOOL shares the Rs, Ra, offset(i16) layout */ \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    r1 = *pc++; r2 = *pc++; pc += 2; /* Rs, Ra, offset */ \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    break; \
                case 0x76: /* STORE.I64 */ \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || pc[1] >= ESPB_SSA_MAX_REGS ) { \
                        ESPB_SSA_REJECT; \
                    } \
                    r1 = *pc++; r2 = *pc++; pc += 2; \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    in->high_read_mask |= (UINT64_C(1) << r1); \
                    in->i64_mask |= (UINT64_C(1) << r1); \
                    break; \
                case 0xBE: case 0xD4: case 0xD6: /* SELECT.I32/F32/PTR */ \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS || pc[3] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; r3 = *pc++; \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | (UINT64_C(1) << r3)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_reg[2] = r3; \
                    in->decoded.operand_count = 3u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                case 0xBF: case 0xD5: /* SELECT.I64/F64: low/high halves share vreg ids */ \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS || pc[3] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; r3 = *pc++; \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | (UINT64_C(1) << r3)); \
                    in->high_read_mask |= ((UINT64_C(1) << r2) | (UINT64_C(1) << r3)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_reg[2] = r3; \
                    in->decoded.operand_count = 3u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r2) | (UINT64_C(1) << r3)); \
                    break; \
                case 0x0A: { /* CALL local_func_idx(u16): args in v_regs[0..n), \
                              * result in v_regs[0] (64-bit Value). */ \
                    if ((size_t)(end - pc) < 2u) { \
                        ESPB_SSA_REJECT; \
                    } \
                    uint16_t callee_local; \
                    memcpy(&callee_local, pc, sizeof(callee_local)); \
                    pc += 2u; \
                    if (!instance || !instance->module || \
                        callee_local >= instance->module->num_functions) { \
                        ESPB_SSA_REJECT; \
                    } \
                    const EspbModule *call_module = instance->module; \
                    const uint16_t call_sig_idx = \
                        call_module->function_signature_indices[callee_local]; \
                    if (call_sig_idx >= call_module->num_signatures) { \
                        ESPB_SSA_REJECT; \
                    } \
                    const EspbFuncSignature *call_sig = \
                        &call_module->signatures[call_sig_idx]; \
                    if (call_sig->num_params > ESPB_JIT_IR_MAX_OPERANDS || \
                        call_sig->num_returns > 1u || \
                        (call_sig->num_params != 0u && \
                         call_sig->num_params - 1u >= ESPB_SSA_MAX_REGS)) { \
                        ESPB_SSA_REJECT; \
                    } \
                    sc->has_call = 1u; \
                    for (uint8_t ai = 0; ai < call_sig->num_params; ++ai) { \
                        in->read_mask |= (UINT64_C(1) << ai); \
                        in->decoded.operand_reg[ai] = ai; \
                    } \
                    in->decoded.operand_count = call_sig->num_params; \
                    if (call_sig->num_returns != 0u) { \
                        rd = 0u; \
                        in->write_mask |= (UINT64_C(1) << rd); \
                        in->i64_mask |= (UINT64_C(1) << rd); \
                    } \
                    break; \
                } \
                case 0xD7: case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: \
                case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: { \
                    /* ATOMIC.RMW.*: Rd(u8), Ra(u8), Rv(u8) — helper call. */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; \
                    const bool rmw_is64 = (op >= 0xF0u); \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1;   /* address (low word) */ \
                    in->decoded.operand_reg[1] = r2;   /* value */ \
                    in->decoded.operand_count = 2u; \
                    if (rmw_is64) in->high_read_mask |= (UINT64_C(1) << r2); \
                    in->decoded.result_reg[0] = rd; \
                    in->decoded.result_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    if (rmw_is64) in->i64_mask |= (UINT64_C(1) << rd); \
                    else in->i32_write_mask |= (UINT64_C(1) << rd); \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xDE: case 0xEC: { /* ATOMIC.LOAD Rd(u8), Ra(u8) — helper call */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->decoded.result_reg[0] = rd; \
                    in->decoded.result_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    if (op == 0xECu) in->i64_mask |= (UINT64_C(1) << rd); \
                    else in->i32_write_mask |= (UINT64_C(1) << rd); \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xDF: case 0xED: { /* ATOMIC.STORE Rs(u8), Ra(u8) — helper call */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    r1 = *pc++; r2 = *pc++;   /* r1 = value, r2 = address */ \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r2;   /* address */ \
                    in->decoded.operand_reg[1] = r1;   /* value */ \
                    in->decoded.operand_count = 2u; \
                    if (op == 0xEDu) in->high_read_mask |= (UINT64_C(1) << r1); \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xEE: { /* ATOMIC.FENCE — inline fence, no operands */ \
                    break; \
                } \
                case 0x1A: { /* LDC.F32.IMM Rd, f32-bits — inline constant */ \
                    if ((size_t)(end - pc) < 5u || pc[0] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; pc += 4; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                } \
                case 0x1B: { /* LDC.F64.IMM Rd, f64-bits — inline constant */ \
                    if ((size_t)(end - pc) < 9u || pc[0] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; pc += 8; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= (UINT64_C(1) << rd); \
                    break; \
                } \
                case 0x1D: { /* LD_GLOBAL_ADDR Rd(u8), symbol_idx(u16): helper call */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; pc += 2; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0x09: { /* CALL_IMPORT import_idx(u16) [+ 0xAA variadic tail] */ \
                    if ((size_t)(end - pc) < 2u) { \
                        ESPB_SSA_REJECT; \
                    } \
                    uint16_t import_idx; \
                    memcpy(&import_idx, pc, sizeof(import_idx)); \
                    pc += 2; \
                    uint8_t ci_num_args = 0u; \
                    if (pc < end && *pc == 0xAAu) { \
                        ++pc; \
                        if (pc >= end) { ESPB_SSA_REJECT; } \
                        ci_num_args = *pc++; \
                        if (ci_num_args > ESPB_JIT_IR_MAX_OPERANDS || \
                            (size_t)(end - pc) < ci_num_args) { \
                            ESPB_SSA_REJECT; \
                        } \
                        pc += ci_num_args; \
                    } else if (instance && instance->module && \
                               import_idx < instance->module->num_imports && \
                               instance->module->imports[import_idx].kind == ESPB_IMPORT_KIND_FUNC) { \
                        const uint16_t imp_sig = \
                            instance->module->imports[import_idx].desc.func.type_idx; \
                        if (imp_sig < instance->module->num_signatures) { \
                            ci_num_args = instance->module->signatures[imp_sig].num_params; \
                        } \
                    } \
                    if (ci_num_args > ESPB_JIT_IR_MAX_OPERANDS || \
                        (ci_num_args != 0u && ci_num_args - 1u >= ESPB_SSA_MAX_REGS)) { \
                        ESPB_SSA_REJECT; \
                    } \
                    sc->has_call = 1u; \
                    for (uint8_t ai = 0; ai < ci_num_args; ++ai) { \
                        in->read_mask |= (UINT64_C(1) << ai); \
                        in->decoded.operand_reg[ai] = ai; \
                    } \
                    in->decoded.operand_count = ci_num_args; \
                    in->write_mask |= 0x1u;   /* result lands in v_regs[0] */ \
                    in->i64_mask |= 0x1u; \
                    break; \
                } \
                case 0x0B: case 0x0D: { /* CALL_INDIRECT[_PTR] Rfunc(u8), type_idx(u16) */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    r1 = *pc++; \
                    uint16_t ci_type_idx; \
                    memcpy(&ci_type_idx, pc, sizeof(ci_type_idx)); \
                    pc += 2; \
                    const EspbModule *ci_module = instance ? instance->module : NULL; \
                    if (!ci_module || ci_type_idx >= ci_module->num_signatures) { \
                        ESPB_SSA_REJECT; \
                    } \
                    const uint8_t ci_args = \
                        ci_module->signatures[ci_type_idx].num_params; \
                    if (ci_args > (ESPB_JIT_IR_MAX_OPERANDS - 1u) || \
                        (ci_args != 0u && ci_args - 1u >= ESPB_SSA_MAX_REGS)) { \
                        ESPB_SSA_REJECT; \
                    } \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    /* Arguments occupy the register slots around the function \
                       pointer: slot 0,1,... with slot == r1 skipped. The \
                       translator emits args exactly this way (Rfunc=0 with two \
                       args keeps them in R1 and R2) and the indirect-call \
                       helpers read them back with the same skip \
                       (src_reg = i, ++src_reg when func_ptr_reg <= src_reg). */ \
                    uint8_t ci_slot = 0u; \
                    for (uint8_t ai = 0; ai < ci_args; ++ai) { \
                        if (ci_slot == r1) ++ci_slot; \
                        if (ci_slot >= ESPB_SSA_MAX_REGS) { ESPB_SSA_REJECT; } \
                        in->read_mask |= (UINT64_C(1) << ci_slot); \
                        in->decoded.operand_reg[ai + 1u] = ci_slot; \
                        ++ci_slot; \
                    } \
                    in->decoded.operand_count = (uint8_t)(ci_args + 1u); \
                    in->write_mask |= 0x1u;   /* result lands in v_regs[0] */ \
                    in->i64_mask |= 0x1u; \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: \
                case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: { \
                    /* binary float arithmetic: Rd, Ra, Rb — helper call */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; \
                    const bool fbin64 = (op >= 0x68u); \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    if (fbin64) { \
                        in->high_read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                        in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    } else { \
                        in->i32_write_mask |= (UINT64_C(1) << rd); \
                    } \
                    /* Both F32 and F64 lowerings call soft-float helpers: the \
                       prologue must preserve a0/ra for the epilogue. */ \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0x66: case 0x67: case 0x6E: case 0x6F: { \
                    /* unary float: Rd, Rs — ABS inline, SQRT via helper */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    const bool fun64 = (op >= 0x6Eu); \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    if (fun64) { \
                        in->high_read_mask |= (UINT64_C(1) << r1); \
                        in->i64_mask |= ((UINT64_C(1) << rd) | (UINT64_C(1) << r1)); \
                    } else { \
                        in->i32_write_mask |= (UINT64_C(1) << rd); \
                    } \
                    if (op == 0x67u || op == 0x6Fu) sc->has_call = 1u; \
                    break; \
                } \
                case 0x78: case 0x79: case 0x7A: { \
                    /* STORE.F32/F64/PTR Rs, Ra, offset(i16) — inline */ \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    r1 = *pc++; r2 = *pc++; pc += 2; \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    if (op == 0x79u) { \
                        in->high_read_mask |= (UINT64_C(1) << r1); \
                        in->i64_mask |= (UINT64_C(1) << r1); \
                    } \
                    break; \
                } \
                case 0x86: case 0x87: { \
                    /* LOAD.F32/F64 Rd, Ra, offset(i16) — inline */ \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; pc += 2; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    if (op == 0x87u) in->i64_mask |= (UINT64_C(1) << rd); \
                    else in->i32_write_mask |= (UINT64_C(1) << rd); \
                    break; \
                } \
                case 0xA4: case 0xA5: case 0xA6: case 0xAA: case 0xAC: case 0xAE: \
                case 0xB2: { \
                    /* float/int conversions used by the corpus: Rd, Rs — helper call */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    if (op == 0xA5u) { \
                        in->i64_mask |= (UINT64_C(1) << rd);  /* F64 result */ \
                    } else { \
                        in->i32_write_mask |= (UINT64_C(1) << rd); \
                    } \
                    if (op == 0xA4u || op == 0xACu) { \
                        in->i64_mask |= (UINT64_C(1) << r1);  /* F64 source */ \
                    } \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xA7: case 0xA8: case 0xA9: case 0xAB: case 0xAD: case 0xAF: \
                case 0xB0: case 0xB3: case 0xB4: case 0xB5: { \
                    /* Remaining float/int conversions: Rd, Rs — helper call. \
                       Integer-to-float ops read a 64-bit source; float-to-int ops \
                       with an I64/U64 destination produce a 64-bit result. */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    const bool src64 = \
                        (op == 0xA8u || op == 0xA9u || op == 0xADu || \
                         op == 0xB0u || op == 0xB4u || op == 0xB5u); \
                    const bool dst64 = \
                        (op == 0xA7u || op == 0xA9u || op == 0xABu || \
                         op == 0xADu || op == 0xAFu || op == 0xB3u || \
                         op == 0xB5u); \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    if (src64) { \
                        in->high_read_mask |= (UINT64_C(1) << r1); \
                        in->i64_mask |= (UINT64_C(1) << r1); \
                    } \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    if (dst64) { \
                        in->i64_mask |= (UINT64_C(1) << rd); \
                    } else { \
                        in->i32_write_mask |= (UINT64_C(1) << rd); \
                    } \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xB1: { /* CVT I64->F64: Rd, Rs — I64 source, F64-bits result */ \
                    if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; \
                    in->read_mask |= (UINT64_C(1) << r1); \
                    in->high_read_mask |= (UINT64_C(1) << r1); \
                    in->i64_mask |= (UINT64_C(1) << r1); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i64_mask |= (UINT64_C(1) << rd); \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xCC: case 0xCD: case 0xCE: case 0xCF: \
                case 0xD0: case 0xD1: case 0xD2: case 0xD3: \
                { /* CMP.I64 Rd, Ra, Rb -> 0/1 — helper call */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->high_read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->i64_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: \
                case 0xE6: case 0xE7: case 0xE8: case 0xE9: case 0xEA: case 0xEB: { \
                    /* CMP.F32/F64 Rd, Ra, Rb -> 0/1 — helper call */ \
                    if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; \
                    const bool fcmp64 = (op >= 0xE6u); \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    in->decoded.operand_reg[0] = r1; \
                    in->decoded.operand_reg[1] = r2; \
                    in->decoded.operand_count = 2u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    in->i32_write_mask |= (UINT64_C(1) << rd); \
                    if (fcmp64) { \
                        in->high_read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                        in->i64_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                    } \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xFC: { /* PREFIX: extended ops — helper calls */ \
                    if ((size_t)(end - pc) < 1u) { \
                        ESPB_SSA_REJECT; \
                    } \
                    const uint8_t fc_sub = *pc++; \
                    switch (fc_sub) { \
                        case 0x00: { /* MEMORY.INIT data_seg(u32), Rd, Rs, Rn */ \
                            if ((size_t)(end - pc) < 7u || pc[4] >= ESPB_SSA_MAX_REGS || \
                                pc[5] >= ESPB_SSA_MAX_REGS || pc[6] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            r1 = pc[4]; r2 = pc[5]; r3 = pc[6]; pc += 7; \
                            in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | \
                                              (UINT64_C(1) << r3)); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_reg[1] = r2; \
                            in->decoded.operand_reg[2] = r3; \
                            in->decoded.operand_count = 3u; \
                            break; \
                        } \
                        case 0x01: /* DATA.DROP data_seg(u32) */ \
                        case 0x05: { /* ELEM.DROP elem_seg(u32) */ \
                            if ((size_t)(end - pc) < 4u) { \
                                ESPB_SSA_REJECT; \
                            } \
                            pc += 4; \
                            break; \
                        } \
                        case 0x02: case 0x03: { /* MEMORY.COPY/FILL Rd, Rs, Rn */ \
                            if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                                pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            r1 = pc[0]; r2 = pc[1]; r3 = pc[2]; pc += 3; \
                            in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | \
                                              (UINT64_C(1) << r3)); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_reg[1] = r2; \
                            in->decoded.operand_reg[2] = r3; \
                            in->decoded.operand_count = 3u; \
                            break; \
                        } \
                        case 0x04: { /* TABLE.INIT table_idx(u8), elem_seg(u32), Rd, Rs, Rn */ \
                            if ((size_t)(end - pc) < 8u || pc[5] >= ESPB_SSA_MAX_REGS || \
                                pc[6] >= ESPB_SSA_MAX_REGS || pc[7] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            r1 = pc[5]; r2 = pc[6]; r3 = pc[7]; pc += 8; \
                            in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | \
                                              (UINT64_C(1) << r3)); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_reg[1] = r2; \
                            in->decoded.operand_reg[2] = r3; \
                            in->decoded.operand_count = 3u; \
                            break; \
                        } \
                        case 0x06: { /* HEAP_REALLOC Rd, Rptr, Rsize */ \
                            if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                                pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            rd = pc[0]; r1 = pc[1]; r2 = pc[2]; pc += 3; \
                            in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_reg[1] = r2; \
                            in->decoded.operand_count = 2u; \
                            in->write_mask |= (UINT64_C(1) << rd); \
                            in->i32_write_mask |= (UINT64_C(1) << rd); \
                            break; \
                        } \
                        case 0x07: { /* HEAP_FREE Rp */ \
                            if ((size_t)(end - pc) < 1u || pc[0] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            r1 = *pc++; \
                            in->read_mask |= (UINT64_C(1) << r1); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_count = 1u; \
                            break; \
                        } \
                        case 0x08: { /* TABLE.SIZE Rd, table_idx(u8) */ \
                            if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            rd = pc[0]; pc += 2; \
                            in->write_mask |= (UINT64_C(1) << rd); \
                            in->i32_write_mask |= (UINT64_C(1) << rd); \
                            break; \
                        } \
                        case 0x09: { /* HEAP_CALLOC Rd, Rcount, Rsize */ \
                            if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                                pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            rd = pc[0]; r1 = pc[1]; r2 = pc[2]; pc += 3; \
                            in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_reg[1] = r2; \
                            in->decoded.operand_count = 2u; \
                            in->write_mask |= (UINT64_C(1) << rd); \
                            in->i32_write_mask |= (UINT64_C(1) << rd); \
                            break; \
                        } \
                        case 0x0B: { /* HEAP_MALLOC Rd, Rs */ \
                            if ((size_t)(end - pc) < 2u || pc[0] >= ESPB_SSA_MAX_REGS || \
                                pc[1] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            rd = pc[0]; r1 = pc[1]; pc += 2; \
                            in->read_mask |= (UINT64_C(1) << r1); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_count = 1u; \
                            in->write_mask |= (UINT64_C(1) << rd); \
                            in->i32_write_mask |= (UINT64_C(1) << rd); \
                            break; \
                        } \
                        case 0x16: { /* TABLE.COPY tD(u8), tS(u8), Rd, Rs, Rn */ \
                            if ((size_t)(end - pc) < 5u || pc[2] >= ESPB_SSA_MAX_REGS || \
                                pc[3] >= ESPB_SSA_MAX_REGS || pc[4] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            r1 = pc[2]; r2 = pc[3]; r3 = pc[4]; pc += 5; \
                            in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | \
                                              (UINT64_C(1) << r3)); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_reg[1] = r2; \
                            in->decoded.operand_reg[2] = r3; \
                            in->decoded.operand_count = 3u; \
                            break; \
                        } \
                        case 0x17: { /* TABLE.FILL t(u8), Rd, Rval, Rn */ \
                            if ((size_t)(end - pc) < 4u || pc[1] >= ESPB_SSA_MAX_REGS || \
                                pc[2] >= ESPB_SSA_MAX_REGS || pc[3] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            r1 = pc[1]; r2 = pc[2]; r3 = pc[3]; pc += 4; \
                            in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | \
                                              (UINT64_C(1) << r3)); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_reg[1] = r2; \
                            in->decoded.operand_reg[2] = r3; \
                            in->decoded.operand_count = 3u; \
                            break; \
                        } \
                        case 0x18: { /* TABLE.GET Rd, t(u8), Rs */ \
                            if ((size_t)(end - pc) < 3u || pc[0] >= ESPB_SSA_MAX_REGS || \
                                pc[2] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            rd = pc[0]; r1 = pc[2]; pc += 3; \
                            in->read_mask |= (UINT64_C(1) << r1); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_count = 1u; \
                            in->write_mask |= (UINT64_C(1) << rd); \
                            in->i32_write_mask |= (UINT64_C(1) << rd); \
                            break; \
                        } \
                        case 0x19: { /* TABLE.SET t(u8), Rd, Rval */ \
                            if ((size_t)(end - pc) < 3u || pc[1] >= ESPB_SSA_MAX_REGS || \
                                pc[2] >= ESPB_SSA_MAX_REGS) { \
                                ESPB_SSA_REJECT; \
                            } \
                            r1 = pc[1]; r2 = pc[2]; pc += 3; \
                            in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2)); \
                            in->decoded.operand_reg[0] = r1; \
                            in->decoded.operand_reg[1] = r2; \
                            in->decoded.operand_count = 2u; \
                            break; \
                        } \
                        default: \
                            ESPB_SSA_REJECT; \
                    } \
                    sc->has_call = 1u; \
                    break; \
                } \
                case 0xDD: case 0xF6: { /* ATOMIC.RMW.CMPXCHG Rd, Ra, Rexp, Rdes */ \
                    if ((size_t)(end - pc) < 4u || pc[0] >= ESPB_SSA_MAX_REGS || \
                        pc[1] >= ESPB_SSA_MAX_REGS || pc[2] >= ESPB_SSA_MAX_REGS || \
                        pc[3] >= ESPB_SSA_MAX_REGS) { \
                        ESPB_SSA_REJECT; \
                    } \
                    rd = *pc++; r1 = *pc++; r2 = *pc++; r3 = *pc++; \
                    const bool cx_is64 = (op == 0xF6u); \
                    in->read_mask |= ((UINT64_C(1) << r1) | (UINT64_C(1) << r2) | (UINT64_C(1) << r3)); \
                    in->decoded.operand_reg[0] = r1;   /* address */ \
                    in->decoded.operand_reg[1] = r2;   /* expected; redefined with the success flag */ \
                    in->decoded.operand_reg[2] = r3;   /* desired */ \
                    in->decoded.operand_count = 3u; \
                    if (cx_is64) { \
                        in->high_read_mask |= ((UINT64_C(1) << r2) | (UINT64_C(1) << r3)); \
                    } \
                    in->decoded.result_reg[0] = rd; \
                    in->decoded.result_count = 1u; \
                    in->write_mask |= (UINT64_C(1) << rd); \
                    if (cx_is64) in->i64_mask |= (UINT64_C(1) << rd); \
                    else in->i32_write_mask |= (UINT64_C(1) << rd); \
                    sc->has_call = 1u; \
                    break; \
                } \
                default: \
                    ESPB_SSA_LOGD("[SSA-REJECT-OP] func=%u offset=%u opcode=0x%02x code_size=%u\n", \
                           (unsigned)func_idx, (unsigned)in->offset, (unsigned)op, \
                           (unsigned)body->code_size); \
                    ESPB_SSA_REJECT; \
            } \
            in->decoded.result_reg[0] = rd; \
            in->decoded.result_count = (in->write_mask != 0u) ? 1u : 0u; \
            in->target_offset = (uint16_t)(pc - body->code); \
            if (in->decoded.branch_kind == 1u || in->decoded.branch_kind == 2u) { \
                int32_t target = (int32_t)in->offset + (int32_t)rel; \
                if (target < 0 || target > (int32_t)body->code_size) { \
                    ESPB_SSA_REJECT; \
                } \
                in->target_offset = (uint16_t)target; \
                if (target == (int32_t)body->code_size) { \
                    in->read_mask |= 0x0001u; \
                    in->high_read_mask |= 0x01u; \
                    if (op == 0x02u) { \
                        in->decoded.operand_reg[0] = 0u; \
                        in->decoded.operand_count = 1u; \
                    } else { \
                        in->decoded.operand_reg[1] = 0u; \
                        in->decoded.operand_count = 2u; \
                    } \
                } \
            } \
        } \
        /* Legacy modules may reference registers beyond header fe_max_reg_used \
         * (old translators under-reported metadata); the decode guards above \
         * only enforce the ESPB_SSA_MAX_REGS array bound. Derive the real \
         * register count from the decoded masks before width materialization. */ \
        uint64_t seen_regs = 0u; \
        for (uint16_t ii = 0; ii < fe_insn_count; ++ii) { \
            seen_regs |= sc->insns[ii].read_mask | sc->insns[ii].write_mask | \
                         sc->insns[ii].high_read_mask | sc->insns[ii].i32_write_mask | \
                         sc->insns[ii].i64_mask; \
        } \
        uint8_t true_max = 0u; \
        while (true_max < (ESPB_SSA_MAX_REGS - 1u) && \
               (seen_regs >> (true_max + 1u)) != 0u) { \
            ++true_max; \
        } \
        if ((uint16_t)(true_max + 1u) > fe_reg_count) { \
            fe_reg_count = (uint8_t)(true_max + 1u); \
            fe_max_reg_used = (uint8_t)(fe_reg_count - 1u); \
        } \
        for (uint16_t ii = 0; ii < fe_insn_count; ++ii) { \
            if (!espb_jit_analysis_materialize_widths(&sc->insns[ii], fe_max_reg_used)) { \
                ESPB_SSA_REJECT; \
            } \
        } \
        /* Cross-check the decoded offsets against the shared authoritative \
         * operand-size table: the SSA decoder must consume every instruction as \
         * 1 + operand bytes and never accept an opcode outside the runtime \
         * contract (variable-length 0x04/0x09/0xFC are rejected above). */ \
        { \
            size_t expected_offset = 0u; \
            for (uint16_t i = 0; i < fe_insn_count; ++i) { \
                const uint8_t table_op = sc->insns[i].decoded.opcode; \
                if (sc->insns[i].offset != expected_offset) { \
                    ESPB_SSA_REJECT; \
                } \
                if (table_op == 0x04u) { \
                    /* BR_TABLE: 1 + 1 + 2 + N*2 + 2, N recorded during decode. */ \
                    expected_offset = (size_t)sc->insns[i].offset + 1u + 3u + \
                                      (size_t)sc->insns[i].decoded.branch_target_count * 2u + 2u; \
                } else if (espb_jit_opcode_operand_size(table_op) == ESPB_JIT_OPCODE_OPERAND_UNKNOWN) { \
                    /* 0x09 CALL_IMPORT (+ optional 0xAA typed-variadic tail) and \
                     * 0xFC extended prefix are variable-length but decodable: \
                     * decode consumed the exact byte count, mirrored in \
                     * target_offset. */ \
                    expected_offset = (size_t)sc->insns[i].target_offset; \
                } else { \
                    expected_offset = (size_t)sc->insns[i].offset + 1u + \
                                      espb_jit_opcode_operand_size(table_op); \
                } \
            } \
            if (expected_offset != body->code_size) { \
                ESPB_SSA_REJECT; \
            } \
        } \
        if (fe_insn_count == 0u || !espb_jit_analysis_validate_operands(sc->insns, fe_insn_count, fe_max_reg_used)) { \
            ESPB_SSA_REJECT; \
        } \
 \
        /* Resolve branch target byte offsets -> decoded instruction indices. */ \
        for (uint16_t i = 0; i < fe_insn_count; ++i) { \
            EspbJitAnalysisInsn *bi = &sc->insns[i]; \
            if (bi->decoded.branch_kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) { \
                /* Layout: [0x04][ridx u8][count u16][(N+1) x i16], the last entry \
                 * being the default; every rel is relative to the table end. */ \
                const uint16_t n = bi->decoded.branch_target_count; \
                const int32_t table_end = (int32_t)bi->offset + 4 + (int32_t)n * 2 + 2; \
                for (uint16_t k = 0; k <= (uint16_t)n; ++k) { \
                    int16_t rel; \
                    memcpy(&rel, body->code + bi->offset + 4u + (size_t)k * 2u, sizeof(rel)); \
                    const int32_t target = table_end + (int32_t)rel; \
                    if (target < 0 || target >= (int32_t)body->code_size) { \
                        ESPB_SSA_REJECT; \
                    } \
                    int16_t target_idx = -1; \
                    for (uint16_t j = 0; j < fe_insn_count; ++j) { \
                        if (sc->insns[j].offset == target) { target_idx = (int16_t)j; break; } \
                    } \
                    if (target_idx < 0) { ESPB_SSA_REJECT; } \
                    if (k < (uint16_t)n) { \
                        bi->decoded.branch_targets[k] = target_idx; \
                    } else { \
                        bi->decoded.target_index = target_idx; \
                    } \
                } \
                continue; \
            } \
            if (bi->decoded.branch_kind != 1u && bi->decoded.branch_kind != 2u) continue; \
            if (bi->target_offset == body->code_size) continue; \
            int16_t target_idx = -1; \
            for (uint16_t j = 0; j < fe_insn_count; ++j) { \
                if (sc->insns[j].offset == bi->target_offset) { \
                    target_idx = (int16_t)j; \
                    break; \
                } \
            } \
            if (target_idx < 0) { ESPB_SSA_REJECT; } \
            bi->decoded.target_index = target_idx; \
        } \
 \
        if (!espb_jit_analysis_build_reachable(sc->insns, fe_insn_count, sc->reachable_insns, sc->queue)) { \
            ESPB_SSA_REJECT; \
        } \
 \
        /* Compute register widths from reachable instructions; reject mixed-width slots. */ \
        for (uint16_t i = 0; i < fe_insn_count; ++i) { \
            if (!espb_jit_analysis_reachable(sc->reachable_insns, i)) continue; \
            fe_agg_i64_mask |= sc->insns[i].i64_mask; \
        } \
        /* \
         * A bytecode register is a mutable storage slot, not a fixed-width SSA \
         * value. Different definitions may legitimately change width (for \
         * example an I32 loop counter sharing a slot with an I64 temporary). \
         * The SSA builder below validates each definition/use width separately; \
         * only the default slot width remains the widest observed representation. \
         */ \
        for (uint8_t r = 0; r < fe_reg_count; ++r) { \
            const bool is_64 = (fe_agg_i64_mask & (UINT64_C(1) << r)) != 0u; \
            sc->register_types[r] = is_64 ? 2u : 1u; \
            sc->register_widths[r] = is_64 ? 64u : 32u; \
        } \
 \
        /* Identify uninitialized locals read before any definite write. */ \
        const uint64_t arg_mask = (num_args >= 64u) ? UINT64_MAX : ((UINT64_C(1) << num_args) - 1u); \
        if (!espb_jit_analysis_definite_init(sc->insns, fe_insn_count, sc->reachable_insns, arg_mask, sc->in_mask, sc->initialized)) { \
            ESPB_SSA_REJECT; \
        } \
        uint64_t fe_zero_mask = 0u; \
        for (uint16_t i = 0; i < fe_insn_count; ++i) { \
            if (!espb_jit_analysis_reachable(sc->reachable_insns, i)) continue; \
            fe_zero_mask |= sc->insns[i].read_mask & ~sc->in_mask[i]; \
        } \
        fe_zero_mask &= ~arg_mask; \
        const uint64_t valid_mask = (fe_reg_count >= 64u) ? UINT64_MAX : ((UINT64_C(1) << fe_reg_count) - 1u); \
        fe_zero_mask &= valid_mask; \
        /* Only arguments and locals read before a definite write need entry SSA values. */ \
        const uint64_t fe_entry_mask = arg_mask | fe_zero_mask; \
        EspbJitRegMask ssa_entry_mask; \
        espb_jit_reg_mask_zero(&ssa_entry_mask); \
        for (uint8_t r = 0; r < fe_reg_count; ++r) \
            if ((fe_entry_mask >> r) & 1u) espb_jit_reg_mask_set(&ssa_entry_mask, r); \
 \
        /* 2. Build pruned SSA IR. */ \
        sc->ws = (EspbJitIRBuildWorkspace){ \
            .blocks = sc->blocks, \
            .block_capacity = ESPB_SSA_MAX_BLOCKS, \
            .instruction_capacity = ESPB_SSA_MAX_INSNS, \
            .reachable_insns_byte_capacity = sizeof(sc->reachable_insns), \
            .leaders_byte_capacity = sizeof(sc->leaders), \
            .queue_capacity = ESPB_SSA_MAX_INSNS, \
            .register_capacity = ESPB_SSA_MAX_REGS, \
            .out_value_capacity = ESPB_JIT_SSA_OUT_VALUE_CAPACITY(sc), \
            .frontier_offset_capacity = ESPB_SSA_MAX_BLOCKS + 1u, \
            .frontier_edge_capacity = ESPB_SSA_MAX_FRONTIER, \
            .frontier_cursor_capacity = ESPB_SSA_MAX_BLOCKS, \
            .frontier_mark_capacity = ESPB_SSA_MAX_BLOCKS, \
            .reachable_insns = sc->reachable_insns, \
            .leaders = sc->leaders, \
            .phi_queued = sc->phi_queued, \
            .processed = sc->processed, \
            .queue = sc->queue, \
            .insn_to_block = sc->insn_to_block, \
            .rpo_index = sc->rpo_index, \
            .idom = sc->idom, \
            .def_mask = sc->def_mask, \
            .phi_mask = sc->phi_mask, \
            .phi_worklist = sc->phi_worklist, \
            .phi_regs = sc->phi_regs, \
            .current = sc->current, \
            .out_values = sc->out_values, \
            .frontier_offsets = sc->frontier_offsets, \
            .frontier_cursor = sc->frontier_cursor, \
            .frontier_blocks = sc->frontier_blocks, \
            .frontier_marks = sc->frontier_marks, \
            .use_masks = sc->use_masks, \
            .live_in_masks = sc->live_in_masks, \
            .insns = sc->ir_insns, \
            .semantics = sc->semantics, \
            .phis = sc->phis, \
            .phi_capacity = ESPB_SSA_MAX_PHIS, \
            .phi_inputs = sc->phi_inputs, \
            .phi_input_capacity = ESPB_SSA_MAX_PHI_INPUTS, \
            .values = sc->values, \
            .value_capacity = ESPB_SSA_MAX_VALUES \
        }; \
 \
        uint16_t fe_block_count = 0u, fe_value_count = 0u; \
        EspbJitIR fe_ir = {0}; \
        if (!espb_jit_ir_build_ssa_strided_ex( \
                sc->insns, sizeof(sc->insns[0]), offsetof(EspbJitAnalysisInsn, decoded), \
                fe_insn_count, fe_reg_count, ssa_entry_mask, sc->register_types, sc->register_widths, \
                true, &sc->ws, &fe_block_count, &fe_value_count, &fe_ir)) { \
            ESPB_SSA_LOGD("[SSA-BUILD-REJECT] func=%u stage=%u detail=%u insns=%u regs=%u\n", \
                   (unsigned)func_idx, (unsigned)sc->ws.failure_stage, \
                   (unsigned)sc->ws.failure_detail, \
                   (unsigned)fe_insn_count, (unsigned)fe_reg_count); \
            ESPB_SSA_REJECT; \
        } \
 \
        uint32_t position_count = 0u; \
        if (!espb_jit_ir_compute_cfg_idom_compact( \
                sc->blocks, fe_block_count, sc->cfg_visited, sc->cfg_stack, \
                sc->cfg_stack_edge, sc->cfg_postorder, sc->rpo_index, sc->idom) || \
            !espb_jit_ir_build_rpo_subslot_intervals( \
                &fe_ir, sc->rpo_index, ESPB_SSA_MAX_BLOCKS, \
                sc->block_positions, ESPB_SSA_MAX_BLOCKS, \
                sc->intervals, ESPB_SSA_MAX_VALUES, &position_count)) { \
            ESPB_SSA_REJECT; \
        } \
 \
        /* Extend live intervals across loop backedges using exact SSA CFG liveness. */ \
        const size_t words_per_block = ((size_t)fe_value_count + 63u) / 64u; \
        if (words_per_block > 0u) { \
            const size_t live_words = (size_t)fe_block_count * words_per_block; \
            const size_t scratch_words = espb_jit_ir_liveness_scratch_words(fe_block_count, fe_value_count); \
            uint64_t *live_buf = (uint64_t *)heap_caps_calloc( \
                scratch_words + live_words * 2u, sizeof(uint64_t), MALLOC_CAP_8BIT); \
            if (!live_buf) { ESPB_SSA_REJECT; } \
            uint64_t *live_scratch = live_buf; \
            uint64_t *live_in = live_buf + scratch_words; \
            uint64_t *live_out = live_in + live_words; \
            if (!espb_jit_ir_liveness(&fe_ir, live_scratch, live_in, live_out)) { \
                heap_caps_free(live_buf); \
                ESPB_SSA_REJECT; \
            } \
            for (uint16_t b = 0; b < fe_block_count; ++b) { \
                const uint32_t end_pos = \
                    (sc->block_positions[b] + (uint32_t)fe_ir.blocks[b].insn_count + 1u) * 2u; \
                const uint64_t *out_row = &live_out[(size_t)b * words_per_block]; \
                for (size_t w = 0; w < words_per_block; ++w) { \
                    uint64_t bits = out_row[w]; \
                    while (bits != 0u) { \
                        const uint32_t bit = (uint32_t)__builtin_ctzll(bits); \
                        const uint16_t v = (uint16_t)(w * 64u + bit); \
                        if (v < fe_value_count && sc->intervals[v].last < end_pos) \
                            sc->intervals[v].last = end_pos; \
                        bits &= bits - 1u; \
                    } \
                } \
            } \
            heap_caps_free(live_buf); \
        } \
 \
        /* Mark SSA values live across an emitted machine call so the allocator \
           keeps them in callee-saved registers or spill slots. */ \
        if (!espb_jit_ir_mark_call_crossings_pred( \
                &fe_ir, sc->block_positions, ESPB_SSA_MAX_BLOCKS, \
                sc->intervals, ESPB_SSA_MAX_VALUES, \
                sc->crosses_call, ESPB_SSA_MAX_VALUES, \
                ESPB_SSA_MAY_CALL_FN)) { \
            ESPB_SSA_REJECT; \
        } \
 \
        /* Count SSA uses for CMP+BR_IF single-use fusion. */ \
        for (uint16_t i = 0; i < fe_insn_count; ++i) { \
            if (sc->insn_to_block[i] == ESPB_JIT_IR_NO_BLOCK) continue; \
            for (uint8_t opi = 0; opi < fe_ir.insns[i].operand_count; ++opi) { \
                const uint16_t uv = fe_ir.insns[i].operand[opi]; \
                if (uv < fe_value_count && sc->use_counts[uv] < UINT16_MAX) sc->use_counts[uv]++; \
            } \
        } \
        for (uint16_t p = 0; p < fe_ir.phi_count; ++p) { \
            for (uint16_t k = 0; k < fe_ir.phis[p].input_count; ++k) { \
                const uint16_t uv = fe_ir.phi_inputs[fe_ir.phis[p].first_input + k].value; \
                if (uv < fe_value_count && sc->use_counts[uv] < UINT16_MAX) sc->use_counts[uv]++; \
            } \
        } \
 \
        /* 3. Allocate physical registers & spill slots directly over SSA intervals. */ \
        uint16_t fe_spill_count = 0u; \
        uint32_t fe_used_callee_saved = 0u; \
        if (!ESPB_SSA_ALLOCATE_FN( \
                &fe_ir, sc->intervals, fe_value_count, sc->crosses_call, \
                sc->order, ESPB_SSA_MAX_VALUES, \
                sc->active, ESPB_SSA_MAX_VALUES, \
                sc->physical_lo, sc->physical_hi, ESPB_SSA_MAX_VALUES, \
                sc->spill_slots, ESPB_SSA_MAX_VALUES, \
                &fe_spill_count, &fe_used_callee_saved) || \
            !espb_jit_ir_validate_allocation( \
                sc->intervals, fe_value_count, sc->physical_lo, sc->physical_hi, \
                sc->spill_slots, ESPB_JIT_SSA_NO_PHYS, ESPB_JIT_SSA_NO_SPILL)) { \
            ESPB_SSA_REJECT; \
        } \
    (reg_count) = fe_reg_count; \
    (max_reg_used) = fe_max_reg_used; \
    (insn_count) = fe_insn_count; \
    (block_count) = fe_block_count; \
    (value_count) = fe_value_count; \
    (entry_mask) = fe_entry_mask; \
    (zero_mask) = fe_zero_mask; \
    (spill_count) = fe_spill_count; \
    (used_callee_saved) = fe_used_callee_saved; \
    (agg_i64_mask) = fe_agg_i64_mask; \
    (ir) = fe_ir; \
} while (0)

#endif /* ESPB_JIT_SSA_PIPELINE_H */
