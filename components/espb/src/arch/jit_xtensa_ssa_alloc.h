#ifndef ESPB_JIT_XTENSA_SSA_ALLOC_H
#define ESPB_JIT_XTENSA_SSA_ALLOC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "../espb_jit_ir.h"

#define ESPB_XTENSA_SSA_NO_PHYS 0xFFu
#define ESPB_XTENSA_SSA_NO_SPILL UINT16_MAX

/*
 * Xtensa-specific RV32-style GPR allocation for 32-bit SSA values.
 * call_preserved_mask describes the ABI-preserved subset of the supplied pool;
 * branch_scratch_mask identifies registers that cannot hold values live across
 * branch sites. The backend constructs the pool after reserving a2/a6/a8/a9
 * as required by the decoded function. 64-bit intervals are rejected pending
 * paired-register allocation.
 */
static inline bool espb_xtensa_ssa_allocate_i32(
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call, const uint8_t *crosses_branch,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t call_preserved_mask, uint32_t branch_scratch_mask,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_map, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_preserved)
{
    if (out_spill_count) *out_spill_count = 0u;
    if (out_used_preserved) *out_used_preserved = 0u;
    if (!out_spill_count || !out_used_preserved ||
        (value_count && (!intervals || !crosses_call || !crosses_branch ||
                         !order || !active || !physical_map || !spill_slots)) ||
        order_capacity < value_count || active_capacity < value_count ||
        physical_capacity < value_count || spill_capacity < value_count ||
        (pool_count && !physical_pool) || pool_count > 16u)
        return false;

    uint32_t pool_mask = 0u;
    for (uint8_t p = 0; p < pool_count; ++p) {
        const uint8_t reg = physical_pool[p];
        if (reg >= 16u || (pool_mask & (UINT32_C(1) << reg))) return false;
        pool_mask |= UINT32_C(1) << reg;
    }
    if (call_preserved_mask & ~pool_mask) return false;

    for (uint16_t v = 0; v < value_count; ++v) {
        if (intervals[v].width != 32u ||
            intervals[v].first > intervals[v].last ||
            crosses_call[v] > 1u || crosses_branch[v] > 1u)
            return false;
        physical_map[v] = ESPB_XTENSA_SSA_NO_PHYS;
        spill_slots[v] = ESPB_XTENSA_SSA_NO_SPILL;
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
            order[j] = prev;
            --j;
        }
        order[j] = value;
    }

    uint16_t active_count = 0u, spill_count = 0u;
    for (uint16_t oi = 0; oi < value_count; ++oi) {
        const uint16_t current = order[oi];
        const uint32_t start = intervals[current].first;
        for (uint16_t a = 0; a < active_count;) {
            const uint16_t value = active[a];
            if (intervals[value].last < start)
                active[a] = active[--active_count];
            else
                ++a;
        }

        int chosen = -1;
        for (uint8_t pass = 0; pass < 2u && chosen < 0; ++pass) {
            for (uint8_t p = 0; p < pool_count; ++p) {
                const uint8_t reg = physical_pool[p];
                const uint32_t bit = UINT32_C(1) << reg;
                const bool preserved = (call_preserved_mask & bit) != 0u;
                if (crosses_call[current] && !preserved) continue;
                if (crosses_branch[current] && (branch_scratch_mask & bit)) continue;
                if (!crosses_call[current] && pass == 0u && preserved) continue;
                if (!crosses_call[current] && pass == 1u && !preserved) continue;
                bool used = false;
                for (uint16_t a = 0; a < active_count; ++a)
                    if (physical_map[active[a]] == reg) { used = true; break; }
                if (!used) { chosen = p; break; }
            }
        }
        if (chosen >= 0) {
            physical_map[current] = physical_pool[chosen];
            active[active_count++] = current;
            continue;
        }

        int victim_index = -1;
        uint32_t victim_end = 0u;
        for (uint16_t a = 0; a < active_count; ++a) {
            const uint16_t value = active[a];
            const uint8_t reg = physical_map[value];
            const uint32_t bit = UINT32_C(1) << reg;
            const bool preserved = (call_preserved_mask & bit) != 0u;
            if (crosses_call[current] && !preserved) continue;
            if (crosses_branch[current] && (branch_scratch_mask & bit)) continue;
            if (victim_index < 0 || intervals[value].last > victim_end) {
                victim_index = (int)a;
                victim_end = intervals[value].last;
            }
        }

        if (victim_index >= 0 && victim_end > intervals[current].last) {
            const uint16_t victim = active[victim_index];
            const uint8_t reg = physical_map[victim];
            if (spill_count == ESPB_XTENSA_SSA_NO_SPILL) return false;
            spill_slots[victim] = spill_count++;
            physical_map[victim] = ESPB_XTENSA_SSA_NO_PHYS;
            active[victim_index] = active[--active_count];
            physical_map[current] = reg;
            active[active_count++] = current;
        } else {
            if (spill_count == ESPB_XTENSA_SSA_NO_SPILL) return false;
            spill_slots[current] = spill_count++;
        }
    }

    uint32_t used_preserved = 0u;
    for (uint16_t v = 0; v < value_count; ++v) {
        if (physical_map[v] == ESPB_XTENSA_SSA_NO_PHYS) continue;
        const uint8_t reg = physical_map[v];
        const uint32_t bit = UINT32_C(1) << reg;
        if (call_preserved_mask & bit) used_preserved |= bit;
    }
    *out_spill_count = spill_count;
    *out_used_preserved = used_preserved;
    return true;
}

/*
 * Xtensa pair-aware allocator. 64-bit values consume two GPRs atomically.
 * If a pair is not immediately available it is spilled as one 64-bit slot;
 * scalar intervals may evict a longer-lived scalar or pair.
 */
static inline bool espb_xtensa_ssa_allocate_values(
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call, const uint8_t *crosses_branch,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t call_preserved_mask, uint32_t branch_scratch_mask,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_preserved)
{
    if (out_spill_count) *out_spill_count = 0u;
    if (out_used_preserved) *out_used_preserved = 0u;
    if (!out_spill_count || !out_used_preserved ||
        (value_count && (!intervals || !crosses_call || !crosses_branch ||
                         !order || !active || !physical_lo || !physical_hi ||
                         !spill_slots)) ||
        order_capacity < value_count || active_capacity < value_count ||
        physical_capacity < value_count || spill_capacity < value_count ||
        (pool_count && !physical_pool) || pool_count > 16u)
        return false;

    uint32_t pool_mask = 0u;
    for (uint8_t p = 0; p < pool_count; ++p) {
        const uint8_t reg = physical_pool[p];
        if (reg >= 16u || (pool_mask & (UINT32_C(1) << reg))) return false;
        pool_mask |= UINT32_C(1) << reg;
    }
    if ((call_preserved_mask | branch_scratch_mask) & ~pool_mask) return false;

    for (uint16_t v = 0; v < value_count; ++v) {
        if ((intervals[v].width != 32u && intervals[v].width != 64u) ||
            intervals[v].first > intervals[v].last ||
            crosses_call[v] > 1u || crosses_branch[v] > 1u) return false;
        physical_lo[v] = ESPB_XTENSA_SSA_NO_PHYS;
        physical_hi[v] = ESPB_XTENSA_SSA_NO_PHYS;
        spill_slots[v] = ESPB_XTENSA_SSA_NO_SPILL;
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

        uint8_t free_regs[2] = {ESPB_XTENSA_SSA_NO_PHYS,
                                ESPB_XTENSA_SSA_NO_PHYS};
        uint8_t free_count = 0u;
        /*
         * Prefer ABI-preserved registers for values crossing a helper call,
         * but keep caller-clobbered registers as a safe fallback: the Xtensa
         * bridge explicitly synchronizes live values through Value[] around
         * every call/barrier, and spill lowering is not yet available.
         */
        const uint8_t pass_count = 2u;
        for (uint8_t pass = 0; pass < pass_count && free_count < 2u; ++pass) {
            for (uint8_t p = 0; p < pool_count && free_count < 2u; ++p) {
                const uint8_t reg = physical_pool[p];
                const uint32_t bit = UINT32_C(1) << reg;
                const bool preserved = (call_preserved_mask & bit) != 0u;
                if (crosses_call[current] && pass == 0u && !preserved) continue;
                if (crosses_call[current] && pass == 1u && preserved) continue;
                if (crosses_branch[current] && (branch_scratch_mask & bit)) continue;
                if (!crosses_call[current] && pass == 0u && preserved) continue;
                if (!crosses_call[current] && pass == 1u && !preserved) continue;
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
            uint8_t victim_reg = ESPB_XTENSA_SSA_NO_PHYS;
            for (uint16_t a = 0; a < active_count; ++a) {
                const uint16_t v = active[a];
                const uint8_t regs[2] = {physical_lo[v], physical_hi[v]};
                uint8_t candidate = ESPB_XTENSA_SSA_NO_PHYS;
                for (uint8_t k = 0; k < 2u; ++k) {
                    const uint8_t reg = regs[k];
                    if (reg == ESPB_XTENSA_SSA_NO_PHYS) continue;
                    const uint32_t bit = UINT32_C(1) << reg;
                    if (crosses_call[current] && !(call_preserved_mask & bit))
                        continue;
                    if (crosses_branch[current] && (branch_scratch_mask & bit))
                        continue;
                    candidate = reg; break;
                }
                if (candidate == ESPB_XTENSA_SSA_NO_PHYS) continue;
                if (victim_index < 0 || intervals[v].last > victim_end) {
                    victim_index = (int)a;
                    victim_end = intervals[v].last;
                    victim_reg = candidate;
                }
            }
            if (victim_index >= 0 && victim_end > intervals[current].last) {
                const uint16_t victim = active[victim_index];
                if (spill_count == ESPB_XTENSA_SSA_NO_SPILL) return false;
                spill_slots[victim] = spill_count++;
                physical_lo[victim] = ESPB_XTENSA_SSA_NO_PHYS;
                physical_hi[victim] = ESPB_XTENSA_SSA_NO_PHYS;
                active[victim_index] = active[--active_count];
                physical_lo[current] = victim_reg;
                active[active_count++] = current;
                continue;
            }
        }

        if (spill_count == ESPB_XTENSA_SSA_NO_SPILL) return false;
        spill_slots[current] = spill_count++;
    }

    uint32_t used_preserved = 0u;
    for (uint16_t v = 0; v < value_count; ++v) {
        const uint8_t regs[2] = {physical_lo[v], physical_hi[v]};
        for (uint8_t k = 0; k < 2u; ++k) {
            const uint8_t reg = regs[k];
            if (reg != ESPB_XTENSA_SSA_NO_PHYS &&
                (call_preserved_mask & (UINT32_C(1) << reg)))
                used_preserved |= UINT32_C(1) << reg;
        }
    }
    *out_spill_count = spill_count;
    *out_used_preserved = used_preserved;
    return true;
}

/*
 * Collapse SSA value assignments into the bytecode-register map consumed by
 * the current Xtensa emitter. Multiple SSA versions (including PHI results
 * and edge inputs) are legal only when they were allocated to the same GPR
 * pair. A spill or a required copy rejects the bridge and keeps fallback safe.
 */
static inline bool espb_xtensa_ssa_coalesce_register_versions(
    const uint8_t *value_registers, const uint8_t *physical_lo,
    const uint8_t *physical_hi, const uint16_t *spill_slots,
    uint16_t value_count, uint8_t register_count,
    uint8_t *out_physical_lo, uint8_t *out_physical_hi,
    uint16_t out_capacity)
{
    if ((value_count && (!value_registers || !physical_lo ||
                         !physical_hi || !spill_slots)) ||
        register_count == 0u || !out_physical_lo || !out_physical_hi ||
        register_count > out_capacity)
        return false;
    memset(out_physical_lo, ESPB_XTENSA_SSA_NO_PHYS, register_count);
    memset(out_physical_hi, ESPB_XTENSA_SSA_NO_PHYS, register_count);
    for (uint16_t v = 0; v < value_count; ++v) {
        const uint8_t reg = value_registers[v];
        const uint8_t lo = physical_lo[v];
        const uint8_t hi = physical_hi[v];
        if (reg >= register_count || lo == ESPB_XTENSA_SSA_NO_PHYS ||
            spill_slots[v] != ESPB_XTENSA_SSA_NO_SPILL ||
            (hi != ESPB_XTENSA_SSA_NO_PHYS &&
             (hi >= 16u || hi == lo)) || lo >= 16u)
            return false;
        if (out_physical_lo[reg] == ESPB_XTENSA_SSA_NO_PHYS) {
            out_physical_lo[reg] = lo;
            out_physical_hi[reg] = hi;
        } else if (out_physical_lo[reg] != lo ||
                   out_physical_hi[reg] != hi) {
            return false;
        }
    }
    return true;
}

/* Construct the physical pool from Xtensa call/scratch requirements. */
static inline bool espb_xtensa_ssa_build_pool(
    bool has_calls, bool reserve_a2, bool reserve_a8, bool reserve_a9,
    uint8_t *pool, uint8_t pool_capacity, uint8_t *out_pool_count,
    uint32_t *out_call_preserved_mask, uint32_t *out_branch_scratch_mask)
{
    if (!pool || !out_pool_count || !out_call_preserved_mask ||
        !out_branch_scratch_mask || pool_capacity < 13u) return false;
    uint8_t count = 0u;
    uint32_t preserved = 0u, branch_scratch = 0u;
#define ESPB_XTENSA_POOL_ADD(reg, is_preserved) do { \
    const uint8_t r_ = (uint8_t)(reg); \
    if (count >= pool_capacity) return false; \
    pool[count++] = r_; \
    if (is_preserved) preserved |= UINT32_C(1) << r_; \
} while (0)
    if (has_calls) {
        ESPB_XTENSA_POOL_ADD(3, true);
        ESPB_XTENSA_POOL_ADD(4, true);
        ESPB_XTENSA_POOL_ADD(5, true);
        ESPB_XTENSA_POOL_ADD(7, true);
        if (!reserve_a2) ESPB_XTENSA_POOL_ADD(2, true);
        if (!reserve_a8) ESPB_XTENSA_POOL_ADD(8, false);
        if (!reserve_a9) ESPB_XTENSA_POOL_ADD(9, false);
        for (uint8_t r = 10; r <= 15; ++r) ESPB_XTENSA_POOL_ADD(r, false);
    } else {
        ESPB_XTENSA_POOL_ADD(3, false);
        ESPB_XTENSA_POOL_ADD(4, false);
        ESPB_XTENSA_POOL_ADD(5, false);
        ESPB_XTENSA_POOL_ADD(7, false);
        for (uint8_t r = 8; r <= 15; ++r) {
            /* a6 permanently owns the Value[] base in the legacy boundary ABI. */
            if (r == 6u || (r == 8u && reserve_a8) ||
                (r == 9u && reserve_a9)) continue;
            ESPB_XTENSA_POOL_ADD(r, false);
        }
    }
    if (!reserve_a8 && !has_calls) branch_scratch |= UINT32_C(1) << 8;
    if (!reserve_a8 && has_calls) branch_scratch |= UINT32_C(1) << 8;
#undef ESPB_XTENSA_POOL_ADD
    *out_pool_count = count;
    *out_call_preserved_mask = preserved;
    *out_branch_scratch_mask = branch_scratch;
    return true;
}

#endif /* ESPB_JIT_XTENSA_SSA_ALLOC_H */
