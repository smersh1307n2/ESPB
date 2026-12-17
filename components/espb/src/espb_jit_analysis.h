/*
 * Shared, architecture-neutral bytecode analysis primitives.
 * The decoder and physical-register policy remain backend-specific.
 */
#ifndef ESPB_JIT_ANALYSIS_H
#define ESPB_JIT_ANALYSIS_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "espb_jit_ir.h"

typedef struct {
    uint16_t offset;
    uint16_t target_offset;
    uint64_t read_mask;
    uint64_t write_mask;
    uint64_t high_read_mask;
    uint64_t i32_write_mask;
    uint64_t i64_mask;
    /* Persistent common decoded record; no parallel operand/CFG arrays. */
    EspbJitIRDecodedInsn decoded;
} EspbJitAnalysisInsn;

/* Materialize operand/result widths once the decoder has finalized its
 * semantic read/write metadata. Ordered source slots are preserved (including
 * duplicates); masks are consulted only for width, never for operand order.
 */
static inline bool espb_jit_analysis_materialize_widths(EspbJitAnalysisInsn *insn,
                                                         uint8_t max_reg)
{
    if (!insn || max_reg >= 64u ||
        insn->decoded.operand_count > ESPB_JIT_IR_MAX_OPERANDS) return false;
    for (uint8_t i = 0; i < insn->decoded.operand_count; ++i) {
        const uint8_t reg = insn->decoded.operand_reg[i];
        if (reg > max_reg) return false;
        insn->decoded.operand_width[i] = (uint8_t)(
            (insn->high_read_mask & (UINT64_C(1) << reg)) ? 64u : 32u);
    }
    if (insn->decoded.result_count) {
        if (insn->decoded.result_reg[0] > max_reg) return false;
        insn->decoded.result_width[0] = (uint8_t)(
            (insn->i64_mask & (UINT64_C(1) << insn->decoded.result_reg[0])) ? 64u : 32u);
    } else {
        insn->decoded.result_width[0] = 0u;
    }
    return true;
}

static inline bool espb_jit_analysis_reachable(const uint8_t *bits, uint16_t index)
{
    return (bits[index >> 3] & (uint8_t)(1u << (index & 7u))) != 0;
}

static inline void espb_jit_analysis_set_reachable(uint8_t *bits, uint16_t index)
{
    bits[index >> 3] |= (uint8_t)(1u << (index & 7u));
}

/*
 * Forward CFG reachability. queue is caller-owned and must hold count entries.
 * Each instruction is enqueued at most once; no allocation or ISA assumptions.
 */
static inline bool espb_jit_analysis_build_reachable(const EspbJitAnalysisInsn *insns,
                                                      uint16_t count,
                                                      uint8_t *reachable,
                                                      uint16_t *queue)
{
    if (!insns || !reachable || !queue || count == 0) return false;
    memset(reachable, 0, (size_t)((count + 7u) / 8u));
    uint16_t head = 0, tail = 0;
    espb_jit_analysis_set_reachable(reachable, 0);
    queue[tail++] = 0;

    while (head < tail) {
        const uint16_t i = queue[head++];
        const uint8_t kind = insns[i].decoded.branch_kind;
        if (kind > ESPB_JIT_IR_BRANCH_KIND_TABLE) return false;

        if (kind == 1u || kind == 2u) {
            const int16_t target = insns[i].decoded.target_index;
            if (target >= 0) {
                if ((uint16_t)target >= count) return false;
                if (!espb_jit_analysis_reachable(reachable, (uint16_t)target)) {
                    espb_jit_analysis_set_reachable(reachable, (uint16_t)target);
                    if (tail >= count) return false;
                    queue[tail++] = (uint16_t)target;
                }
            }
        }
        if (kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
            const int16_t dflt = insns[i].decoded.target_index;
            if (dflt < 0 || (uint16_t)dflt >= count) return false;
            if (!espb_jit_analysis_reachable(reachable, (uint16_t)dflt)) {
                espb_jit_analysis_set_reachable(reachable, (uint16_t)dflt);
                if (tail >= count) return false;
                queue[tail++] = (uint16_t)dflt;
            }
            for (uint8_t k = 0; k < insns[i].decoded.branch_target_count; ++k) {
                const int16_t cdst = insns[i].decoded.branch_targets[k];
                if (cdst < 0 || (uint16_t)cdst >= count) return false;
                if (!espb_jit_analysis_reachable(reachable, (uint16_t)cdst)) {
                    espb_jit_analysis_set_reachable(reachable, (uint16_t)cdst);
                    if (tail >= count) return false;
                    queue[tail++] = (uint16_t)cdst;
                }
            }
        }
        if ((kind == 0u || kind == 2u) && (uint16_t)(i + 1u) < count) {
            const uint16_t next = (uint16_t)(i + 1u);
            if (!espb_jit_analysis_reachable(reachable, next)) {
                espb_jit_analysis_set_reachable(reachable, next);
                if (tail >= count) return false;
                queue[tail++] = next;
            }
        }
    }
    return true;
}


/*
 * Compact CFG walker for backends whose decoded instruction records are not
 * laid out as EspbJitAnalysisInsn. The caller supplies parallel edge arrays.
 */
static inline bool espb_jit_analysis_build_reachable_edges(const uint8_t *branch_kind,
                                                             const int16_t *target_index,
                                                             uint16_t count,
                                                             uint8_t *reachable,
                                                             uint16_t *queue)
{
    if (!branch_kind || !target_index || !reachable || !queue || count == 0) return false;
    memset(reachable, 0, (size_t)((count + 7u) / 8u));
    uint16_t head = 0, tail = 0;
    espb_jit_analysis_set_reachable(reachable, 0);
    queue[tail++] = 0;

    while (head < tail) {
        const uint16_t i = queue[head++];
        const uint8_t kind = branch_kind[i];
        if (kind > 3u) return false;
        if (kind == 1u || kind == 2u) {
            const int16_t target = target_index[i];
            if (target >= 0) {
                if ((uint16_t)target >= count) return false;
                if (!espb_jit_analysis_reachable(reachable, (uint16_t)target)) {
                    espb_jit_analysis_set_reachable(reachable, (uint16_t)target);
                    if (tail >= count) return false;
                    queue[tail++] = (uint16_t)target;
                }
            }
        }
        if ((kind == 0u || kind == 2u) && (uint16_t)(i + 1u) < count) {
            const uint16_t next = (uint16_t)(i + 1u);
            if (!espb_jit_analysis_reachable(reachable, next)) {
                espb_jit_analysis_set_reachable(reachable, next);
                if (tail >= count) return false;
                queue[tail++] = next;
            }
        }
    }
    return true;
}

/*
 * Forward definite-initialization analysis. A bit is set at an instruction
 * only when that virtual register is initialized on every reachable path.
 * All work arrays are supplied by the caller.
 */
static inline bool espb_jit_analysis_definite_init(const EspbJitAnalysisInsn *insns,
                                                    uint16_t count,
                                                    const uint8_t *reachable,
                                                    uint64_t entry_mask,
                                                    uint64_t *in_mask,
                                                    uint8_t *initialized)
{
    if (!insns || !reachable || !in_mask || !initialized || count == 0) return false;
    memset(in_mask, 0, (size_t)count * sizeof(*in_mask));
    memset(initialized, 0, (size_t)((count + 7u) / 8u));
    in_mask[0] = entry_mask;
    espb_jit_analysis_set_reachable(initialized, 0);

    bool changed = true;
    uint32_t iterations = 0;
    const uint32_t iteration_limit = (uint32_t)count * 9u;
    while (changed && iterations++ < iteration_limit) {
        changed = false;
        for (uint16_t i = 0; i < count; ++i) {
            if (!espb_jit_analysis_reachable(reachable, i) ||
                !espb_jit_analysis_reachable(initialized, i)) continue;

            const uint64_t out = in_mask[i] | insns[i].write_mask;
            int16_t successors[ESPB_JIT_IR_MAX_BRANCH_TARGETS + 2];
            uint8_t successor_count = 0;
            const uint8_t kind = insns[i].decoded.branch_kind;
            if (kind == 1 || kind == 2)
                successors[successor_count++] = insns[i].decoded.target_index;
            if (kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
                successors[successor_count++] = insns[i].decoded.target_index;
                for (uint8_t k = 0; k < insns[i].decoded.branch_target_count; ++k)
                    successors[successor_count++] = insns[i].decoded.branch_targets[k];
            }
            if ((kind == 0 || kind == 2) &&
                (uint16_t)(i + 1u) < count)
                successors[successor_count++] = (int16_t)(i + 1u);

            for (uint8_t edge = 0; edge < successor_count; ++edge) {
                const int16_t dst = successors[edge];
                if (dst < 0 || dst >= (int16_t)count ||
                    !espb_jit_analysis_reachable(reachable, (uint16_t)dst)) continue;

                if (!espb_jit_analysis_reachable(initialized, (uint16_t)dst)) {
                    espb_jit_analysis_set_reachable(initialized, (uint16_t)dst);
                    in_mask[dst] = out;
                    changed = true;
                } else {
                    const uint64_t merged = in_mask[dst] & out;
                    if (merged != in_mask[dst]) {
                        in_mask[dst] = merged;
                        changed = true;
                    }
                }
            }
        }
    }
    if (changed) return false;
    for (uint16_t i = 0; i < count; ++i) {
        if (espb_jit_analysis_reachable(reachable, i) &&
            !espb_jit_analysis_reachable(initialized, i)) return false;
    }
    return true;
}

/*
 * Backward liveness for the upper 32-bit halves of virtual registers.
 * The caller may reuse the same storage after extracting the result.
 */
static inline bool espb_jit_analysis_high_liveness(const EspbJitAnalysisInsn *insns,
                                                    uint16_t count,
                                                    const uint8_t *reachable,
                                                    uint64_t *live_in)
{
    if (!insns || !reachable || !live_in || count == 0) return false;
    memset(live_in, 0, (size_t)count * sizeof(*live_in));

    bool changed = true;
    uint32_t iterations = 0;
    const uint32_t iteration_limit = (uint32_t)count * 9u;
    while (changed && iterations++ < iteration_limit) {
        changed = false;
        for (int32_t i = (int32_t)count - 1; i >= 0; --i) {
            if (!espb_jit_analysis_reachable(reachable, (uint16_t)i)) continue;

            uint64_t out = 0;
            if (insns[i].decoded.branch_kind == 1 || insns[i].decoded.branch_kind == 2) {
                const int16_t target = insns[i].decoded.target_index;
                if (target >= 0 && target < (int16_t)count &&
                    espb_jit_analysis_reachable(reachable, (uint16_t)target))
                    out |= live_in[target];
            }
            if (insns[i].decoded.branch_kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
                const int16_t target = insns[i].decoded.target_index;
                if (target >= 0 && target < (int16_t)count &&
                    espb_jit_analysis_reachable(reachable, (uint16_t)target))
                    out |= live_in[target];
                for (uint8_t k = 0; k < insns[i].decoded.branch_target_count; ++k) {
                    const int16_t cdst = insns[i].decoded.branch_targets[k];
                    if (cdst >= 0 && cdst < (int16_t)count &&
                        espb_jit_analysis_reachable(reachable, (uint16_t)cdst))
                        out |= live_in[cdst];
                }
            }
            if ((insns[i].decoded.branch_kind == 0 || insns[i].decoded.branch_kind == 2) &&
                (uint16_t)(i + 1) < count &&
                espb_jit_analysis_reachable(reachable, (uint16_t)(i + 1)))
                out |= live_in[i + 1];

            const uint64_t in = insns[i].high_read_mask | (out & ~insns[i].write_mask);
            if (in != live_in[i]) {
                live_in[i] = in;
                changed = true;
            }
        }
    }
    return !changed;
}

/*
 * Backward whole-function liveness over a predecoded CFG.
 * Caller owns all storage: no heap allocation and no target-specific policy.
 * Returns false if the supplied CFG does not converge within the bounded pass.
 */
static inline bool espb_jit_analysis_liveness(const EspbJitAnalysisInsn *insns,
                                               uint16_t count,
                                               const uint8_t *reachable,
                                               uint64_t *live_in)
{
    if (!insns || !reachable || !live_in || count == 0) return false;
    memset(live_in, 0, (size_t)count * sizeof(*live_in));

    bool changed = true;
    uint32_t iterations = 0;
    const uint32_t iteration_limit = (uint32_t)count * 9u;
    while (changed && iterations++ < iteration_limit) {
        changed = false;
        for (int32_t i = (int32_t)count - 1; i >= 0; --i) {
            if (!espb_jit_analysis_reachable(reachable, (uint16_t)i)) continue;

            uint64_t out = 0;
            if (insns[i].decoded.branch_kind == 1 || insns[i].decoded.branch_kind == 2) {
                const int16_t target = insns[i].decoded.target_index;
                if (target >= 0 && target < (int16_t)count &&
                    espb_jit_analysis_reachable(reachable, (uint16_t)target)) {
                    out |= live_in[target];
                }
            }
            if ((insns[i].decoded.branch_kind == 0 || insns[i].decoded.branch_kind == 2) &&
                (uint16_t)(i + 1) < count &&
                espb_jit_analysis_reachable(reachable, (uint16_t)(i + 1))) {
                out |= live_in[i + 1];
            }

            const uint64_t in = insns[i].read_mask | (out & ~insns[i].write_mask);
            if (in != live_in[i]) {
                live_in[i] = in;
                changed = true;
            }
        }
    }
    return !changed;
}


/* Validate the ordered operand contract before an allocator consumes it.
 * read_mask is retained for legacy dataflow, but it must agree with the
 * ordered source list (including repeated operands such as x = x + x).
 */

/* Compact architecture-neutral basic blocks built from decoded branch metadata. */
#define ESPB_JIT_ANALYSIS_NO_BLOCK UINT16_MAX

typedef struct {
    uint16_t first_insn;
    uint16_t insn_count;
    uint16_t succ0;
    uint16_t succ1;
} EspbJitAnalysisBlock;

/*
 * Partition a decoded instruction stream into reachable basic blocks.
 * All arrays are caller-owned and sized for count:
 * reachable/leaders: ceil(count / 8) bytes
 * queue/insn_to_block/blocks: count entries
 * A target_index of -1 on a branch denotes a function-exit edge.
 */
static inline bool espb_jit_analysis_build_blocks(
    const uint8_t *branch_kind, const int16_t *target_index, uint16_t count,
    uint8_t *reachable, uint16_t *queue, uint8_t *leaders,
    uint16_t *insn_to_block, EspbJitAnalysisBlock *blocks,
    uint16_t block_capacity, uint16_t *out_block_count)
{
    if (out_block_count) *out_block_count = 0;
    if (!branch_kind || !target_index || !reachable || !queue || !leaders ||
        !insn_to_block || !blocks || !out_block_count ||
        count == 0 || count == UINT16_MAX || block_capacity == 0) return false;

    const size_t bit_bytes = ((size_t)count + 7u) / 8u;
    memset(leaders, 0, bit_bytes);
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t kind = branch_kind[i];
        const int16_t target = target_index[i];
        if (kind > 3u) return false;
        if ((kind == 1u || kind == 2u) && target >= 0 &&
            (uint16_t)target >= count) return false;
        if (kind != 1u && kind != 2u && target >= 0) return false;
    }

    if (!espb_jit_analysis_build_reachable_edges(branch_kind, target_index,
                                                  count, reachable, queue))
        return false;

    espb_jit_analysis_set_reachable(leaders, 0);
    for (uint16_t i = 0; i < count; ++i) {
        if (!espb_jit_analysis_reachable(reachable, i)) continue;
        const uint8_t kind = branch_kind[i];
        if ((kind == 1u || kind == 2u) && target_index[i] >= 0)
            espb_jit_analysis_set_reachable(leaders, (uint16_t)target_index[i]);
        if ((kind == 1u || kind == 2u || kind == 3u) &&
            (uint16_t)(i + 1u) < count &&
            espb_jit_analysis_reachable(reachable, (uint16_t)(i + 1u)))
            espb_jit_analysis_set_reachable(leaders, (uint16_t)(i + 1u));
    }

    for (uint16_t i = 0; i < count; ++i)
        insn_to_block[i] = ESPB_JIT_ANALYSIS_NO_BLOCK;

    uint16_t block_count = 0;
    for (uint16_t i = 0; i < count; ++i) {
        if (!espb_jit_analysis_reachable(reachable, i) ||
            !espb_jit_analysis_reachable(leaders, i)) continue;
        if (block_count >= block_capacity) return false;

        const uint16_t block_id = block_count++;
        EspbJitAnalysisBlock *block = &blocks[block_id];
        block->first_insn = i;
        block->insn_count = 0;
        block->succ0 = ESPB_JIT_ANALYSIS_NO_BLOCK;
        block->succ1 = ESPB_JIT_ANALYSIS_NO_BLOCK;

        uint16_t cursor = i;
        while (cursor < count &&
               espb_jit_analysis_reachable(reachable, cursor) &&
               (cursor == i || !espb_jit_analysis_reachable(leaders, cursor))) {
            insn_to_block[cursor] = block_id;
            ++block->insn_count;
            const uint8_t kind = branch_kind[cursor];
            if (kind != 0u || (uint16_t)(cursor + 1u) >= count) break;
            ++cursor;
        }
    }

    for (uint16_t b = 0; b < block_count; ++b) {
        EspbJitAnalysisBlock *block = &blocks[b];
        const uint16_t last = (uint16_t)(block->first_insn +
                                         block->insn_count - 1u);
        const uint8_t kind = branch_kind[last];
        uint16_t target_block = ESPB_JIT_ANALYSIS_NO_BLOCK;
        uint16_t fallthrough_block = ESPB_JIT_ANALYSIS_NO_BLOCK;

        if ((kind == 1u || kind == 2u) && target_index[last] >= 0) {
            target_block = insn_to_block[(uint16_t)target_index[last]];
            if (target_block == ESPB_JIT_ANALYSIS_NO_BLOCK) return false;
        }
        if ((kind == 0u || kind == 2u) && (uint16_t)(last + 1u) < count &&
            espb_jit_analysis_reachable(reachable, (uint16_t)(last + 1u))) {
            fallthrough_block = insn_to_block[(uint16_t)(last + 1u)];
            if (fallthrough_block == ESPB_JIT_ANALYSIS_NO_BLOCK) return false;
        }

        if (kind == 0u) block->succ0 = fallthrough_block;
        else if (kind == 1u) block->succ0 = target_block;
        else if (kind == 2u) {
            block->succ0 = target_block;
            if (fallthrough_block != target_block)
                block->succ1 = fallthrough_block;
        }
    }

    *out_block_count = block_count;
    return block_count != 0u;
}

static inline bool espb_jit_analysis_validate_operands(const EspbJitAnalysisInsn *insns,
                                                        uint16_t count,
                                                        uint8_t max_reg)
{
    if (!insns || count == 0 || max_reg >= 64u) return false;
    for (uint16_t i = 0; i < count; ++i) {
        const EspbJitAnalysisInsn *in = &insns[i];
        if (in->decoded.operand_count > ESPB_JIT_IR_MAX_OPERANDS) return false;
        uint64_t source_mask = 0;
        for (uint8_t s = 0; s < in->decoded.operand_count; ++s) {
            if (in->decoded.operand_reg[s] > max_reg) return false;
            source_mask |= UINT64_C(1) << in->decoded.operand_reg[s];
        }
        if (source_mask != in->read_mask) return false;
        if (in->decoded.result_count) {
            if (in->decoded.result_reg[0] > max_reg ||
                in->write_mask != (UINT64_C(1) << in->decoded.result_reg[0])) return false;
        } else if (in->write_mask != 0u) {
            return false;
        }
    }
    return true;
}

#endif /* ESPB_JIT_ANALYSIS_H */
