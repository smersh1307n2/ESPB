/*
 * Shared, architecture-neutral bytecode analysis primitives.
 * The decoder and physical-register policy remain backend-specific.
 */
#ifndef ESPB_JIT_ANALYSIS_H
#define ESPB_JIT_ANALYSIS_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint16_t offset;
    uint16_t target_offset;
    int16_t target_index;
    uint16_t read_mask;
    uint16_t write_mask;
    uint8_t high_read_mask;
    uint16_t i32_write_mask;
    uint8_t opcode;
    uint8_t dst_reg;
    uint8_t src_reg[3]; /* ordered bytecode operands; independent of read_mask */
    uint8_t src_count;
    uint8_t dst_valid;
    uint8_t i64_mask;
    uint8_t branch_kind; /* 0=fallthrough, 1=BR, 2=BR_IF, 3=END */
} EspbJitAnalysisInsn;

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
        const uint8_t kind = insns[i].branch_kind;
        if (kind > 3u) return false;

        if (kind == 1u || kind == 2u) {
            const int16_t target = insns[i].target_index;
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
                                                    uint16_t entry_mask,
                                                    uint16_t *in_mask,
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

            const uint16_t out = (uint16_t)(in_mask[i] | insns[i].write_mask);
            int16_t successors[2] = {-1, -1};
            uint8_t successor_count = 0;
            if (insns[i].branch_kind == 1 || insns[i].branch_kind == 2)
                successors[successor_count++] = insns[i].target_index;
            if ((insns[i].branch_kind == 0 || insns[i].branch_kind == 2) &&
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
                    const uint16_t merged = (uint16_t)(in_mask[dst] & out);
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
                                                    uint8_t *live_in)
{
    if (!insns || !reachable || !live_in || count == 0) return false;
    memset(live_in, 0, (size_t)count);

    bool changed = true;
    uint32_t iterations = 0;
    const uint32_t iteration_limit = (uint32_t)count * 9u;
    while (changed && iterations++ < iteration_limit) {
        changed = false;
        for (int32_t i = (int32_t)count - 1; i >= 0; --i) {
            if (!espb_jit_analysis_reachable(reachable, (uint16_t)i)) continue;

            uint8_t out = 0;
            if (insns[i].branch_kind == 1 || insns[i].branch_kind == 2) {
                const int16_t target = insns[i].target_index;
                if (target >= 0 && target < (int16_t)count &&
                    espb_jit_analysis_reachable(reachable, (uint16_t)target))
                    out |= live_in[target];
            }
            if ((insns[i].branch_kind == 0 || insns[i].branch_kind == 2) &&
                (uint16_t)(i + 1) < count &&
                espb_jit_analysis_reachable(reachable, (uint16_t)(i + 1)))
                out |= live_in[i + 1];

            const uint8_t in = (uint8_t)(insns[i].high_read_mask |
                                         (out & (uint8_t)~insns[i].write_mask));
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
                                               uint16_t *live_in)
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

            uint16_t out = 0;
            if (insns[i].branch_kind == 1 || insns[i].branch_kind == 2) {
                const int16_t target = insns[i].target_index;
                if (target >= 0 && target < (int16_t)count &&
                    espb_jit_analysis_reachable(reachable, (uint16_t)target)) {
                    out |= live_in[target];
                }
            }
            if ((insns[i].branch_kind == 0 || insns[i].branch_kind == 2) &&
                (uint16_t)(i + 1) < count &&
                espb_jit_analysis_reachable(reachable, (uint16_t)(i + 1))) {
                out |= live_in[i + 1];
            }

            const uint16_t in = (uint16_t)(insns[i].read_mask |
                                           (out & (uint16_t)~insns[i].write_mask));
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
static inline bool espb_jit_analysis_validate_operands(const EspbJitAnalysisInsn *insns,
                                                        uint16_t count,
                                                        uint8_t max_reg)
{
    if (!insns || count == 0 || max_reg >= 16u) return false;
    for (uint16_t i = 0; i < count; ++i) {
        const EspbJitAnalysisInsn *in = &insns[i];
        if (in->src_count > 3u) return false;
        uint16_t source_mask = 0;
        for (uint8_t s = 0; s < in->src_count; ++s) {
            if (in->src_reg[s] > max_reg) return false;
            source_mask |= (uint16_t)(1u << in->src_reg[s]);
        }
        if (source_mask != in->read_mask) return false;
        if (in->dst_valid) {
            if (in->dst_reg > max_reg ||
                in->write_mask != (uint16_t)(1u << in->dst_reg)) return false;
        } else if (in->write_mask != 0u) {
            return false;
        }
    }
    return true;
}

#endif /* ESPB_JIT_ANALYSIS_H */
