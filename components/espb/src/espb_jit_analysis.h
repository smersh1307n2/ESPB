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
    uint8_t i64_mask;
    uint8_t branch_kind; /* 0=fallthrough, 1=BR, 2=BR_IF, 3=END */
} EspbJitAnalysisInsn;

static inline bool espb_jit_analysis_reachable(const uint8_t *bits, uint16_t index)
{
    return (bits[index >> 3] & (uint8_t)(1u << (index & 7u))) != 0;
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

#endif /* ESPB_JIT_ANALYSIS_H */
