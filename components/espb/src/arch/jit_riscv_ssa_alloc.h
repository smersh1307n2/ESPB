#ifndef ESPB_JIT_RISCV_SSA_ALLOC_H
#define ESPB_JIT_RISCV_SSA_ALLOC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "../espb_jit_ir.h"

#define ESPB_RISCV_SSA_NO_PHYS 0xFFu
#define ESPB_RISCV_SSA_NO_SPILL UINT16_MAX

/*
 * RISC-V RV32 linear-scan allocation for 32-bit SSA values.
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
static inline bool espb_riscv_ssa_allocate_i32(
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
        physical_map[v] = ESPB_RISCV_SSA_NO_PHYS;
        spill_slots[v] = ESPB_RISCV_SSA_NO_SPILL;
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
            if (spill_count == ESPB_RISCV_SSA_NO_SPILL) return false;
            spill_slots[victim] = spill_count++;
            physical_map[victim] = ESPB_RISCV_SSA_NO_PHYS;
            active[victim_index] = active[--active_count];
            physical_map[current] = reg;
            active[active_count++] = current;
        } else {
            if (spill_count == ESPB_RISCV_SSA_NO_SPILL) return false;
            spill_slots[current] = spill_count++;
        }
    }

    uint32_t used_callee = 0u;
    for (uint16_t v = 0; v < value_count; ++v) {
        if (physical_map[v] == ESPB_RISCV_SSA_NO_PHYS) continue;
        const uint8_t reg = physical_map[v];
        if (callee_saved_mask & (UINT32_C(1) << reg))
            used_callee |= UINT32_C(1) << reg;
    }
    *out_spill_count = spill_count;
    *out_used_callee_saved = used_callee;
    return true;
}

/*
 * Native SSA ABI wrapper. Both a0/a1 are reserved for the return value pair;
 * code generation performs the final scalar/pair move at function exit.
 */
static inline bool espb_riscv_ssa_allocate_native(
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
    return espb_riscv_ssa_allocate_values(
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
    return espb_riscv_ssa_allocate_i32(
        intervals, value_count, crosses_call, pool, 16u, callee_saved,
        true, 10u, order, order_capacity, active, active_capacity,
        physical_map, physical_capacity, spill_slots, spill_capacity,
        out_spill_count, out_used_callee_saved);
}

#endif /* ESPB_JIT_RISCV_SSA_ALLOC_H */
