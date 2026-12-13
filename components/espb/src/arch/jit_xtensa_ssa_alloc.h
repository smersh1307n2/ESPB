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
         * Values live across a helper/call boundary must stay in ABI-preserved
         * GPRs. The per-vreg Value[] bridge cannot safely preserve a second SSA
         * generation when the same bytecode register is also an explicit
         * operand/result at that boundary. If no preserved pair is available,
         * spill the value instead of silently assigning a caller-clobbered GPR.
         */
        const uint8_t pass_count = 1u;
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

        /*
         * A 64-bit value needs two GPRs. Before spilling it, evict one
         * longer-lived pair or two longer-lived scalars as a unit. The old
         * path only evicted for scalar destinations, needlessly spilling
         * I64 values even when two registers could be reclaimed.
         */
        if (needed == 2u) {
            uint16_t victims[2] = {UINT16_MAX, UINT16_MAX};
            uint8_t victim_regs[2] = {ESPB_XTENSA_SSA_NO_PHYS,
                                      ESPB_XTENSA_SSA_NO_PHYS};
            uint8_t reclaimed = 0u;
            while (reclaimed < 2u) {
                int best_index = -1;
                uint32_t best_end = 0u;
                uint8_t best_reg0 = ESPB_XTENSA_SSA_NO_PHYS;
                uint8_t best_reg1 = ESPB_XTENSA_SSA_NO_PHYS;
                for (uint16_t a = 0; a < active_count; ++a) {
                    const uint16_t v = active[a];
                    if (intervals[v].last <= intervals[current].last ||
                        v == victims[0] || v == victims[1]) continue;
                    const uint8_t regs[2] = {physical_lo[v], physical_hi[v]};
                    uint8_t candidate0 = ESPB_XTENSA_SSA_NO_PHYS;
                    uint8_t candidate1 = ESPB_XTENSA_SSA_NO_PHYS;
                    for (uint8_t k = 0; k < 2u; ++k) {
                        const uint8_t reg = regs[k];
                        if (reg == ESPB_XTENSA_SSA_NO_PHYS) continue;
                        const uint32_t bit = UINT32_C(1) << reg;
                        if (crosses_call[current] && !(call_preserved_mask & bit)) continue;
                        if (crosses_branch[current] && (branch_scratch_mask & bit)) continue;
                        if (reg == victim_regs[0]) continue;
                        if (candidate0 == ESPB_XTENSA_SSA_NO_PHYS)
                            candidate0 = reg;
                        else if (candidate0 != reg &&
                                 candidate1 == ESPB_XTENSA_SSA_NO_PHYS)
                            candidate1 = reg;
                    }
                    if (candidate0 == ESPB_XTENSA_SSA_NO_PHYS) continue;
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
                if (best_reg1 != ESPB_XTENSA_SSA_NO_PHYS && reclaimed < 2u)
                    victim_regs[reclaimed++] = best_reg1;
            }
            if (reclaimed == 2u &&
                spill_count <= (uint16_t)(ESPB_XTENSA_SSA_NO_SPILL - 2u)) {
                for (uint16_t a = 0; a < active_count;) {
                    const uint16_t v = active[a];
                    if (v == victims[0] || v == victims[1]) {
                        spill_slots[v] = spill_count++;
                        physical_lo[v] = ESPB_XTENSA_SSA_NO_PHYS;
                        physical_hi[v] = ESPB_XTENSA_SSA_NO_PHYS;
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
 * Color PHI-connected SSA groups from their exact interference graph.
 * Unlike a convex union interval, the graph preserves holes between distinct
 * versions in one PHI component. The caller builds one bit per conflicting
 * group pair from the original SSA value intervals.
 */
static inline bool espb_xtensa_ssa_allocate_groups(
    const EspbJitIRLiveInterval *group_intervals, const uint8_t *group_crosses_call,
    const uint8_t *group_crosses_branch, uint16_t group_count,
    const uint8_t *conflicts, uint16_t conflict_stride,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t call_preserved_mask, uint32_t branch_scratch_mask,
    uint16_t *order, uint16_t order_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi,
    uint16_t physical_capacity, uint16_t *spill_slots,
    uint16_t spill_capacity, uint16_t *out_spill_count,
    uint32_t *out_used_preserved)
{
    if (out_used_preserved) *out_used_preserved = 0u;
    if (!out_used_preserved || !group_intervals || !group_crosses_call ||
        !group_crosses_branch || !conflicts || group_count == 0u ||
        group_count > 168u || conflict_stride < (group_count + 7u) / 8u ||
        !physical_pool || pool_count == 0u || pool_count > 16u ||
        !order || order_capacity < group_count || !physical_lo ||
        !physical_hi || physical_capacity < group_count || !spill_slots ||
        spill_capacity < group_count || !out_spill_count)
        return false;
    *out_spill_count = 0u;

    uint32_t pool_mask = 0u;
    for (uint8_t p = 0; p < pool_count; ++p) {
        const uint8_t reg = physical_pool[p];
        if (reg >= 16u || (pool_mask & (UINT32_C(1) << reg)))
            return false;
        pool_mask |= UINT32_C(1) << reg;
    }
    if ((call_preserved_mask | branch_scratch_mask) & ~pool_mask)
        return false;

    for (uint16_t g = 0; g < group_count; ++g) {
        if ((group_intervals[g].width != 32u && group_intervals[g].width != 64u) ||
            group_crosses_call[g] > 1u || group_crosses_branch[g] > 1u)
            return false;
        physical_lo[g] = ESPB_XTENSA_SSA_NO_PHYS;
        physical_hi[g] = ESPB_XTENSA_SSA_NO_PHYS;
        spill_slots[g] = ESPB_XTENSA_SSA_NO_SPILL;
        order[g] = g;
        if (conflicts[(size_t)g * conflict_stride + (g >> 3)] &
            (uint8_t)(1u << (g & 7u)))
            return false;
    }

    uint32_t used_preserved = 0u;
    for (uint16_t step = 0; step < group_count; ++step) {
        int selected = -1;
        uint16_t selected_degree = 0u;
        for (uint16_t g = 0; g < group_count; ++g) {
            if (physical_lo[g] != ESPB_XTENSA_SSA_NO_PHYS ||
                spill_slots[g] != ESPB_XTENSA_SSA_NO_SPILL) continue;
            uint16_t degree = 0u;
            const uint8_t *row = conflicts + (size_t)g * conflict_stride;
            for (uint16_t h = 0; h < group_count; ++h)
                if (row[h >> 3] & (uint8_t)(1u << (h & 7u)))
                    ++degree;
            if (selected < 0 || degree > selected_degree ||
                (degree == selected_degree &&
                 group_intervals[g].width > group_intervals[selected].width) ||
                (degree == selected_degree &&
                 group_intervals[g].width == group_intervals[selected].width &&
                 group_crosses_call[g] > group_crosses_call[selected])) {
                selected = (int)g;
                selected_degree = degree;
            }
        }
        if (selected < 0) return false;
        const uint16_t group = (uint16_t)selected;
        order[step] = group;

        uint32_t blocked = 0u;
        const uint8_t *row = conflicts + (size_t)group * conflict_stride;
        for (uint16_t other = 0; other < group_count; ++other) {
            if (!(row[other >> 3] & (uint8_t)(1u << (other & 7u))) ||
                physical_lo[other] == ESPB_XTENSA_SSA_NO_PHYS)
                continue;
            blocked |= UINT32_C(1) << physical_lo[other];
            if (physical_hi[other] != ESPB_XTENSA_SSA_NO_PHYS)
                blocked |= UINT32_C(1) << physical_hi[other];
        }

        const uint8_t needed = group_intervals[group].width == 64u ? 2u : 1u;
        uint8_t chosen[2] = {ESPB_XTENSA_SSA_NO_PHYS,
                             ESPB_XTENSA_SSA_NO_PHYS};
        uint8_t chosen_count = 0u;
        const uint8_t pass_count = group_crosses_call[group] ? 1u : 2u;
        for (uint8_t pass = 0u; pass < pass_count && chosen_count < needed; ++pass) {
            for (uint8_t p = 0; p < pool_count && chosen_count < needed; ++p) {
                const uint8_t reg = physical_pool[p];
                const uint32_t bit = UINT32_C(1) << reg;
                const bool preserved = (call_preserved_mask & bit) != 0u;
                if ((blocked & bit) ||
                    (group_crosses_branch[group] &&
                     (branch_scratch_mask & bit)))
                    continue;
                if (group_crosses_call[group]) {
                    if (pass == 0u && !preserved) continue;
                    if (pass == 1u && preserved) continue;
                } else {
                    if (pass == 0u && preserved) continue;
                    if (pass == 1u && !preserved) continue;
                }
                if (chosen_count != 0u && chosen[0] == reg) continue;
                chosen[chosen_count++] = reg;
            }
        }
        if (chosen_count < needed) {
            if (*out_spill_count == ESPB_XTENSA_SSA_NO_SPILL) return false;
            spill_slots[group] = (*out_spill_count)++;
            continue;
        }
        physical_lo[group] = chosen[0];
        if (needed == 2u) physical_hi[group] = chosen[1];
        for (uint8_t k = 0; k < needed; ++k)
            if (call_preserved_mask & (UINT32_C(1) << chosen[k]))
                used_preserved |= UINT32_C(1) << chosen[k];
    }

    for (uint16_t g = 0; g < group_count; ++g) {
        const uint8_t *row = conflicts + (size_t)g * conflict_stride;
        for (uint16_t h = (uint16_t)(g + 1u); h < group_count; ++h) {
            if (!(row[h >> 3] & (uint8_t)(1u << (h & 7u)))) continue;
            const uint8_t a[2] = {physical_lo[g], physical_hi[g]};
            const uint8_t b[2] = {physical_lo[h], physical_hi[h]};
            for (uint8_t x = 0; x < 2u; ++x)
                for (uint8_t y = 0; y < 2u; ++y)
                    if (a[x] != ESPB_XTENSA_SSA_NO_PHYS && a[x] == b[y])
                        return false;
        }
    }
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

/*
 * Allocate bytecode-register families without collapsing their disjoint SSA
 * live ranges into one convex interval. The emitter still requires one GPR
 * pair per bytecode register, but two different families may reuse a pair
 * when none of their SSA versions are simultaneously live. This preserves
 * the no-PHI-copy bridge while avoiding false pressure caused by holes in a
 * family's live-range union.
 *
 * The family conflict graph is bounded by the current eight-register Xtensa
 * bridge. Each edge means at least one pair of SSA versions has overlapping
 * inclusive live intervals. Families are colored in descending degree order.
 */
static inline bool espb_xtensa_ssa_allocate_families(
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *value_family,
    const EspbJitIRLiveInterval *family_intervals, uint8_t family_count,
    const uint8_t *family_crosses_call,
    const uint8_t *family_crosses_branch,
    const uint8_t *physical_pool, uint8_t pool_count,
    uint32_t call_preserved_mask, uint32_t branch_scratch_mask,
    uint16_t *order, uint16_t order_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint8_t *conflicts, uint16_t conflict_capacity,
    uint32_t *out_used_preserved)
{
    if (out_used_preserved) *out_used_preserved = 0u;
    if (!out_used_preserved || family_count == 0u || family_count > 8u ||
        (value_count && (!intervals || !value_family)) ||
        !family_intervals || !family_crosses_call || !family_crosses_branch ||
        !physical_pool || pool_count == 0u || pool_count > 16u ||
        !order || order_capacity < family_count ||
        !physical_lo || !physical_hi || physical_capacity < family_count ||
        !conflicts || conflict_capacity < family_count)
        return false;

    uint32_t pool_mask = 0u;
    for (uint8_t p = 0; p < pool_count; ++p) {
        const uint8_t reg = physical_pool[p];
        if (reg >= 16u || (pool_mask & (UINT32_C(1) << reg))) return false;
        pool_mask |= UINT32_C(1) << reg;
    }
    if ((call_preserved_mask | branch_scratch_mask) & ~pool_mask)
        return false;

    for (uint8_t f = 0; f < family_count; ++f) {
        if ((family_intervals[f].width != 32u &&
             family_intervals[f].width != 64u) ||
            family_crosses_call[f] > 1u || family_crosses_branch[f] > 1u)
            return false;
        conflicts[f] = 0u;
        physical_lo[f] = ESPB_XTENSA_SSA_NO_PHYS;
        physical_hi[f] = ESPB_XTENSA_SSA_NO_PHYS;
        order[f] = f;
    }

    for (uint16_t a = 0; a < value_count; ++a) {
        const uint8_t fa = value_family[a];
        if (fa >= family_count ||
            intervals[a].first > intervals[a].last ||
            (intervals[a].width != 32u && intervals[a].width != 64u))
            return false;
        for (uint16_t b = (uint16_t)(a + 1u); b < value_count; ++b) {
            const uint8_t fb = value_family[b];
            if (fb >= family_count) return false;
            if (fa == fb) continue;
            if (intervals[a].first <= intervals[b].last &&
                intervals[b].first <= intervals[a].last) {
                conflicts[fa] |= (uint8_t)(1u << fb);
                conflicts[fb] |= (uint8_t)(1u << fa);
            }
        }
    }

    uint8_t assigned = 0u;
    uint32_t used_preserved = 0u;
    for (uint8_t step = 0; step < family_count; ++step) {
        int selected = -1;
        uint8_t selected_degree = 0u;
        for (uint8_t f = 0; f < family_count; ++f) {
            if (assigned & (uint8_t)(1u << f)) continue;
            uint8_t degree = 0u;
            uint8_t neighbors = conflicts[f];
            while (neighbors) {
                degree = (uint8_t)(degree + (neighbors & 1u));
                neighbors >>= 1;
            }
            if (selected < 0 || degree > selected_degree ||
                (degree == selected_degree &&
                 family_intervals[f].width > family_intervals[selected].width) ||
                (degree == selected_degree &&
                 family_intervals[f].width == family_intervals[selected].width &&
                 family_crosses_call[f] > family_crosses_call[selected])) {
                selected = (int)f;
                selected_degree = degree;
            }
        }
        if (selected < 0) return false;
        const uint8_t family = (uint8_t)selected;
        order[step] = family;

        uint32_t blocked = 0u;
        uint8_t neighbors = conflicts[family] & assigned;
        for (uint8_t other = 0; other < family_count; ++other) {
            if (!(neighbors & (uint8_t)(1u << other))) continue;
            blocked |= UINT32_C(1) << physical_lo[other];
            if (physical_hi[other] != ESPB_XTENSA_SSA_NO_PHYS)
                blocked |= UINT32_C(1) << physical_hi[other];
        }

        const uint8_t needed = family_intervals[family].width == 64u ? 2u : 1u;
        uint8_t chosen[2] = {ESPB_XTENSA_SSA_NO_PHYS,
                             ESPB_XTENSA_SSA_NO_PHYS};
        uint8_t chosen_count = 0u;
        const uint8_t pass_count = family_crosses_call[family] ? 1u : 2u;
        for (uint8_t pass = 0u; pass < pass_count && chosen_count < needed; ++pass) {
            for (uint8_t p = 0; p < pool_count && chosen_count < needed; ++p) {
                const uint8_t reg = physical_pool[p];
                const uint32_t bit = UINT32_C(1) << reg;
                const bool preserved = (call_preserved_mask & bit) != 0u;
                if (blocked & bit) continue;
                if (family_crosses_branch[family] &&
                    (branch_scratch_mask & bit)) continue;
                if (family_crosses_call[family]) {
                    if (pass == 0u && !preserved) continue;
                    if (pass == 1u && preserved) continue;
                } else {
                    if (pass == 0u && preserved) continue;
                    if (pass == 1u && !preserved) continue;
                }
                chosen[chosen_count++] = reg;
            }
        }
        if (chosen_count < needed) return false;
        physical_lo[family] = chosen[0];
        if (needed == 2u) physical_hi[family] = chosen[1];
        if (call_preserved_mask & (UINT32_C(1) << chosen[0]))
            used_preserved |= UINT32_C(1) << chosen[0];
        if (needed == 2u &&
            (call_preserved_mask & (UINT32_C(1) << chosen[1])))
            used_preserved |= UINT32_C(1) << chosen[1];
        assigned |= (uint8_t)(1u << family);
    }

    /* Final graph-color validation: every interfering family has disjoint pairs. */
    for (uint8_t a = 0; a < family_count; ++a) {
        if (physical_lo[a] == ESPB_XTENSA_SSA_NO_PHYS ||
            (family_intervals[a].width == 64u &&
             (physical_hi[a] == ESPB_XTENSA_SSA_NO_PHYS ||
              physical_hi[a] == physical_lo[a])))
            return false;
        for (uint8_t b = (uint8_t)(a + 1u); b < family_count; ++b) {
            if (!(conflicts[a] & (uint8_t)(1u << b))) continue;
            const uint8_t regs_a[2] = {physical_lo[a], physical_hi[a]};
            const uint8_t regs_b[2] = {physical_lo[b], physical_hi[b]};
            for (uint8_t x = 0; x < 2u; ++x)
                for (uint8_t y = 0; y < 2u; ++y)
                    if (regs_a[x] != ESPB_XTENSA_SSA_NO_PHYS &&
                        regs_a[x] == regs_b[y]) return false;
        }
    }
    *out_used_preserved = used_preserved;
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
        /* CALL8 preserves the caller's a0-a7 window. Therefore a2-a7
           are all preserved across helpers; a2 is excluded when branch
           lowering may need it as an unmapped-condition scratch. */
        ESPB_XTENSA_POOL_ADD(3, true);
        ESPB_XTENSA_POOL_ADD(4, true);
        ESPB_XTENSA_POOL_ADD(5, true);
        ESPB_XTENSA_POOL_ADD(7, true);
        if (!reserve_a2) ESPB_XTENSA_POOL_ADD(2, true);
        if (!reserve_a8) ESPB_XTENSA_POOL_ADD(8, false);
        if (!reserve_a9) ESPB_XTENSA_POOL_ADD(9, false);
        for (uint8_t r = 10; r <= 15; ++r) {
            /*
             * a10 is used as a fixed temporary by compatibility opcode
             * lowerings (including conversion, memory and compare paths).
             * a11 is the barrier/call scratch. Neither may hold a live SSA
             * value while an instruction takes one of those lowerings.
             */
            if (r == 10u || r == 11u) continue;
            ESPB_XTENSA_POOL_ADD(r, false);
        }
    } else {
        ESPB_XTENSA_POOL_ADD(3, false);
        ESPB_XTENSA_POOL_ADD(4, false);
        ESPB_XTENSA_POOL_ADD(5, false);
        ESPB_XTENSA_POOL_ADD(7, false);
        if (!reserve_a2) ESPB_XTENSA_POOL_ADD(2, false);
        for (uint8_t r = 8; r <= 15; ++r) {
            /*
             * a6 owns Value[]; a10/a11 are fixed emitter temporaries.
             * Keep them out of the allocation pool even for leaf functions.
             */
            if (r == 6u || r == 10u || r == 11u ||
                (r == 8u && reserve_a8) || (r == 9u && reserve_a9)) continue;
            ESPB_XTENSA_POOL_ADD(r, false);
        }
    }
    if (!reserve_a8) branch_scratch |= UINT32_C(1) << 8;
#undef ESPB_XTENSA_POOL_ADD
    *out_pool_count = count;
    *out_call_preserved_mask = preserved;
    *out_branch_scratch_mask = branch_scratch;
    return true;
}

#endif /* ESPB_JIT_XTENSA_SSA_ALLOC_H */
