#ifndef ESPB_JIT_SSA_ALLOC_H
#define ESPB_JIT_SSA_ALLOC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "espb_jit_ir.h"

#define ESPB_JIT_SSA_NO_PHYS 0xFFu
#define ESPB_JIT_SSA_NO_SPILL UINT16_MAX

/*
 * ISA-neutral linear-scan allocation for 32-bit SSA values.
 *
 * The caller supplies the ABI-aware physical pool and marks values that are
 * live across calls. Such values are assigned only callee-saved registers;
 * other values prefer caller-saved registers. A reserved return register is
 * excluded from the pool so the code generator can materialize the ABI return
 * move at the exit. 64-bit values are rejected until pair allocation exists.
 *
 * All arrays are caller-owned and sized to value_count. No heap, recursion,
 * variable-length arrays, or hidden scratch is used.
 */
static inline bool espb_jit_ssa_allocate_i32(
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t callee_saved_mask, bool reserve_return_register,
    uint8_t return_register,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_map, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    if (out_spill_count) *out_spill_count = 0u;
    if (out_used_callee_saved) *out_used_callee_saved = 0u;
    if (!out_spill_count || !out_used_callee_saved ||
        (value_count && (!intervals || !crosses_call || !order || !active ||
                         !physical_map || !spill_slots)) ||
        order_capacity < value_count || active_capacity < value_count ||
        physical_capacity < value_count || spill_capacity < value_count ||
        (pool_count && !physical_pool) || pool_count > 32u ||
        (reserve_return_register && return_register >= 32u))
        return false;

    uint32_t pool_mask = 0u;
    for (uint8_t p = 0; p < pool_count; ++p) {
        const uint8_t reg = physical_pool[p];
        if (reg >= 32u || (pool_mask & (UINT32_C(1) << reg))) return false;
        pool_mask |= UINT32_C(1) << reg;
    }
    if (reserve_return_register &&
        !(pool_mask & (UINT32_C(1) << return_register))) return false;

    for (uint16_t v = 0; v < value_count; ++v) {
        if (intervals[v].width != 32u ||
            intervals[v].first > intervals[v].last ||
            crosses_call[v] > 1u) return false;
        physical_map[v] = ESPB_JIT_SSA_NO_PHYS;
        spill_slots[v] = ESPB_JIT_SSA_NO_SPILL;
        order[v] = v;
    }

    /* Stable insertion sort by start position, then end position. */
    for (uint16_t i = 1u; i < value_count; ++i) {
        const uint16_t value = order[i];
        uint16_t j = i;
        while (j != 0u) {
            const uint16_t prev = order[j - 1u];
            if (intervals[prev].first < intervals[value].first ||
                (intervals[prev].first == intervals[value].first &&
                 intervals[prev].last <= intervals[value].last)) break;
            order[j] = prev;
            --j;
        }
        order[j] = value;
    }

    uint16_t active_count = 0u, spill_count = 0u;
    for (uint16_t oi = 0; oi < value_count; ++oi) {
        const uint16_t current = order[oi];
        const uint32_t start = intervals[current].first;

        /* Expire intervals only when their inclusive end is before start. */
        for (uint16_t a = 0; a < active_count;) {
            const uint16_t value = active[a];
            if (intervals[value].last < start) {
                active[a] = active[--active_count];
            } else {
                ++a;
            }
        }

        int chosen_pool_index = -1;
        for (uint8_t pass = 0; pass < 2u && chosen_pool_index < 0; ++pass) {
            for (uint8_t p = 0; p < pool_count; ++p) {
                const uint8_t reg = physical_pool[p];
                const bool callee_saved =
                    (callee_saved_mask & (UINT32_C(1) << reg)) != 0u;
                if (reserve_return_register && reg == return_register) continue;
                if (crosses_call[current] && !callee_saved) continue;
                if (!crosses_call[current] && pass == 0u && callee_saved) continue;
                if (!crosses_call[current] && pass == 1u && !callee_saved) continue;
                bool used = false;
                for (uint16_t a = 0; a < active_count; ++a)
                    if (physical_map[active[a]] == reg) { used = true; break; }
                if (!used) { chosen_pool_index = p; break; }
            }
        }

        if (chosen_pool_index >= 0) {
            physical_map[current] = physical_pool[chosen_pool_index];
            active[active_count++] = current;
            continue;
        }

        /* No free compatible register: evict the longest-lived eligible one. */
        int victim_index = -1;
        uint32_t victim_end = 0u;
        for (uint16_t a = 0; a < active_count; ++a) {
            const uint16_t value = active[a];
            const uint8_t reg = physical_map[value];
            const bool callee_saved =
                (callee_saved_mask & (UINT32_C(1) << reg)) != 0u;
            if (crosses_call[current] && !callee_saved) continue;
            if (victim_index < 0 || intervals[value].last > victim_end) {
                victim_index = (int)a;
                victim_end = intervals[value].last;
            }
        }

        if (victim_index >= 0 && victim_end > intervals[current].last) {
            const uint16_t victim = active[victim_index];
            const uint8_t reg = physical_map[victim];
            if (spill_count == ESPB_JIT_SSA_NO_SPILL) return false;
            spill_slots[victim] = spill_count++;
            physical_map[victim] = ESPB_JIT_SSA_NO_PHYS;
            active[victim_index] = active[--active_count];
            physical_map[current] = reg;
            active[active_count++] = current;
        } else {
            if (spill_count == ESPB_JIT_SSA_NO_SPILL) return false;
            spill_slots[current] = spill_count++;
        }
    }

    uint32_t used_callee = 0u;
    for (uint16_t v = 0; v < value_count; ++v) {
        if (physical_map[v] == ESPB_JIT_SSA_NO_PHYS) continue;
        const uint8_t reg = physical_map[v];
        if (callee_saved_mask & (UINT32_C(1) << reg))
            used_callee |= UINT32_C(1) << reg;
    }
    *out_spill_count = spill_count;
    *out_used_callee_saved = used_callee;
    return true;
}

/*
 * RV32 allocator with two-register values. A 64-bit SSA value receives an
 * atomic low/high GPR pair; if two compatible registers are not simultaneously
 * free it is spilled as one 64-bit slot. Pair pressure spills the current pair
 * rather than evicting multiple live intervals.
 */
static inline bool espb_jit_ssa_allocate_values(
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t callee_saved_mask, uint32_t reserved_phys_mask,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    if (out_spill_count) *out_spill_count = 0u;
    if (out_used_callee_saved) *out_used_callee_saved = 0u;
    if (!out_spill_count || !out_used_callee_saved ||
        (value_count && (!intervals || !crosses_call || !order || !active ||
                         !physical_lo || !physical_hi || !spill_slots)) ||
        order_capacity < value_count || active_capacity < value_count ||
        physical_capacity < value_count || spill_capacity < value_count ||
        (pool_count && !physical_pool) || pool_count > 32u)
        return false;

    uint32_t pool_mask = 0u;
    for (uint8_t p = 0; p < pool_count; ++p) {
        const uint8_t reg = physical_pool[p];
        if (reg >= 32u || (pool_mask & (UINT32_C(1) << reg))) return false;
        pool_mask |= UINT32_C(1) << reg;
    }
    if (reserved_phys_mask & ~pool_mask) return false;

    for (uint16_t v = 0; v < value_count; ++v) {
        if ((intervals[v].width != 32u && intervals[v].width != 64u) ||
            intervals[v].first > intervals[v].last || crosses_call[v] > 1u)
            return false;
        physical_lo[v] = ESPB_JIT_SSA_NO_PHYS;
        physical_hi[v] = ESPB_JIT_SSA_NO_PHYS;
        spill_slots[v] = ESPB_JIT_SSA_NO_SPILL;
        order[v] = v;
    }
    for (uint16_t i = 1u; i < value_count; ++i) {
        const uint16_t value = order[i];
        uint16_t j = i;
        while (j != 0u) {
            const uint16_t prev = order[j - 1u];
            if (intervals[prev].first < intervals[value].first ||
                (intervals[prev].first == intervals[value].first &&
                 intervals[prev].last <= intervals[value].last)) break;
            order[j] = prev; --j;
        }
        order[j] = value;
    }

    uint16_t active_count = 0u, spill_count = 0u;
    for (uint16_t oi = 0; oi < value_count; ++oi) {
        const uint16_t current = order[oi];
        const uint32_t start = intervals[current].first;
        for (uint16_t a = 0; a < active_count;) {
            const uint16_t v = active[a];
            if (intervals[v].last < start)
                active[a] = active[--active_count];
            else
                ++a;
        }

        uint8_t free_regs[2] = {ESPB_JIT_SSA_NO_PHYS,
                                ESPB_JIT_SSA_NO_PHYS};
        uint8_t free_count = 0u;
        const uint8_t pass_count = crosses_call[current] ? 1u : 2u;
        for (uint8_t pass = 0; pass < pass_count && free_count < 2u; ++pass) {
            for (uint8_t p = 0; p < pool_count && free_count < 2u; ++p) {
                const uint8_t reg = physical_pool[p];
                const uint32_t bit = UINT32_C(1) << reg;
                const bool saved = (callee_saved_mask & bit) != 0u;
                if (reserved_phys_mask & bit) continue;
                if (crosses_call[current] && !saved) continue;
                if (!crosses_call[current] && pass == 0u && saved) continue;
                if (!crosses_call[current] && pass == 1u && !saved) continue;
                if (free_count != 0u && free_regs[0] == reg) continue;
                bool used = false;
                for (uint16_t a = 0; a < active_count; ++a) {
                    const uint16_t v = active[a];
                    if (physical_lo[v] == reg || physical_hi[v] == reg) {
                        used = true; break;
                    }
                }
                if (!used) free_regs[free_count++] = reg;
            }
        }

        const uint8_t needed = intervals[current].width == 64u ? 2u : 1u;
        if (free_count >= needed) {
            physical_lo[current] = free_regs[0];
            if (needed == 2u) physical_hi[current] = free_regs[1];
            active[active_count++] = current;
            continue;
        }

        if (needed == 1u) {
            int victim_index = -1;
            uint32_t victim_end = 0u;
            uint8_t victim_reg = ESPB_JIT_SSA_NO_PHYS;
            for (uint16_t a = 0; a < active_count; ++a) {
                const uint16_t v = active[a];
                const uint8_t regs[2] = {physical_lo[v], physical_hi[v]};
                uint8_t candidate = ESPB_JIT_SSA_NO_PHYS;
                for (uint8_t k = 0; k < 2u; ++k) {
                    const uint8_t reg = regs[k];
                    if (reg == ESPB_JIT_SSA_NO_PHYS) continue;
                    const uint32_t bit = UINT32_C(1) << reg;
                    if (crosses_call[current] &&
                        !(callee_saved_mask & bit)) continue;
                    candidate = reg; break;
                }
                if (candidate == ESPB_JIT_SSA_NO_PHYS) continue;
                if (victim_index < 0 || intervals[v].last > victim_end) {
                    victim_index = (int)a;
                    victim_end = intervals[v].last;
                    victim_reg = candidate;
                }
            }
            if (victim_index >= 0 && victim_end > intervals[current].last) {
                const uint16_t victim = active[victim_index];
                if (spill_count == ESPB_JIT_SSA_NO_SPILL) return false;
                spill_slots[victim] = spill_count++;
                physical_lo[victim] = ESPB_JIT_SSA_NO_PHYS;
                physical_hi[victim] = ESPB_JIT_SSA_NO_PHYS;
                active[victim_index] = active[--active_count];
                physical_lo[current] = victim_reg;
                active[active_count++] = current;
                continue;
            }
        }

        if (spill_count == ESPB_JIT_SSA_NO_SPILL) return false;
        spill_slots[current] = spill_count++;
    }

    uint32_t used_saved = 0u;
    for (uint16_t v = 0; v < value_count; ++v) {
        const uint8_t regs[2] = {physical_lo[v], physical_hi[v]};
        for (uint8_t k = 0; k < 2u; ++k) {
            const uint8_t reg = regs[k];
            if (reg != ESPB_JIT_SSA_NO_PHYS &&
                (callee_saved_mask & (UINT32_C(1) << reg)))
                used_saved |= UINT32_C(1) << reg;
        }
    }
    *out_spill_count = spill_count;
    *out_used_callee_saved = used_saved;
    return true;
}

/*
 * Native SSA ABI wrapper. Both a0/a1 are reserved for the return value pair;
 * code generation performs the final scalar/pair move at function exit.
 */
static inline bool espb_jit_ssa_allocate_native(
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    static const uint8_t pool[16] = {
        10, 11, 12, 13, 14, 15, 16, 17,
        19, 20, 21, 22, 23, 24, 25, 26
    };
    const uint32_t callee_saved =
        (UINT32_C(1) << 19) | (UINT32_C(1) << 20) |
        (UINT32_C(1) << 21) | (UINT32_C(1) << 22) |
        (UINT32_C(1) << 23) | (UINT32_C(1) << 24) |
        (UINT32_C(1) << 25) | (UINT32_C(1) << 26);
    const uint32_t reserved_return_pair =
        (UINT32_C(1) << 10) | (UINT32_C(1) << 11);
    return espb_jit_ssa_allocate_values(
        intervals, value_count, crosses_call, pool, 16u, callee_saved,
        reserved_return_pair, order, order_capacity, active, active_capacity,
        physical_lo, physical_hi, physical_capacity, spill_slots,
        spill_capacity, out_spill_count, out_used_callee_saved);
}

/*
 * Concrete ESPB RV32 register policy. x10/a0 is reserved for the function
 * return move; x19-x26/s3-s10 are callee-saved and the remaining pool entries
 * are caller-saved argument/temporary registers.
 */
static inline bool espb_riscv_ssa_allocate(
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_map, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    static const uint8_t pool[16] = {
        10, 11, 12, 13, 14, 15, 16, 17,
        19, 20, 21, 22, 23, 24, 25, 26
    };
    const uint32_t callee_saved =
        (UINT32_C(1) << 19) | (UINT32_C(1) << 20) |
        (UINT32_C(1) << 21) | (UINT32_C(1) << 22) |
        (UINT32_C(1) << 23) | (UINT32_C(1) << 24) |
        (UINT32_C(1) << 25) | (UINT32_C(1) << 26);
    return espb_jit_ssa_allocate_i32(
        intervals, value_count, crosses_call, pool, 16u, callee_saved,
        true, 10u, order, order_capacity, active, active_capacity,
        physical_map, physical_capacity, spill_slots, spill_capacity,
        out_spill_count, out_used_callee_saved);
}


/*
 * RV32C-aware native SSA linear-scan allocator with PHI and dying-input
 * coalescing hints. Keeps a0/a1 reserved for ABI return, t0-t2/t6 for codegen
 * scratch/v_regs, and s0-s2 untouched. Allocates RVC prime caller-saved
 * registers (a2-a5) first, then a6-a7/t3-t5, then callee-saved s3-s10.
 */
static inline bool espb_jit_ssa_allocate_values_hinted_skip_policy_u(
    const EspbJitIR *ir,
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call, const uint8_t *skip_mask,
    const uint16_t *use_counts,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t callee_saved_mask, uint32_t noncall_callee_saved_mask,
    uint32_t reserved_phys_mask,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    if (out_spill_count) *out_spill_count = 0u;
    if (out_used_callee_saved) *out_used_callee_saved = 0u;
    if (!out_spill_count || !out_used_callee_saved || !physical_pool ||
        pool_count == 0u || pool_count > 32u) return false;
    if (value_count && (!intervals || !crosses_call || !order || !active ||
                        !physical_lo || !physical_hi || !spill_slots))
        return false;
    if (order_capacity < value_count || active_capacity < value_count ||
        physical_capacity < value_count || spill_capacity < value_count)
        return false;

    uint32_t seen = 0u;
    for (uint8_t p = 0; p < pool_count; ++p) {
        const uint8_t reg = physical_pool[p];
        if (reg >= 32u || reg == 0u) return false;
        const uint32_t bit = UINT32_C(1) << reg;
        if (seen & bit) return false;
        seen |= bit;
    }

    for (uint16_t v = 0; v < value_count; ++v) {
        if ((intervals[v].width != 32u && intervals[v].width != 64u) ||
            intervals[v].first > intervals[v].last ||
            crosses_call[v] > 1u) return false;
        physical_lo[v] = ESPB_JIT_SSA_NO_PHYS;
        physical_hi[v] = ESPB_JIT_SSA_NO_PHYS;
        spill_slots[v] = ESPB_JIT_SSA_NO_SPILL;
        order[v] = v;
    }
    for (uint16_t i = 1u; i < value_count; ++i) {
        const uint16_t value = order[i];
        uint16_t j = i;
        while (j != 0u) {
            const uint16_t prev = order[j - 1u];
            if (intervals[prev].first < intervals[value].first ||
                (intervals[prev].first == intervals[value].first &&
                 intervals[prev].last <= intervals[value].last)) break;
            order[j] = prev; --j;
        }
        order[j] = value;
    }

    uint16_t active_count = 0u, spill_count = 0u;
    for (uint16_t oi = 0; oi < value_count; ++oi) {
        const uint16_t current = order[oi];
        if (skip_mask && skip_mask[current]) continue;
        const uint32_t start = intervals[current].first;
        for (uint16_t a = 0; a < active_count;) {
            const uint16_t v = active[a];
            if (intervals[v].last < start)
                active[a] = active[--active_count];
            else
                ++a;
        }

        uint32_t free_mask = 0u;
        uint8_t free_regs[32];
        uint8_t free_count = 0u;
        const uint8_t pass_count = crosses_call[current] ? 1u : 2u;
        for (uint8_t pass = 0; pass < pass_count; ++pass) {
            for (uint8_t p = 0; p < pool_count; ++p) {
                const uint8_t reg = physical_pool[p];
                const uint32_t bit = UINT32_C(1) << reg;
                const bool saved = (callee_saved_mask & bit) != 0u;
                if (reserved_phys_mask & bit) continue;
                if (crosses_call[current] && !saved) continue;
                if (!crosses_call[current] && pass == 0u && saved) continue;
                if (!crosses_call[current] && pass == 1u &&
                    !(noncall_callee_saved_mask & bit)) continue;
                if (free_mask & bit) continue;
                bool used = false;
                for (uint16_t a = 0; a < active_count; ++a) {
                    const uint16_t v = active[a];
                    if (physical_lo[v] == reg || physical_hi[v] == reg) {
                        used = true; break;
                    }
                }
                if (!used) {
                    free_mask |= bit;
                    free_regs[free_count++] = reg;
                }
            }
        }

        const uint8_t needed = intervals[current].width == 64u ? 2u : 1u;
        if (free_count >= needed) {
            uint8_t chosen_lo = free_regs[0];
            uint8_t chosen_hi = needed == 2u ? free_regs[1] : ESPB_JIT_SSA_NO_PHYS;

            /* Collect up to one coalescing hint pair from IR:
               1) PHI result <-> already-allocated PHI input, or vice-versa;
               2) dying operand[0] (enables 2-byte RVC in-place ALU on RV32C). */
            if (ir && current < ir->value_count) {
                uint8_t hint_lo = ESPB_JIT_SSA_NO_PHYS;
                uint8_t hint_hi = ESPB_JIT_SSA_NO_PHYS;
                for (uint16_t p = 0; p < ir->phi_count &&
                                     hint_lo == ESPB_JIT_SSA_NO_PHYS; ++p) {
                    const EspbJitIRPhi *phi = &ir->phis[p];
                    if (phi->result == current) {
                        for (uint16_t k = 0; k < phi->input_count; ++k) {
                            const uint16_t iv = ir->phi_inputs[phi->first_input + k].value;
                            if (iv < value_count && physical_lo[iv] != ESPB_JIT_SSA_NO_PHYS) {
                                hint_lo = physical_lo[iv];
                                hint_hi = physical_hi[iv];
                                break;
                            }
                        }
                    } else if (physical_lo[phi->result] != ESPB_JIT_SSA_NO_PHYS) {
                        for (uint16_t k = 0; k < phi->input_count; ++k) {
                            if (ir->phi_inputs[phi->first_input + k].value == current) {
                                hint_lo = physical_lo[phi->result];
                                hint_hi = physical_hi[phi->result];
                                break;
                            }
                        }
                    }
                }
                if (hint_lo == ESPB_JIT_SSA_NO_PHYS) {
                    const uint16_t def_insn = ir->values[current].def_insn;
                    if (def_insn != ESPB_JIT_IR_NO_VALUE && def_insn < ir->insn_count) {
                        const EspbJitIRInsn *di = &ir->insns[def_insn];
                        if (di->operand_count >= 1u) {
                            const uint16_t op0 = di->operand[0];
                            if (op0 < value_count && physical_lo[op0] != ESPB_JIT_SSA_NO_PHYS) {
                                hint_lo = physical_lo[op0];
                                hint_hi = physical_hi[op0];
                            }
                        }
                    }
                }
                if (hint_lo != ESPB_JIT_SSA_NO_PHYS &&
                    (free_mask & (UINT32_C(1) << hint_lo))) {
                    if (needed == 1u) {
                        chosen_lo = hint_lo;
                    } else if (hint_hi != ESPB_JIT_SSA_NO_PHYS &&
                               hint_hi != hint_lo &&
                               (free_mask & (UINT32_C(1) << hint_hi))) {
                        chosen_lo = hint_lo;
                        chosen_hi = hint_hi;
                    } else {
                        chosen_lo = hint_lo;
                        for (uint8_t f = 0; f < free_count; ++f) {
                            if (free_regs[f] != hint_lo) {
                                chosen_hi = free_regs[f];
                                break;
                            }
                        }
                    }
                }
            }

            physical_lo[current] = chosen_lo;
            if (needed == 2u) physical_hi[current] = chosen_hi;
            active[active_count++] = current;
            continue;
        }

        if (needed == 1u) {
            int victim_index = -1;
            uint32_t victim_end = 0u;
            uint8_t victim_reg = ESPB_JIT_SSA_NO_PHYS;
            for (uint16_t a = 0; a < active_count; ++a) {
                const uint16_t v = active[a];
                const uint8_t regs[2] = {physical_lo[v], physical_hi[v]};
                uint8_t candidate = ESPB_JIT_SSA_NO_PHYS;
                for (uint8_t k = 0; k < 2u; ++k) {
                    const uint8_t reg = regs[k];
                    if (reg == ESPB_JIT_SSA_NO_PHYS) continue;
                    const uint32_t bit = UINT32_C(1) << reg;
                    if (crosses_call[current] &&
                        !(callee_saved_mask & bit)) continue;
                    candidate = reg; break;
                }
                if (candidate == ESPB_JIT_SSA_NO_PHYS) continue;
                if (victim_index < 0 || intervals[v].last > victim_end) {
                    victim_index = (int)a;
                    victim_end = intervals[v].last;
                    victim_reg = candidate;
                }
            }
            if (victim_index >= 0 && victim_end > intervals[current].last) {
                if (use_counts &&
                    use_counts[current] <= 1u &&
                    (intervals[current].last - intervals[current].first) <= 8u &&
                    use_counts[active[victim_index]] >= 3u) {
                    /* Do not evict a hot multi-use value for a short single-use temp. */
                } else {
                const uint16_t victim = active[victim_index];
                if (spill_count == ESPB_JIT_SSA_NO_SPILL) return false;
                spill_slots[victim] = spill_count++;
                physical_lo[victim] = ESPB_JIT_SSA_NO_PHYS;
                physical_hi[victim] = ESPB_JIT_SSA_NO_PHYS;
                active[victim_index] = active[--active_count];
                physical_lo[current] = victim_reg;
                active[active_count++] = current;
                continue;
                }
            }
        }

        /*
         * A 64-bit value needs two GPRs. Before spilling it, evict one
         * longer-lived pair or two longer-lived scalars as a unit. The old
         * path only evicted for scalar destinations, needlessly spilling
         * I64 values even when two registers could be reclaimed.
         */
        if (needed == 2u) {
            uint16_t victims[2] = {UINT16_MAX, UINT16_MAX};
            uint8_t victim_regs[2] = {ESPB_JIT_SSA_NO_PHYS,
                                      ESPB_JIT_SSA_NO_PHYS};
            uint8_t reclaimed = 0u;
            while (reclaimed < 2u) {
                int best_index = -1;
                uint32_t best_end = 0u;
                uint8_t best_reg0 = ESPB_JIT_SSA_NO_PHYS;
                uint8_t best_reg1 = ESPB_JIT_SSA_NO_PHYS;
                for (uint16_t a = 0; a < active_count; ++a) {
                    const uint16_t v = active[a];
                    if (intervals[v].last <= intervals[current].last ||
                        v == victims[0] || v == victims[1]) continue;
                    const uint8_t regs[2] = {physical_lo[v], physical_hi[v]};
                    uint8_t candidate0 = ESPB_JIT_SSA_NO_PHYS;
                    uint8_t candidate1 = ESPB_JIT_SSA_NO_PHYS;
                    for (uint8_t k = 0; k < 2u; ++k) {
                        const uint8_t reg = regs[k];
                        if (reg == ESPB_JIT_SSA_NO_PHYS) continue;
                        const uint32_t bit = UINT32_C(1) << reg;
                        if (crosses_call[current] && !(callee_saved_mask & bit)) continue;
                        
                        if (reg == victim_regs[0]) continue;
                        if (candidate0 == ESPB_JIT_SSA_NO_PHYS)
                            candidate0 = reg;
                        else if (candidate0 != reg &&
                                 candidate1 == ESPB_JIT_SSA_NO_PHYS)
                            candidate1 = reg;
                    }
                    if (candidate0 == ESPB_JIT_SSA_NO_PHYS) continue;
                    if (best_index < 0 || intervals[v].last > best_end) {
                        best_index = (int)a;
                        best_end = intervals[v].last;
                        best_reg0 = candidate0;
                        best_reg1 = candidate1;
                    }
                }
                if (best_index < 0) break;
                const uint16_t victim = active[best_index];
                victims[reclaimed == 0u ? 0u : 1u] = victim;
                victim_regs[reclaimed++] = best_reg0;
                if (best_reg1 != ESPB_JIT_SSA_NO_PHYS && reclaimed < 2u)
                    victim_regs[reclaimed++] = best_reg1;
            }
            if (reclaimed == 2u &&
                spill_count <= (uint16_t)(ESPB_JIT_SSA_NO_SPILL - 2u)) {
                for (uint16_t a = 0; a < active_count;) {
                    const uint16_t v = active[a];
                    if (v == victims[0] || v == victims[1]) {
                        spill_slots[v] = spill_count++;
                        physical_lo[v] = ESPB_JIT_SSA_NO_PHYS;
                        physical_hi[v] = ESPB_JIT_SSA_NO_PHYS;
                        active[a] = active[--active_count];
                    } else {
                        ++a;
                    }
                }
                physical_lo[current] = victim_regs[0];
                physical_hi[current] = victim_regs[1];
                active[active_count++] = current;
                continue;
            }
        }

        if (spill_count == ESPB_JIT_SSA_NO_SPILL) return false;
        spill_slots[current] = spill_count++;
    }

    uint32_t used_saved = 0u;
    for (uint16_t v = 0; v < value_count; ++v) {
        const uint8_t regs[2] = {physical_lo[v], physical_hi[v]};
        for (uint8_t k = 0; k < 2u; ++k) {
            const uint8_t reg = regs[k];
            if (reg != ESPB_JIT_SSA_NO_PHYS &&
                (callee_saved_mask & (UINT32_C(1) << reg)))
                used_saved |= UINT32_C(1) << reg;
        }
    }
    *out_spill_count = spill_count;
    *out_used_callee_saved = used_saved;
    return true;
}


/*
 * Backward-compatible allocator entry used by existing architecture backends.
 * The legacy policy allows all callee-saved registers for non-call values.
 */
static inline bool espb_jit_ssa_allocate_values_hinted_skip_u(
    const EspbJitIR *ir,
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call, const uint8_t *skip_mask,
    const uint16_t *use_counts,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t callee_saved_mask, uint32_t reserved_phys_mask,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    return espb_jit_ssa_allocate_values_hinted_skip_policy_u(
        ir, intervals, value_count, crosses_call, skip_mask, use_counts,
        physical_pool, pool_count, callee_saved_mask, callee_saved_mask,
        reserved_phys_mask,
        order, order_capacity, active, active_capacity,
        physical_lo, physical_hi, physical_capacity,
        spill_slots, spill_capacity, out_spill_count, out_used_callee_saved);
}

static inline bool espb_jit_ssa_allocate_values_hinted_skip(
    const EspbJitIR *ir,
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call, const uint8_t *skip_mask,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t callee_saved_mask, uint32_t reserved_phys_mask,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    return espb_jit_ssa_allocate_values_hinted_skip_u(
        ir, intervals, value_count, crosses_call, skip_mask, NULL,
        physical_pool, pool_count, callee_saved_mask, reserved_phys_mask,
        order, order_capacity, active, active_capacity,
        physical_lo, physical_hi, physical_capacity,
        spill_slots, spill_capacity, out_spill_count, out_used_callee_saved);
}

static inline bool espb_jit_ssa_allocate_values_hinted_policy(
    const EspbJitIR *ir,
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t callee_saved_mask, uint32_t noncall_callee_saved_mask,
    uint32_t reserved_phys_mask,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    return espb_jit_ssa_allocate_values_hinted_skip_policy_u(
        ir, intervals, value_count, crosses_call, NULL, NULL,
        physical_pool, pool_count, callee_saved_mask,
        noncall_callee_saved_mask, reserved_phys_mask,
        order, order_capacity, active, active_capacity,
        physical_lo, physical_hi, physical_capacity,
        spill_slots, spill_capacity, out_spill_count, out_used_callee_saved);
}

static inline bool espb_jit_ssa_allocate_values_hinted(
    const EspbJitIR *ir,
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t callee_saved_mask, uint32_t reserved_phys_mask,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    return espb_jit_ssa_allocate_values_hinted_skip(
        ir, intervals, value_count, crosses_call, NULL,
        physical_pool, pool_count, callee_saved_mask, reserved_phys_mask,
        order, order_capacity, active, active_capacity,
        physical_lo, physical_hi, physical_capacity,
        spill_slots, spill_capacity, out_spill_count, out_used_callee_saved);
}
#endif /* ESPB_JIT_SSA_ALLOC_H */
