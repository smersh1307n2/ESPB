/*
 * Architecture-neutral SSA-like JIT IR and CFG liveness.
 *
 * Values are compile-time identities, not runtime virtual registers. Backends
 * lower these values directly to their own physical register classes.
 * All storage is caller-owned; this layer never allocates memory.
 */
#ifndef ESPB_JIT_IR_H
#define ESPB_JIT_IR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ESPB_JIT_IR_NO_VALUE UINT16_MAX
#define ESPB_JIT_IR_NO_BLOCK UINT16_MAX

typedef struct {
    uint16_t first_insn;
    uint16_t insn_count;
    uint16_t first_phi;
    uint16_t phi_count;
    uint16_t succ0;
    uint16_t succ1;
} EspbJitIRBlock;

typedef struct {
    uint16_t result;
    uint16_t operand[3];
    uint8_t operand_count;
    uint8_t opcode;
    uint8_t flags;
    uint8_t reserved;
} EspbJitIRInsn;

typedef struct {
    uint16_t pred;
    uint16_t value;
} EspbJitIRPhiInput;

typedef struct {
    uint16_t result;
    uint16_t first_input;
    uint16_t input_count;
} EspbJitIRPhi;

typedef struct {
    uint16_t def_block;
    uint16_t def_insn;
    uint8_t type;
    uint8_t flags;
} EspbJitIRValue;

typedef struct {
    const EspbJitIRBlock *blocks;
    const EspbJitIRInsn *insns;
    const EspbJitIRPhi *phis;
    const EspbJitIRPhiInput *phi_inputs;
    const EspbJitIRValue *values;
    uint16_t block_count;
    uint16_t insn_count;
    uint16_t phi_count;
    uint16_t phi_input_count;
    uint16_t value_count;
} EspbJitIR;

/*
 * Required caller-owned storage:
 *   scratch: 3 * block_count * ceil(value_count / 64) uint64_t words
 *   live_in: block_count * ceil(value_count / 64) uint64_t words
 *   live_out: same as live_in
 *
 * scratch planes are use, def, and phi-def. Phi operands are edge uses and
 * therefore are added to predecessor live-out, not successor block use.
 */
static inline size_t espb_jit_ir_liveness_scratch_words(uint16_t block_count,
                                                        uint16_t value_count)
{
    const size_t words = ((size_t)value_count + 63u) / 64u;
    return (size_t)block_count * words * 3u;
}

static inline bool espb_jit_ir_has_edge(const EspbJitIR *ir,
                                        uint16_t from, uint16_t to)
{
    return ir && from < ir->block_count &&
           (ir->blocks[from].succ0 == to || ir->blocks[from].succ1 == to);
}

/* Validate structural ranges and all value/edge references before analysis. */
static inline bool espb_jit_ir_validate(const EspbJitIR *ir)
{
    if (!ir || !ir->blocks || !ir->insns || !ir->values ||
        ir->block_count == 0 || ir->value_count == 0 ||
        (ir->phi_count && (!ir->phis || !ir->phi_inputs))) return false;

    for (uint16_t b = 0; b < ir->block_count; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        if ((uint32_t)block->first_insn + block->insn_count > ir->insn_count ||
            (uint32_t)block->first_phi + block->phi_count > ir->phi_count)
            return false;
        if ((block->succ0 != ESPB_JIT_IR_NO_BLOCK && block->succ0 >= ir->block_count) ||
            (block->succ1 != ESPB_JIT_IR_NO_BLOCK && block->succ1 >= ir->block_count))
            return false;
    }

    for (uint16_t i = 0; i < ir->insn_count; ++i) {
        const EspbJitIRInsn *in = &ir->insns[i];
        if (in->operand_count > 3u ||
            (in->result != ESPB_JIT_IR_NO_VALUE && in->result >= ir->value_count))
            return false;
        for (uint8_t op = 0; op < in->operand_count; ++op)
            if (in->operand[op] == ESPB_JIT_IR_NO_VALUE ||
                in->operand[op] >= ir->value_count) return false;

        /* Every instruction belongs to exactly one block; definitions are unique. */
        uint16_t owner = ESPB_JIT_IR_NO_BLOCK;
        for (uint16_t b = 0; b < ir->block_count; ++b) {
            const EspbJitIRBlock *block = &ir->blocks[b];
            if (i >= block->first_insn &&
                i < (uint32_t)block->first_insn + block->insn_count) {
                if (owner != ESPB_JIT_IR_NO_BLOCK) return false;
                owner = b;
            }
        }
        if (owner == ESPB_JIT_IR_NO_BLOCK) return false;
        if (in->result != ESPB_JIT_IR_NO_VALUE &&
            (ir->values[in->result].def_block != owner ||
             ir->values[in->result].def_insn != i)) return false;
    }

    for (uint16_t v = 0; v < ir->value_count; ++v) {
        const EspbJitIRValue *value = &ir->values[v];
        if (value->def_block >= ir->block_count) return false;
        const EspbJitIRBlock *block = &ir->blocks[value->def_block];
        if (value->def_insn != ESPB_JIT_IR_NO_VALUE) {
            if (value->def_insn >= ir->insn_count ||
                value->def_insn < block->first_insn ||
                value->def_insn >= (uint32_t)block->first_insn + block->insn_count ||
                ir->insns[value->def_insn].result != v)
                return false;
        } else {
            bool found_phi = false;
            for (uint16_t p = 0; p < block->phi_count; ++p)
                if (ir->phis[block->first_phi + p].result == v) {
                    if (found_phi) return false;
                    found_phi = true;
                }
            if (!found_phi) return false;
        }
    }

    for (uint16_t b = 0; b < ir->block_count; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        for (uint16_t p = 0; p < block->phi_count; ++p) {
            const EspbJitIRPhi *phi = &ir->phis[block->first_phi + p];
            if (phi->result >= ir->value_count || phi->input_count == 0 ||
                (uint32_t)phi->first_input + phi->input_count > ir->phi_input_count ||
                ir->values[phi->result].def_block != b ||
                ir->values[phi->result].def_insn != ESPB_JIT_IR_NO_VALUE)
                return false;
            /* Each incoming predecessor appears once, and every CFG predecessor
               is represented. This keeps PHI edge semantics unambiguous. */
            uint16_t predecessor_count = 0;
            for (uint16_t pred = 0; pred < ir->block_count; ++pred) {
                if (espb_jit_ir_has_edge(ir, pred, b)) ++predecessor_count;
            }
            if (phi->input_count != predecessor_count) return false;
            for (uint16_t k = 0; k < phi->input_count; ++k) {
                const EspbJitIRPhiInput *input = &ir->phi_inputs[phi->first_input + k];
                if (input->pred >= ir->block_count || input->value >= ir->value_count ||
                    !espb_jit_ir_has_edge(ir, input->pred, b))
                    return false;
                for (uint16_t prior = 0; prior < k; ++prior)
                    if (ir->phi_inputs[phi->first_input + prior].pred == input->pred)
                        return false;
            }
        }
    }
    for (uint16_t p = 0; p < ir->phi_count; ++p) {
        uint16_t owners = 0;
        for (uint16_t b = 0; b < ir->block_count; ++b) {
            const EspbJitIRBlock *block = &ir->blocks[b];
            if (p >= block->first_phi &&
                p < (uint32_t)block->first_phi + block->phi_count) ++owners;
        }
        if (owners != 1) return false;
    }
    return true;
}

/*
 * Compute block-level SSA liveness. The caller must provide the storage sizes
 * documented above. Returns false for malformed IR or non-convergence.
 */
static inline bool espb_jit_ir_liveness(const EspbJitIR *ir,
                                        uint64_t *scratch,
                                        uint64_t *live_in,
                                        uint64_t *live_out)
{
    if (!scratch || !live_in || !live_out || !espb_jit_ir_validate(ir))
        return false;

    const size_t words = ((size_t)ir->value_count + 63u) / 64u;
    const size_t plane = (size_t)ir->block_count * words;
    uint64_t *use = scratch;
    uint64_t *def = scratch + plane;
    uint64_t *phi_def = scratch + plane * 2u;
    memset(scratch, 0, plane * 3u * sizeof(uint64_t));
    memset(live_in, 0, plane * sizeof(uint64_t));
    memset(live_out, 0, plane * sizeof(uint64_t));

    for (uint16_t b = 0; b < ir->block_count; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        uint64_t *b_use = use + (size_t)b * words;
        uint64_t *b_def = def + (size_t)b * words;
        uint64_t *b_phi = phi_def + (size_t)b * words;

        for (uint16_t p = 0; p < block->phi_count; ++p) {
            const uint16_t result = ir->phis[block->first_phi + p].result;
            const uint64_t bit = UINT64_C(1) << (result & 63u);
            b_def[result >> 6] |= bit;
            b_phi[result >> 6] |= bit;
        }
        for (uint16_t n = 0; n < block->insn_count; ++n) {
            const uint16_t insn_index = (uint16_t)(block->first_insn + n);
            const EspbJitIRInsn *in = &ir->insns[insn_index];
            if (in->result != ESPB_JIT_IR_NO_VALUE &&
                (ir->values[in->result].def_block != b ||
                 ir->values[in->result].def_insn != insn_index))
                return false;
            for (uint8_t op = 0; op < in->operand_count; ++op) {
                const uint16_t value = in->operand[op];
                const uint64_t bit = UINT64_C(1) << (value & 63u);
                const size_t word = value >> 6;
                if (!(b_def[word] & bit)) b_use[word] |= bit;
            }
            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                const uint16_t value = in->result;
                b_def[value >> 6] |= UINT64_C(1) << (value & 63u);
            }
        }
    }

    bool changed = true;
    uint32_t iterations = 0;
    const uint32_t limit = (uint32_t)ir->block_count * ir->value_count + 1u;
    while (changed && iterations++ < limit) {
        changed = false;
        for (int32_t bi = (int32_t)ir->block_count - 1; bi >= 0; --bi) {
            const uint16_t b = (uint16_t)bi;
            const EspbJitIRBlock *block = &ir->blocks[b];
            uint64_t *b_in = live_in + (size_t)b * words;
            uint64_t *b_out = live_out + (size_t)b * words;
            /* Build live-out from successor live-ins, excluding successor PHIs. */
            for (size_t w = 0; w < words; ++w) {
                uint64_t out = 0;
                const uint16_t succ[2] = {block->succ0, block->succ1};
                for (uint8_t e = 0; e < 2; ++e) {
                    const uint16_t s = succ[e];
                    if (s == ESPB_JIT_IR_NO_BLOCK || (e == 1 && s == succ[0])) continue;
                    const uint64_t *s_in = live_in + (size_t)s * words;
                    const uint64_t *s_phi = phi_def + (size_t)s * words;
                    out |= s_in[w] & ~s_phi[w];

                    const EspbJitIRBlock *sb = &ir->blocks[s];
                    for (uint16_t p = 0; p < sb->phi_count; ++p) {
                        const EspbJitIRPhi *phi = &ir->phis[sb->first_phi + p];
                        for (uint16_t k = 0; k < phi->input_count; ++k) {
                            const EspbJitIRPhiInput *input =
                                &ir->phi_inputs[phi->first_input + k];
                            if (input->pred == b && w == (input->value >> 6))
                                out |= UINT64_C(1) << (input->value & 63u);
                        }
                    }
                }
                const uint64_t in = use[(size_t)b * words + w] |
                                    (out & ~def[(size_t)b * words + w]);
                if (out != b_out[w] || in != b_in[w]) {
                    b_out[w] = out;
                    b_in[w] = in;
                    changed = true;
                }
            }
        }
    }
    return !changed;
}

#endif /* ESPB_JIT_IR_H */
