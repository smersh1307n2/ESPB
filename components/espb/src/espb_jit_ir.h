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
#define ESPB_JIT_IR_VALUE_ARGUMENT 0x01u
#define ESPB_JIT_IR_VALUE_WIDTH64 0x02u
/*
 * Successor slots beyond succ0/succ1 and decoded branch targets beyond the
 * primary target, sized for the switch tables the bytecode verifier admits.
 */
#define ESPB_JIT_IR_MAX_EXTRA_SUCC 6u
#define ESPB_JIT_IR_MAX_BRANCH_TARGETS 6u
/* branch_kind 4: multi-way terminator (BR_TABLE). target_index is the table
   default; branch_targets[] lists the case targets in table order. */
#define ESPB_JIT_IR_BRANCH_KIND_TABLE 4u

/*
 * Bytecode-vreg bitsets. The bounded SSA path admits up to 128 registers, so
 * a per-register set is two 64-bit words; backends capped at 64 registers
 * keep the high word zero and pay nothing at run time.
 */
#define ESPB_JIT_REG_MASK_REGS 128u
typedef struct { uint64_t w[2]; } EspbJitRegMask;

static inline void espb_jit_reg_mask_zero(EspbJitRegMask *m) {
    m->w[0] = 0u; m->w[1] = 0u;
}
static inline void espb_jit_reg_mask_all(EspbJitRegMask *m) {
    m->w[0] = UINT64_MAX; m->w[1] = UINT64_MAX;
}
static inline bool espb_jit_reg_mask_test(const EspbJitRegMask *m,
                                          unsigned reg) {
    return reg < ESPB_JIT_REG_MASK_REGS &&
        ((m->w[reg >> 6] >> (reg & 63u)) & 1u) != 0u;
}
static inline void espb_jit_reg_mask_set(EspbJitRegMask *m, unsigned reg) {
    if (reg < ESPB_JIT_REG_MASK_REGS)
        m->w[reg >> 6] |= UINT64_C(1) << (reg & 63u);
}
static inline void espb_jit_reg_mask_clear_bit(EspbJitRegMask *m,
                                               unsigned reg) {
    if (reg < ESPB_JIT_REG_MASK_REGS)
        m->w[reg >> 6] &= ~(UINT64_C(1) << (reg & 63u));
}
static inline bool espb_jit_reg_mask_any(const EspbJitRegMask *m) {
    return m->w[0] != 0u || m->w[1] != 0u;
}
static inline void espb_jit_reg_mask_or(EspbJitRegMask *d,
                                        const EspbJitRegMask *s) {
    d->w[0] |= s->w[0]; d->w[1] |= s->w[1];
}
/* d |= a & ~b */
static inline void espb_jit_reg_mask_and_not_or(EspbJitRegMask *d,
                                                const EspbJitRegMask *a,
                                                const EspbJitRegMask *b) {
    d->w[0] |= a->w[0] & ~b->w[0];
    d->w[1] |= a->w[1] & ~b->w[1];
}
static inline bool espb_jit_reg_mask_equal(const EspbJitRegMask *a,
                                           const EspbJitRegMask *b) {
    return a->w[0] == b->w[0] && a->w[1] == b->w[1];
}
/* True when any bit at or above reg_count is set. */
static inline bool espb_jit_reg_mask_exceeds(const EspbJitRegMask *m,
                                             unsigned reg_count) {
    for (unsigned r = reg_count; r < ESPB_JIT_REG_MASK_REGS; ++r)
        if (espb_jit_reg_mask_test(m, r)) return true;
    return false;
}

typedef struct {
    uint16_t first_insn;
    uint16_t insn_count;
    uint16_t first_phi;
    uint16_t phi_count;
    uint16_t succ0;
    uint16_t succ1;
    /*
     * Additional explicit successors for multi-way terminators such as
     * BR_TABLE. succ0 carries the table default; every table case lands in
     * extra_succ. All CFG consumers (edges, liveness, dominance, phi inputs)
     * iterate the combined successor set.
     */
    uint8_t extra_succ_count;
    uint16_t extra_succ[ESPB_JIT_IR_MAX_EXTRA_SUCC];
} EspbJitIRBlock;

#define ESPB_JIT_IR_INSN_HAS_RESULT2 0x01u

/*
 * Maximum decoded operands per instruction. Sized for the largest bytecode
 * call ABI (16 arguments) so imported/local calls travel through the same
 * decoded contract as every other opcode.
 */
#define ESPB_JIT_IR_MAX_OPERANDS 8u

typedef struct {
    uint16_t result;
    uint16_t operand[ESPB_JIT_IR_MAX_OPERANDS];
    uint8_t operand_count;
    uint8_t opcode;
    uint8_t flags;
    uint8_t reserved;
    /* Optional second definition for decoded multi-result instructions.
       It is meaningful only when HAS_RESULT2 is set, preserving old initializers. */
    uint16_t result2;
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
    if (!ir || from >= ir->block_count) return false;
    const EspbJitIRBlock *block = &ir->blocks[from];
    if (block->succ0 == to || block->succ1 == to) return true;
    for (uint8_t k = 0; k < block->extra_succ_count; ++k)
        if (block->extra_succ[k] == to) return true;
    return false;
}

static inline bool espb_jit_ir_block_lists_extra(
    const EspbJitIRBlock *block, uint16_t to)
{
    if (!block) return false;
    for (uint8_t k = 0; k < block->extra_succ_count; ++k)
        if (block->extra_succ[k] == to) return true;
    return false;
}

static inline bool espb_jit_ir_block_has_succ(
    const EspbJitIRBlock *block, uint16_t to)
{
    if (!block) return false;
    if (block->succ0 == to || block->succ1 == to) return true;
    return espb_jit_ir_block_lists_extra(block, to);
}

/* Combined successor set of a block: succ0/succ1 plus the multi-way
 * terminator's extra successors. Capacity
 * ESPB_JIT_IR_MAX_EXTRA_SUCC + 2. Duplicates are preserved so callers
 * that measure edge multiplicity keep their behavior. */
static inline uint8_t espb_jit_ir_block_succ_list(
    const EspbJitIRBlock *block, uint16_t out[ESPB_JIT_IR_MAX_EXTRA_SUCC + 2u])
{
    uint8_t n = 0;
    if (!block) return 0u;
    if (block->succ0 != ESPB_JIT_IR_NO_BLOCK) out[n++] = block->succ0;
    if (block->succ1 != ESPB_JIT_IR_NO_BLOCK) out[n++] = block->succ1;
    for (uint8_t k = 0; k < block->extra_succ_count &&
                        k < ESPB_JIT_IR_MAX_EXTRA_SUCC; ++k)
        if (block->extra_succ[k] != ESPB_JIT_IR_NO_BLOCK)
            out[n++] = block->extra_succ[k];
    return n;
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
        if (block->extra_succ_count > ESPB_JIT_IR_MAX_EXTRA_SUCC)
            return false;
        for (uint8_t k = 0; k < block->extra_succ_count; ++k)
            if (block->extra_succ[k] == ESPB_JIT_IR_NO_BLOCK ||
                block->extra_succ[k] >= ir->block_count)
                return false;
    }

    for (uint16_t i = 0; i < ir->insn_count; ++i) {
        /*
         * CFG construction deliberately omits unreachable bytecode. Such
         * instructions remain in the decoded array for stable indices, but
         * are not part of the SSA graph and must not be validated as SSA uses.
         */
        uint16_t owner = ESPB_JIT_IR_NO_BLOCK;
        for (uint16_t b = 0; b < ir->block_count; ++b) {
            const EspbJitIRBlock *block = &ir->blocks[b];
            if (i >= block->first_insn &&
                i < (uint32_t)block->first_insn + block->insn_count) {
                if (owner != ESPB_JIT_IR_NO_BLOCK) return false;
                owner = b;
            }
        }
        if (owner == ESPB_JIT_IR_NO_BLOCK) continue;

        const EspbJitIRInsn *in = &ir->insns[i];
        if (in->operand_count > ESPB_JIT_IR_MAX_OPERANDS ||
            (in->result != ESPB_JIT_IR_NO_VALUE && in->result >= ir->value_count))
            return false;
        if (in->flags & (uint8_t)~ESPB_JIT_IR_INSN_HAS_RESULT2) return false;
        if (in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) {
            if (in->result2 == ESPB_JIT_IR_NO_VALUE ||
                in->result2 >= ir->value_count || in->result2 == in->result)
                return false;
        }
        for (uint8_t op = 0; op < in->operand_count; ++op)
            if (in->operand[op] == ESPB_JIT_IR_NO_VALUE ||
                in->operand[op] >= ir->value_count) return false;

        if (in->result != ESPB_JIT_IR_NO_VALUE &&
            (ir->values[in->result].def_block != owner ||
             ir->values[in->result].def_insn != i)) return false;
        if ((in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) &&
            (ir->values[in->result2].def_block != owner ||
             ir->values[in->result2].def_insn != i)) return false;
    }

    for (uint16_t v = 0; v < ir->value_count; ++v) {
        const EspbJitIRValue *value = &ir->values[v];
        if (value->def_block >= ir->block_count ||
            (value->flags & (uint8_t)~(ESPB_JIT_IR_VALUE_ARGUMENT |
                                       ESPB_JIT_IR_VALUE_WIDTH64))) return false;
        const EspbJitIRBlock *block = &ir->blocks[value->def_block];
        if (value->def_insn != ESPB_JIT_IR_NO_VALUE) {
            if ((value->flags & ESPB_JIT_IR_VALUE_ARGUMENT) ||
                value->def_insn >= ir->insn_count ||
                value->def_insn < block->first_insn ||
                value->def_insn >= (uint32_t)block->first_insn + block->insn_count ||
                (ir->insns[value->def_insn].result != v &&
                 !((ir->insns[value->def_insn].flags & ESPB_JIT_IR_INSN_HAS_RESULT2) &&
                   ir->insns[value->def_insn].result2 == v)))
                return false;
        } else if (value->flags & ESPB_JIT_IR_VALUE_ARGUMENT) {
            /* Function arguments are definitions at entry-block position 0. */
            if (value->def_block != 0u) return false;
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

        for (uint16_t v = 0; v < ir->value_count; ++v) {
            const EspbJitIRValue *value = &ir->values[v];
            if (value->def_block == b &&
                (value->flags & ESPB_JIT_IR_VALUE_ARGUMENT)) {
                b_def[v >> 6] |= UINT64_C(1) << (v & 63u);
            }
        }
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
            if (in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) {
                const uint16_t value = in->result2;
                if (ir->values[value].def_block != b ||
                    ir->values[value].def_insn != insn_index) return false;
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
                for (uint8_t k = 0; k < block->extra_succ_count; ++k) {
                    const uint16_t s = block->extra_succ[k];
                    if (s == ESPB_JIT_IR_NO_BLOCK || s == succ[0] || s == succ[1])
                        continue;
                    const uint64_t *s_in = live_in + (size_t)s * words;
                    const uint64_t *s_phi = phi_def + (size_t)s * words;
                    out |= s_in[w] & ~s_phi[w];

                    const EspbJitIRBlock *sb = &ir->blocks[s];
                    for (uint16_t p = 0; p < sb->phi_count; ++p) {
                        const EspbJitIRPhi *phi = &ir->phis[sb->first_phi + p];
                        for (uint16_t ki = 0; ki < phi->input_count; ++ki) {
                            const EspbJitIRPhiInput *input =
                                &ir->phi_inputs[phi->first_input + ki];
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

/*
 * Build an exact CFG interference graph after collapsing SSA values into
 * caller-defined allocation groups. A self-edge means two values that must
 * share a group are simultaneously live and cannot be coalesced without
 * explicit PHI edge copies.
 */
static inline bool espb_jit_ir_build_group_interference(
    const EspbJitIR *ir, const uint16_t *value_group, uint16_t group_count,
    uint8_t *conflicts, uint16_t conflict_stride,
    uint64_t *scratch, size_t scratch_words,
    uint64_t *live_in, uint64_t *live_out, size_t live_words,
    uint64_t *live, size_t temporary_words)
{
    if (!ir || !value_group || group_count == 0u || group_count > 512u ||
        !conflicts || !scratch || !live_in || !live_out || !live ||
        !espb_jit_ir_validate(ir))
        return false;
    const size_t words = ((size_t)ir->value_count + 63u) / 64u;
    const size_t plane = (size_t)ir->block_count * words;
    const size_t required_scratch =
        espb_jit_ir_liveness_scratch_words(ir->block_count, ir->value_count);
    if (conflict_stride < (group_count + 7u) / 8u ||
        scratch_words < required_scratch || live_words < plane ||
        temporary_words < words)
        return false;
    for (uint16_t v = 0; v < ir->value_count; ++v)
        if (value_group[v] >= group_count) return false;
    memset(conflicts, 0, (size_t)group_count * conflict_stride);
    if (!espb_jit_ir_liveness(ir, scratch, live_in, live_out)) return false;

    for (uint16_t b = 0; b < ir->block_count; ++b) {
        memcpy(live, live_out + (size_t)b * words, words * sizeof(uint64_t));
        const EspbJitIRBlock *block = &ir->blocks[b];
        for (uint16_t n = block->insn_count; n != 0u; --n) {
            const EspbJitIRInsn *in =
                &ir->insns[(uint16_t)(block->first_insn + n - 1u)];
            const uint16_t defs[2] = {
                in->result,
                (in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2)
                    ? in->result2 : ESPB_JIT_IR_NO_VALUE
            };
            for (uint8_t d = 0; d < 2u; ++d) {
                const uint16_t value = defs[d];
                if (value == ESPB_JIT_IR_NO_VALUE) continue;
                if (value >= ir->value_count) return false;
                const uint16_t group = value_group[value];
                for (size_t w = 0; w < words; ++w) {
                    uint64_t bits = live[w];
                    while (bits != 0u) {
                        const uint32_t other =
                            (uint32_t)(w * 64u) + (uint32_t)__builtin_ctzll(bits);
                        if (other < ir->value_count && other != value) {
                            const uint16_t other_group = value_group[other];
                            conflicts[(size_t)group * conflict_stride +
                                      (other_group >> 3)] |=
                                (uint8_t)(1u << (other_group & 7u));
                            conflicts[(size_t)other_group * conflict_stride +
                                      (group >> 3)] |=
                                (uint8_t)(1u << (group & 7u));
                        }
                        bits &= bits - 1u;
                    }
                }
            }
            for (uint8_t d = 0; d < 2u; ++d) {
                const uint16_t value = defs[d];
                if (value != ESPB_JIT_IR_NO_VALUE)
                    live[value >> 6] &= ~(UINT64_C(1) << (value & 63u));
            }
            for (uint8_t op = 0; op < in->operand_count; ++op) {
                const uint16_t value = in->operand[op];
                if (value >= ir->value_count) return false;
                live[value >> 6] |= UINT64_C(1) << (value & 63u);
            }
        }

        /* PHI definitions occur at block entry; operands are predecessor uses. */
        for (uint16_t p = 0; p < block->phi_count; ++p) {
            const uint16_t value = ir->phis[block->first_phi + p].result;
            if (value >= ir->value_count) return false;
            const uint16_t group = value_group[value];
            for (size_t w = 0; w < words; ++w) {
                uint64_t bits = live[w];
                while (bits != 0u) {
                    const uint32_t other =
                        (uint32_t)(w * 64u) + (uint32_t)__builtin_ctzll(bits);
                    if (other < ir->value_count && other != value) {
                        const uint16_t other_group = value_group[other];
                        conflicts[(size_t)group * conflict_stride +
                                  (other_group >> 3)] |=
                            (uint8_t)(1u << (other_group & 7u));
                        conflicts[(size_t)other_group * conflict_stride +
                                  (group >> 3)] |=
                            (uint8_t)(1u << (group & 7u));
                    }
                    bits &= bits - 1u;
                }
            }
            live[value >> 6] &= ~(UINT64_C(1) << (value & 63u));
        }

        /* All values live at block entry interfere with each other. */
        const uint64_t *entry = live_in + (size_t)b * words;
        for (uint16_t a = 0; a < ir->value_count; ++a) {
            if (!(entry[a >> 6] & (UINT64_C(1) << (a & 63u)))) continue;
            const uint16_t ga = value_group[a];
            for (uint16_t other = (uint16_t)(a + 1u);
                 other < ir->value_count; ++other) {
                if (!(entry[other >> 6] &
                      (UINT64_C(1) << (other & 63u)))) continue;
                const uint16_t gb = value_group[other];
                conflicts[(size_t)ga * conflict_stride + (gb >> 3)] |=
                    (uint8_t)(1u << (gb & 7u));
                conflicts[(size_t)gb * conflict_stride + (ga >> 3)] |=
                    (uint8_t)(1u << (ga & 7u));
            }
        }
    }
    return true;
}


/*
 * Dominance validation scratch:
 *   dominators: 2 * block_count * ceil(block_count / 64) uint64_t words
 *   reachable:  block_count bytes
 *
 * Entry block 0 is the sole root. Unreachable blocks and edges back into the
 * entry are rejected deliberately; lowering must not emit dead CFG regions.
 */
static inline size_t espb_jit_ir_dominance_scratch_words(uint16_t block_count)
{
    const size_t words = ((size_t)block_count + 63u) / 64u;
    return (size_t)block_count * words * 2u;
}

static inline bool espb_jit_ir_validate_dominance(const EspbJitIR *ir,
                                                  uint64_t *dom,
                                                  uint8_t *reachable)
{
    if (!dom || !reachable || !espb_jit_ir_validate(ir)) return false;

    const uint16_t count = ir->block_count;
    const size_t words = ((size_t)count + 63u) / 64u;
    const size_t total = (size_t)count * words;
    uint64_t *current = dom;
    uint64_t *next_dom = dom + total;
    memset(dom, 0, total * 2u * sizeof(uint64_t));
    memset(reachable, 0, (size_t)count);

    /* Reachability fixed point from entry block 0. */
    reachable[0] = 1;
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint16_t b = 0; b < count; ++b) {
            if (!reachable[b]) continue;
            const uint16_t succ[2] = {ir->blocks[b].succ0, ir->blocks[b].succ1};
            for (uint8_t e = 0; e < 2; ++e) {
                const uint16_t s = succ[e];
                if (s == ESPB_JIT_IR_NO_BLOCK || (e == 1 && s == succ[0])) continue;
                if (s == 0) return false;
                if (!reachable[s]) {
                    reachable[s] = 1;
                    changed = true;
                }
            }
            for (uint8_t k = 0; k < ir->blocks[b].extra_succ_count; ++k) {
                const uint16_t s = ir->blocks[b].extra_succ[k];
                if (s == ESPB_JIT_IR_NO_BLOCK || s == succ[0] || s == succ[1])
                    continue;
                if (s == 0) return false;
                if (!reachable[s]) {
                    reachable[s] = 1;
                    changed = true;
                }
            }
        }
    }
    for (uint16_t b = 0; b < count; ++b)
        if (!reachable[b]) return false;

    /* dom(entry) = {entry}; all other reachable blocks start at the universe. */
    current[0] = UINT64_C(1);
    for (uint16_t b = 1; b < count; ++b) {
        uint64_t *row = current + (size_t)b * words;
        for (size_t w = 0; w < words; ++w) row[w] = UINT64_MAX;
        if ((count & 63u) != 0u)
            row[words - 1u] &= (UINT64_C(1) << (count & 63u)) - 1u;
    }

    /* Iterative set intersection; double-buffered caller scratch avoids VLAs. */
    changed = true;
    uint32_t iterations = 0;
    const uint32_t limit = (uint32_t)count * count + 1u;
    while (changed && iterations++ < limit) {
        changed = false;
        memcpy(next_dom, current, total * sizeof(uint64_t));
        for (uint16_t b = 1; b < count; ++b) {
            uint64_t *row = next_dom + (size_t)b * words;
            for (size_t w = 0; w < words; ++w) row[w] = UINT64_MAX;
            bool has_pred = false;
            for (uint16_t pred = 0; pred < count; ++pred) {
                if (!espb_jit_ir_has_edge(ir, pred, b)) continue;
                const uint64_t *pred_row = current + (size_t)pred * words;
                for (size_t w = 0; w < words; ++w) row[w] &= pred_row[w];
                has_pred = true;
            }
            if (!has_pred) return false;
            row[b >> 6] |= UINT64_C(1) << (b & 63u);
        }
        for (size_t i = 0; i < total; ++i)
            if (current[i] != next_dom[i]) changed = true;
        uint64_t *swap = current;
        current = next_dom;
        next_dom = swap;
    }
    if (changed) return false;
    if (current != dom) memcpy(dom, current, total * sizeof(uint64_t));

    /* Ordinary instruction operands: definitions dominate uses, and a
       same-block definition must occur strictly earlier in instruction order. */
    for (uint16_t b = 0; b < count; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        for (uint16_t n = 0; n < block->insn_count; ++n) {
            const uint16_t index = (uint16_t)(block->first_insn + n);
            const EspbJitIRInsn *in = &ir->insns[index];
            for (uint8_t op = 0; op < in->operand_count; ++op) {
                const EspbJitIRValue *value = &ir->values[in->operand[op]];
                if (value->def_block == b) {
                    /* PHI definitions are available at block entry. */
                    if (value->def_insn != ESPB_JIT_IR_NO_VALUE &&
                        value->def_insn >= index) return false;
                } else {
                    const uint64_t *row = dom + (size_t)b * words;
                    if (!(row[value->def_block >> 6] &
                          (UINT64_C(1) << (value->def_block & 63u)))) return false;
                }
            }
        }
    }

    /* PHI operands are uses on predecessor edges, not in the PHI block. */
    for (uint16_t b = 0; b < count; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        for (uint16_t p = 0; p < block->phi_count; ++p) {
            const EspbJitIRPhi *phi = &ir->phis[block->first_phi + p];
            for (uint16_t k = 0; k < phi->input_count; ++k) {
                const EspbJitIRPhiInput *input =
                    &ir->phi_inputs[phi->first_input + k];
                const EspbJitIRValue *value = &ir->values[input->value];
                if (value->def_block == input->pred) continue;
                const uint64_t *row = dom + (size_t)input->pred * words;
                if (!(row[value->def_block >> 6] &
                      (UINT64_C(1) << (value->def_block & 63u)))) return false;
            }
        }
    }
    return true;
}


/*
 * Validate SSA dominance by walking the immediate-dominator tree, avoiding
 * a reconstructed block_count-squared dominator matrix.
 */
static inline bool espb_jit_ir_validate_dominance_idom(
    const EspbJitIR *ir, const uint16_t *idom)
{
    if (!idom || !espb_jit_ir_validate(ir) ||
        idom[0] != ESPB_JIT_IR_NO_BLOCK) return false;
    const uint16_t count = ir->block_count;
    for (uint16_t b = 1; b < count; ++b) {
        if (idom[b] >= count || idom[b] == b) return false;
        uint16_t r = b, steps = 0u;
        while (r != 0u && ++steps <= count) r = idom[r];
        if (r != 0u) return false;
    }
    for (uint16_t b = 0; b < count; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        for (uint16_t n = 0; n < block->insn_count; ++n) {
            uint16_t index = (uint16_t)(block->first_insn + n);
            const EspbJitIRInsn *in = &ir->insns[index];
            for (uint8_t op = 0; op < in->operand_count; ++op) {
                uint16_t def = ir->values[in->operand[op]].def_block;
                if (def == b) {
                    uint16_t di = ir->values[in->operand[op]].def_insn;
                    if (di != ESPB_JIT_IR_NO_VALUE && di >= index) return false;
                } else {
                    uint16_t r = b, steps = 0u;
                    while (r != def && r != 0u && ++steps <= count) r = idom[r];
                    if (r != def) return false;
                }
            }
        }
        for (uint16_t p = 0; p < block->phi_count; ++p) {
            const EspbJitIRPhi *phi = &ir->phis[block->first_phi + p];
            for (uint16_t k = 0; k < phi->input_count; ++k) {
                const EspbJitIRPhiInput *in = &ir->phi_inputs[phi->first_input + k];
                uint16_t def = ir->values[in->value].def_block;
                if (def == in->pred) continue;
                uint16_t r = in->pred, steps = 0u;
                while (r != def && r != 0u && ++steps <= count) r = idom[r];
                if (r != def) return false;
            }
        }
    }
    return true;
}

/*
 * Conservative live intervals in reverse-postorder. Values defined by PHIs
 * are available at block entry; PHI operands are edge uses at predecessor
 * exits. RPO is a safe linearization for SSA dominance, while branch-disjoint
 * ranges may conservatively overlap until a backend performs splitting.
 */
typedef struct {
    uint32_t first;
    uint32_t last;
    uint8_t type;
    uint8_t width;
    uint8_t flags;
    uint8_t reserved;
} EspbJitIRLiveInterval;

static inline bool espb_jit_ir_build_rpo_live_intervals(
    const EspbJitIR *ir, const uint16_t *rpo_index,
    uint16_t rpo_capacity, uint32_t *block_positions,
    uint16_t block_position_capacity, EspbJitIRLiveInterval *intervals,
    uint16_t interval_capacity, uint32_t *out_position_count)
{
    if (out_position_count) *out_position_count = 0u;
    if (!rpo_index || !block_positions || !intervals || !out_position_count ||
        !espb_jit_ir_validate(ir) || rpo_capacity < ir->block_count ||
        block_position_capacity < ir->block_count ||
        interval_capacity < ir->value_count || rpo_index[0] != 0u)
        return false;
    const uint16_t blocks = ir->block_count;
    uint32_t position = 0u;
    for (uint16_t order = 0; order < blocks; ++order) {
        uint16_t found = ESPB_JIT_IR_NO_BLOCK;
        for (uint16_t b = 0; b < blocks; ++b) {
            if (rpo_index[b] != order) continue;
            if (found != ESPB_JIT_IR_NO_BLOCK) return false;
            found = b;
        }
        if (found == ESPB_JIT_IR_NO_BLOCK) return false;
        block_positions[found] = position;
        const uint32_t span = (uint32_t)ir->blocks[found].insn_count + 2u;
        if (span > UINT32_MAX - position) return false;
        position += span;
    }

    for (uint16_t v = 0; v < ir->value_count; ++v) {
        const EspbJitIRValue *value = &ir->values[v];
        if (value->def_block >= blocks) return false;
        const EspbJitIRBlock *block = &ir->blocks[value->def_block];
        uint32_t first = block_positions[value->def_block];
        if (value->def_insn != ESPB_JIT_IR_NO_VALUE) {
            if (value->def_insn < block->first_insn ||
                value->def_insn >= (uint32_t)block->first_insn + block->insn_count)
                return false;
            first += 1u + (uint32_t)(value->def_insn - block->first_insn);
        }
        intervals[v] = (EspbJitIRLiveInterval){
            first, first, value->type,
            (value->flags & ESPB_JIT_IR_VALUE_WIDTH64) ? 64u : 32u,
            value->flags, 0u
        };
    }

    for (uint16_t b = 0; b < blocks; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        for (uint16_t n = 0; n < block->insn_count; ++n) {
            const uint16_t index = (uint16_t)(block->first_insn + n);
            const uint32_t use_position = block_positions[b] + 1u + n;
            const EspbJitIRInsn *in = &ir->insns[index];
            for (uint8_t op = 0; op < in->operand_count; ++op) {
                const uint16_t value = in->operand[op];
                if (value >= ir->value_count ||
                    intervals[value].first > use_position) return false;
                if (intervals[value].last < use_position)
                    intervals[value].last = use_position;
            }
        }
        for (uint16_t p = 0; p < block->phi_count; ++p) {
            const EspbJitIRPhi *phi = &ir->phis[block->first_phi + p];
            for (uint16_t k = 0; k < phi->input_count; ++k) {
                const EspbJitIRPhiInput *input =
                    &ir->phi_inputs[phi->first_input + k];
                if (input->pred >= blocks) return false;
                const EspbJitIRBlock *pred = &ir->blocks[input->pred];
                /* A PHI operand is consumed on its own incoming CFG edge:
                   place its use at the predecessor's exit, not the
                   successor's exit. This is essential for loop backedges
                   and keeps the interval consistent with SSA edge semantics. */
                /* Positions are: block entry, N instruction slots,
                   then one edge slot before the next block's entry. */
                const uint32_t edge_position =
                    block_positions[input->pred] + pred->insn_count + 1u;
                const uint16_t value = input->value;
                if (value >= ir->value_count ||
                    intervals[value].first > edge_position) return false;
                if (intervals[value].last < edge_position)
                    intervals[value].last = edge_position;
            }
        }
    }
    *out_position_count = position;
    return true;
}

/*
 * Sub-slot RPO live intervals: uses occur at even sub-slots (2*pos) and
 * instruction definitions occur at odd sub-slots (2*pos + 1).
 * A value whose last use is at instruction P ends at 2*P, so a result defined
 * at instruction P starts at 2*P + 1 and can reuse the dying input register
 * while still satisfying closed-interval validation.
 */
static inline bool espb_jit_ir_build_rpo_subslot_intervals(
    const EspbJitIR *ir, const uint16_t *block_rpo, uint16_t block_rpo_capacity,
    uint32_t *block_positions, uint16_t block_position_capacity,
    EspbJitIRLiveInterval *intervals, uint16_t interval_capacity,
    uint32_t *out_position_count)
{
    if (out_position_count) *out_position_count = 0;
    if (!ir || !block_rpo || !block_positions || !intervals ||
        !out_position_count || !espb_jit_ir_validate(ir)) return false;

    const uint16_t blocks = ir->block_count;
    if (block_rpo_capacity < blocks || block_position_capacity < blocks ||
        interval_capacity < ir->value_count) return false;

    uint32_t position = 0u;
    for (uint16_t r = 0; r < blocks; ++r) {
        uint16_t found = ESPB_JIT_IR_NO_BLOCK;
        for (uint16_t b = 0; b < blocks; ++b) {
            if (block_rpo[b] != r) continue;
            if (found != ESPB_JIT_IR_NO_BLOCK) return false;
            found = b;
        }
        if (found == ESPB_JIT_IR_NO_BLOCK) return false;
        block_positions[found] = position;
        const uint32_t span = (uint32_t)ir->blocks[found].insn_count + 2u;
        if (span > (UINT32_MAX / 2u) - position) return false;
        position += span;
    }

    for (uint16_t v = 0; v < ir->value_count; ++v) {
        const EspbJitIRValue *value = &ir->values[v];
        if (value->def_block >= blocks) return false;
        const EspbJitIRBlock *block = &ir->blocks[value->def_block];
        uint32_t first = block_positions[value->def_block] * 2u;
        if (value->def_insn != ESPB_JIT_IR_NO_VALUE) {
            if (value->def_insn < block->first_insn ||
                value->def_insn >= (uint32_t)block->first_insn + block->insn_count)
                return false;
            first = (block_positions[value->def_block] + 1u +
                     (uint32_t)(value->def_insn - block->first_insn)) * 2u + 1u;
        }
        intervals[v] = (EspbJitIRLiveInterval){
            first, first, value->type,
            (value->flags & ESPB_JIT_IR_VALUE_WIDTH64) ? 64u : 32u,
            value->flags, 0u
        };
    }

    for (uint16_t b = 0; b < blocks; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        for (uint16_t n = 0; n < block->insn_count; ++n) {
            const uint16_t index = (uint16_t)(block->first_insn + n);
            const uint32_t use_position =
                (block_positions[b] + 1u + n) * 2u;
            const EspbJitIRInsn *in = &ir->insns[index];
            for (uint8_t op = 0; op < in->operand_count; ++op) {
                const uint16_t value = in->operand[op];
                if (value >= ir->value_count ||
                    intervals[value].first > use_position) return false;
                if (intervals[value].last < use_position)
                    intervals[value].last = use_position;
            }
        }
        for (uint16_t p = 0; p < block->phi_count; ++p) {
            const EspbJitIRPhi *phi = &ir->phis[block->first_phi + p];
            for (uint16_t k = 0; k < phi->input_count; ++k) {
                const EspbJitIRPhiInput *input =
                    &ir->phi_inputs[phi->first_input + k];
                if (input->pred >= blocks) return false;
                const EspbJitIRBlock *pred = &ir->blocks[input->pred];
                const uint32_t edge_position =
                    (block_positions[input->pred] + pred->insn_count + 1u) * 2u;
                const uint16_t value = input->value;
                if (value >= ir->value_count ||
                    intervals[value].first > edge_position) return false;
                if (intervals[value].last < edge_position)
                    intervals[value].last = edge_position;
            }
        }
    }
    *out_position_count = position * 2u;
    return true;
}

/*
 * Common decoded-instruction contract shared by architecture frontends.
 * Register IDs remain bytecode-register numbers until SSA renaming; widths
 * travel beside the logical IR so lowering never has to reconstruct them from
 * lossy read/write masks. Control-flow metadata is stored in the same record,
 * so CFG construction does not need parallel branch arrays.
 */
typedef struct {
    uint8_t opcode;
    uint8_t operand_count;
    uint8_t result_count;
    uint8_t operand_reg[ESPB_JIT_IR_MAX_OPERANDS];
    uint8_t result_reg[2];
    uint8_t operand_width[ESPB_JIT_IR_MAX_OPERANDS]; /* 32 or 64 bits */
    uint8_t result_width[2];  /* 32 or 64 bits */
    uint8_t branch_kind;      /* 0=fallthrough, 1=BR, 2=BR_IF, 3=terminator,
                                 4=BR_TABLE (multi-way, no fallthrough) */
    int16_t target_index;     /* instruction index, -1 when no explicit target */
    uint8_t branch_target_count;  /* valid entries in branch_targets[] */
    int16_t branch_targets[ESPB_JIT_IR_MAX_BRANCH_TARGETS];
} EspbJitIRDecodedInsn;

/*
 * Conservative call-effect classification for bytecode operations. The union
 * covers helper/direct-call lowerings on Xtensa and RV32; a false positive
 * only restricts allocation to call-preserved registers, while a false
 * negative would corrupt a live value across a helper call.
 */
static inline bool espb_jit_ir_opcode_may_call(uint8_t opcode)
{
    switch (opcode) {
        case 0x00: case 0x01: case 0x02: case 0x03: case 0x04:
        case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A:
        case 0x0B: case 0x0D: case 0x16: case 0x17: case 0x18:
        case 0x19: case 0x1D: case 0x1E: case 0x1F: case 0x27:
        case 0x32: case 0x33: case 0x34: case 0x36: case 0x37:
        case 0x43: case 0x44: case 0x45: case 0x46:
        case 0x52: case 0x53: case 0x54: case 0x55: case 0x56:
        case 0x60: case 0x61: case 0x62: case 0x63: case 0x64:
        case 0x65: case 0x67: case 0x68: case 0x69: case 0x6A:
        case 0x6B: case 0x6C: case 0x6D: case 0x6F:
        case 0x74: case 0x76: case 0x78: case 0x79:
        case 0x84: case 0x85: case 0x86: case 0x87: case 0x8F:
        case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xA8:
        case 0xA9: case 0xAA: case 0xAB: case 0xAC: case 0xAD:
        case 0xAE: case 0xAF: case 0xB0: case 0xB1: case 0xB2:
        case 0xB3: case 0xB4: case 0xB5: case 0xCC: case 0xD0:
        case 0xD3: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        case 0xE0: case 0xE5: case 0xE6: case 0xEB: case 0xEC:
        case 0xED: case 0xEE: case 0xF0: case 0xF1: case 0xF2:
        case 0xF3: case 0xF4: case 0xF5: case 0xF6:
            return true;
        default:
            return false;
    }
}

/*
 * Mark SSA values whose live ranges strictly cross a call emitted by the
 * given backend predicate. The instruction position formula matches
 * espb_jit_ir_build_rpo_subslot_intervals(): every IR instruction occupies a
 * use subslot at (block_positions[b] + 1 + n) * 2 and a def subslot one
 * position later, so the machine call raised for IR instruction n happens
 * between its operand reads and its result definition. A false positive only
 * restricts allocation to call-preserved registers.
 */
static inline bool espb_jit_ir_mark_call_crossings_pred(
    const EspbJitIR *ir, const uint32_t *block_positions,
    uint16_t block_position_capacity,
    const EspbJitIRLiveInterval *intervals, uint16_t interval_capacity,
    uint8_t *crosses_call, uint16_t crosses_call_capacity,
    bool (*opcode_may_call)(uint8_t opcode))
{
    if (!espb_jit_ir_validate(ir) || !block_positions || !intervals ||
        !crosses_call || block_position_capacity < ir->block_count ||
        interval_capacity < ir->value_count ||
        crosses_call_capacity < ir->value_count || !opcode_may_call) return false;
    for (uint16_t v = 0; v < ir->value_count; ++v)
        if (intervals[v].first > intervals[v].last) return false;

    memset(crosses_call, 0, ir->value_count);
    for (uint16_t b = 0; b < ir->block_count; ++b) {
        const EspbJitIRBlock *block = &ir->blocks[b];
        if ((uint32_t)block->first_insn + block->insn_count > ir->insn_count)
            return false;
        for (uint16_t n = 0; n < block->insn_count; ++n) {
            const uint16_t index = (uint16_t)(block->first_insn + n);
            if (!opcode_may_call(ir->insns[index].opcode))
                continue;
            const uint32_t call_position =
                (block_positions[b] + 1u + n) * 2u;
            for (uint16_t v = 0; v < ir->value_count; ++v)
                if (intervals[v].first < call_position &&
                    intervals[v].last > call_position)
                    crosses_call[v] = 1u;
        }
    }
    return true;
}

/*
 * Mark SSA values whose live ranges strictly cross a helper/direct call.
 * The instruction position formula matches build_rpo_live_intervals().
 */
static inline bool espb_jit_ir_mark_call_crossings(
    const EspbJitIR *ir, const uint32_t *block_positions,
    uint16_t block_position_capacity,
    const EspbJitIRLiveInterval *intervals, uint16_t interval_capacity,
    uint8_t *crosses_call, uint16_t crosses_call_capacity)
{
    return espb_jit_ir_mark_call_crossings_pred(
        ir, block_positions, block_position_capacity,
        intervals, interval_capacity, crosses_call, crosses_call_capacity,
        espb_jit_ir_opcode_may_call);
}

/*
 * Reachability over a strided backend record containing an embedded decoded
 * instruction. This lets backends retain ISA-specific analysis fields beside
 * the shared record without copying branch metadata into parallel arrays.
 */
static inline bool espb_jit_ir_build_reachable_strided(
    const void *records, size_t record_stride, size_t decoded_offset,
    uint16_t instruction_count, uint8_t *reachable, uint16_t *queue)
{
    if (!records || !reachable || !queue || instruction_count == 0 ||
        record_stride < sizeof(EspbJitIRDecodedInsn) ||
        decoded_offset > record_stride - sizeof(EspbJitIRDecodedInsn))
        return false;
    memset(reachable, 0, ((size_t)instruction_count + 7u) / 8u);
    uint16_t head = 0, tail = 0;
    reachable[0] = 1u;
    queue[tail++] = 0;
    while (head < tail) {
        const uint16_t index = queue[head++];
        const EspbJitIRDecodedInsn *insn =
            (const EspbJitIRDecodedInsn *)((const uint8_t *)records +
                (size_t)index * record_stride + decoded_offset);
        const uint8_t kind = insn->branch_kind;
        const int16_t target = insn->target_index;
        if (kind > ESPB_JIT_IR_BRANCH_KIND_TABLE ||
            ((kind == 1u || kind == 2u) && target >= 0 &&
             (uint16_t)target >= instruction_count)) return false;
        if (kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
            if (insn->branch_target_count > ESPB_JIT_IR_MAX_BRANCH_TARGETS)
                return false;
            for (uint8_t k = 0; k < insn->branch_target_count; ++k) {
                const int16_t case_target = insn->branch_targets[k];
                if (case_target < 0 ||
                    (uint16_t)case_target >= instruction_count)
                    return false;
            }
            if (target < 0 || (uint16_t)target >= instruction_count)
                return false;
        }
        if ((kind == 1u || kind == 2u) && target >= 0) {
            const uint16_t dst = (uint16_t)target;
            const uint8_t bit = (uint8_t)(1u << (dst & 7u));
            if (!(reachable[dst >> 3] & bit)) {
                reachable[dst >> 3] |= bit;
                if (tail >= instruction_count) return false;
                queue[tail++] = dst;
            }
        }
        if (kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
            const uint16_t dst = (uint16_t)target;
            const uint8_t bit = (uint8_t)(1u << (dst & 7u));
            if (!(reachable[dst >> 3] & bit)) {
                reachable[dst >> 3] |= bit;
                if (tail >= instruction_count) return false;
                queue[tail++] = dst;
            }
            for (uint8_t k = 0; k < insn->branch_target_count; ++k) {
                const uint16_t cdst = (uint16_t)insn->branch_targets[k];
                const uint8_t cbit = (uint8_t)(1u << (cdst & 7u));
                if (!(reachable[cdst >> 3] & cbit)) {
                    reachable[cdst >> 3] |= cbit;
                    if (tail >= instruction_count) return false;
                    queue[tail++] = cdst;
                }
            }
        }
        if ((kind == 0u || kind == 2u) &&
            (uint16_t)(index + 1u) < instruction_count) {
            const uint16_t dst = (uint16_t)(index + 1u);
            const uint8_t bit = (uint8_t)(1u << (dst & 7u));
            if (!(reachable[dst >> 3] & bit)) {
                reachable[dst >> 3] |= bit;
                if (tail >= instruction_count) return false;
                queue[tail++] = dst;
            }
        }
    }
    return true;
}

/*
 * Build IR basic blocks from architecture-decoder branch metadata. The
 * instruction stream and its operand/result records remain in decoder order;
 * unreachable instructions are excluded and insn_to_block marks them NO_BLOCK.
 * All work arrays are caller-owned and sized for instruction_count.
 */
static inline bool espb_jit_ir_build_blocks_strided(
    const void *records, size_t record_stride, size_t decoded_offset,
    uint16_t instruction_count, uint8_t *reachable, uint16_t *queue,
    uint8_t *leaders, uint16_t *insn_to_block, EspbJitIRBlock *blocks,
    uint16_t block_capacity, uint16_t *out_block_count)
{
    if (out_block_count) *out_block_count = 0;
    if (!records || !reachable || !queue || !leaders ||
        record_stride < sizeof(EspbJitIRDecodedInsn) ||
        decoded_offset > record_stride - sizeof(EspbJitIRDecodedInsn) ||
        (instruction_count > 1u &&
         (size_t)(instruction_count - 1u) >
             (SIZE_MAX - decoded_offset - sizeof(EspbJitIRDecodedInsn)) / record_stride) ||
        !insn_to_block || !blocks || !out_block_count ||
        instruction_count == 0 || instruction_count == UINT16_MAX ||
        block_capacity == 0) return false;

#define ESPB_JIT_IR_DECODED_AT(index) \
    (*(const EspbJitIRDecodedInsn *)((const uint8_t *)records + \
        (size_t)(index) * record_stride + decoded_offset))
    const size_t bytes = ((size_t)instruction_count + 7u) / 8u;
    memset(reachable, 0, bytes);
    memset(leaders, 0, bytes);
    reachable[0] = 1u;
    uint16_t head = 0, tail = 0;
    queue[tail++] = 0;
    for (uint16_t i = 0; i < instruction_count; ++i) {
        const uint8_t kind = ESPB_JIT_IR_DECODED_AT(i).branch_kind;
        const int16_t target = ESPB_JIT_IR_DECODED_AT(i).target_index;
        /* target_index is meaningful only for explicit branches. */
        if (kind > ESPB_JIT_IR_BRANCH_KIND_TABLE ||
            ((kind == 1u || kind == 2u) && target >= 0 &&
             (uint16_t)target >= instruction_count))
            return false;
        if (kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
            if (target < 0 || (uint16_t)target >= instruction_count ||
                ESPB_JIT_IR_DECODED_AT(i).branch_target_count >
                    ESPB_JIT_IR_MAX_BRANCH_TARGETS)
                return false;
            for (uint8_t k = 0;
                 k < ESPB_JIT_IR_DECODED_AT(i).branch_target_count; ++k) {
                const int16_t case_target =
                    ESPB_JIT_IR_DECODED_AT(i).branch_targets[k];
                if (case_target < 0 ||
                    (uint16_t)case_target >= instruction_count)
                    return false;
            }
        }
    }

    while (head < tail) {
        const uint16_t i = queue[head++];
        const uint8_t kind = ESPB_JIT_IR_DECODED_AT(i).branch_kind;
        if ((kind == 1u || kind == 2u) && ESPB_JIT_IR_DECODED_AT(i).target_index >= 0) {
            const uint16_t dst = (uint16_t)ESPB_JIT_IR_DECODED_AT(i).target_index;
            const uint8_t bit = (uint8_t)(1u << (dst & 7u));
            if (!(reachable[dst >> 3] & bit)) {
                reachable[dst >> 3] |= bit;
                if (tail >= instruction_count) return false;
                queue[tail++] = dst;
            }
        }
        if (kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
            const uint16_t dst =
                (uint16_t)ESPB_JIT_IR_DECODED_AT(i).target_index;
            const uint8_t bit = (uint8_t)(1u << (dst & 7u));
            if (!(reachable[dst >> 3] & bit)) {
                reachable[dst >> 3] |= bit;
                if (tail >= instruction_count) return false;
                queue[tail++] = dst;
            }
            for (uint8_t k = 0;
                 k < ESPB_JIT_IR_DECODED_AT(i).branch_target_count; ++k) {
                const uint16_t cdst =
                    (uint16_t)ESPB_JIT_IR_DECODED_AT(i).branch_targets[k];
                const uint8_t cbit = (uint8_t)(1u << (cdst & 7u));
                if (!(reachable[cdst >> 3] & cbit)) {
                    reachable[cdst >> 3] |= cbit;
                    if (tail >= instruction_count) return false;
                    queue[tail++] = cdst;
                }
            }
        }
        if ((kind == 0u || kind == 2u) &&
            (uint16_t)(i + 1u) < instruction_count) {
            const uint16_t dst = (uint16_t)(i + 1u);
            const uint8_t bit = (uint8_t)(1u << (dst & 7u));
            if (!(reachable[dst >> 3] & bit)) {
                reachable[dst >> 3] |= bit;
                if (tail >= instruction_count) return false;
                queue[tail++] = dst;
            }
        }
    }

    leaders[0] = 1u;
    for (uint16_t i = 0; i < instruction_count; ++i) {
        if (!(reachable[i >> 3] & (uint8_t)(1u << (i & 7u)))) continue;
        const uint8_t kind = ESPB_JIT_IR_DECODED_AT(i).branch_kind;
        if ((kind == 1u || kind == 2u) && ESPB_JIT_IR_DECODED_AT(i).target_index >= 0) {
            const uint16_t dst = (uint16_t)ESPB_JIT_IR_DECODED_AT(i).target_index;
            leaders[dst >> 3] |= (uint8_t)(1u << (dst & 7u));
        }
        if (kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
            const uint16_t dst =
                (uint16_t)ESPB_JIT_IR_DECODED_AT(i).target_index;
            leaders[dst >> 3] |= (uint8_t)(1u << (dst & 7u));
            for (uint8_t k = 0;
                 k < ESPB_JIT_IR_DECODED_AT(i).branch_target_count; ++k) {
                const uint16_t cdst =
                    (uint16_t)ESPB_JIT_IR_DECODED_AT(i).branch_targets[k];
                leaders[cdst >> 3] |= (uint8_t)(1u << (cdst & 7u));
            }
        }
        if ((kind == 1u || kind == 2u || kind == 3u) &&
            (uint16_t)(i + 1u) < instruction_count &&
            (reachable[(i + 1u) >> 3] &
             (uint8_t)(1u << ((i + 1u) & 7u))) != 0u) {
            const uint16_t dst = (uint16_t)(i + 1u);
            leaders[dst >> 3] |= (uint8_t)(1u << (dst & 7u));
        }
    }

    for (uint16_t i = 0; i < instruction_count; ++i)
        insn_to_block[i] = ESPB_JIT_IR_NO_BLOCK;
    uint16_t count = 0;
    for (uint16_t i = 0; i < instruction_count; ++i) {
        if (!(reachable[i >> 3] & (uint8_t)(1u << (i & 7u))) ||
            !(leaders[i >> 3] & (uint8_t)(1u << (i & 7u)))) continue;
        if (count >= block_capacity) return false;
        const uint16_t b = count++;
        EspbJitIRBlock *block = &blocks[b];
        block->first_insn = i;
        block->insn_count = 0;
        block->first_phi = 0;
        block->phi_count = 0;
        block->succ0 = ESPB_JIT_IR_NO_BLOCK;
        block->succ1 = ESPB_JIT_IR_NO_BLOCK;
        block->extra_succ_count = 0;
        for (uint8_t k = 0; k < ESPB_JIT_IR_MAX_EXTRA_SUCC; ++k)
            block->extra_succ[k] = ESPB_JIT_IR_NO_BLOCK;
        uint16_t cursor = i;
        while (cursor < instruction_count &&
               (reachable[cursor >> 3] &
                (uint8_t)(1u << (cursor & 7u))) != 0u &&
               (cursor == i ||
                (leaders[cursor >> 3] &
                 (uint8_t)(1u << (cursor & 7u))) == 0u)) {
            insn_to_block[cursor] = b;
            ++block->insn_count;
            if (ESPB_JIT_IR_DECODED_AT(cursor).branch_kind != 0u ||
                (uint16_t)(cursor + 1u) >= instruction_count) break;
            ++cursor;
        }
    }

    for (uint16_t b = 0; b < count; ++b) {
        const uint16_t last = (uint16_t)(blocks[b].first_insn +
                                         blocks[b].insn_count - 1u);
        const uint8_t kind = ESPB_JIT_IR_DECODED_AT(last).branch_kind;
        uint16_t target = ESPB_JIT_IR_NO_BLOCK;
        uint16_t fallthrough = ESPB_JIT_IR_NO_BLOCK;
        if ((kind == 1u || kind == 2u) && ESPB_JIT_IR_DECODED_AT(last).target_index >= 0) {
            target = insn_to_block[(uint16_t)ESPB_JIT_IR_DECODED_AT(last).target_index];
            if (target == ESPB_JIT_IR_NO_BLOCK) return false;
        }
        if ((kind == 0u || kind == 2u) &&
            (uint16_t)(last + 1u) < instruction_count &&
            (reachable[(last + 1u) >> 3] &
             (uint8_t)(1u << ((last + 1u) & 7u))) != 0u) {
            fallthrough = insn_to_block[(uint16_t)(last + 1u)];
            if (fallthrough == ESPB_JIT_IR_NO_BLOCK) return false;
        }
        if (kind == 0u) blocks[b].succ0 = fallthrough;
        else if (kind == 1u) blocks[b].succ0 = target;
        else if (kind == 2u) {
            blocks[b].succ0 = target;
            if (fallthrough != target) blocks[b].succ1 = fallthrough;
        } else if (kind == ESPB_JIT_IR_BRANCH_KIND_TABLE) {
            const EspbJitIRDecodedInsn *table =
                &ESPB_JIT_IR_DECODED_AT(last);
            if (table->target_index < 0) return false;
            blocks[b].succ0 =
                insn_to_block[(uint16_t)table->target_index];
            if (blocks[b].succ0 == ESPB_JIT_IR_NO_BLOCK) return false;
            if (table->branch_target_count > ESPB_JIT_IR_MAX_EXTRA_SUCC)
                return false;
            blocks[b].extra_succ_count = table->branch_target_count;
            for (uint8_t k = 0; k < table->branch_target_count; ++k) {
                blocks[b].extra_succ[k] =
                    insn_to_block[(uint16_t)table->branch_targets[k]];
                if (blocks[b].extra_succ[k] == ESPB_JIT_IR_NO_BLOCK)
                    return false;
            }
        }
    }
    *out_block_count = count;
#undef ESPB_JIT_IR_DECODED_AT
    return count != 0u;
}

static inline bool espb_jit_ir_build_blocks(
    const EspbJitIRDecodedInsn *decoded,
    uint16_t instruction_count, uint8_t *reachable, uint16_t *queue,
    uint8_t *leaders, uint16_t *insn_to_block, EspbJitIRBlock *blocks,
    uint16_t block_capacity, uint16_t *out_block_count)
{
    return espb_jit_ir_build_blocks_strided(
        decoded, sizeof(*decoded), 0u, instruction_count, reachable, queue,
        leaders, insn_to_block, blocks, block_capacity, out_block_count);
}

/*
 * Compute dominators, immediate dominators, and dominance frontiers directly
 * from a backend-neutral CFG. Unlike validate_dominance(), this entry point
 * runs before SSA values exist and is therefore suitable for the real decoder
 * -> CFG -> PHI placement -> SSA construction pipeline.
 *
 * dom_scratch holds two block_count x ceil(block_count/64) planes; on success
 * the first plane contains the dominator matrix. reachable is a bitset.
 */
static inline bool espb_jit_ir_compute_cfg_dominance(
    const EspbJitIRBlock *blocks, uint16_t block_count,
    uint64_t *dom_scratch, uint8_t *reachable, uint16_t *queue,
    uint16_t *idom, uint64_t *frontier)
{
    if (!blocks || !dom_scratch || !reachable || !queue || !idom ||
        !frontier || block_count == 0) return false;

    const size_t words = ((size_t)block_count + 63u) / 64u;
    const size_t plane = (size_t)block_count * words;
    uint64_t *dom = dom_scratch;
    uint64_t *next = dom_scratch + plane;
    const size_t bit_bytes = ((size_t)block_count + 7u) / 8u;
    memset(reachable, 0, bit_bytes);

    /* Validate edges and prove every block is reachable from entry. */
    uint16_t head = 0, tail = 0;
    for (uint16_t b = 0; b < block_count; ++b) {
        const uint16_t succ[2] = {blocks[b].succ0, blocks[b].succ1};
        if (succ[0] != ESPB_JIT_IR_NO_BLOCK && succ[0] >= block_count)
            return false;
        if (succ[1] != ESPB_JIT_IR_NO_BLOCK && succ[1] >= block_count)
            return false;
        if (succ[0] != ESPB_JIT_IR_NO_BLOCK && succ[0] == succ[1])
            return false;
        if (blocks[b].extra_succ_count > ESPB_JIT_IR_MAX_EXTRA_SUCC)
            return false;
        for (uint8_t k = 0; k < blocks[b].extra_succ_count; ++k) {
            if (blocks[b].extra_succ[k] == ESPB_JIT_IR_NO_BLOCK ||
                blocks[b].extra_succ[k] >= block_count)
                return false;
            if (blocks[b].extra_succ[k] == succ[0] ||
                blocks[b].extra_succ[k] == succ[1])
                return false;
        }
    }
    reachable[0] = 1u;
    queue[tail++] = 0;
    while (head < tail) {
        const uint16_t b = queue[head++];
        const uint16_t succ[2] = {blocks[b].succ0, blocks[b].succ1};
        for (uint8_t e = 0; e < 2u; ++e) {
            const uint16_t dst = succ[e];
            if (dst == ESPB_JIT_IR_NO_BLOCK) continue;
            const uint8_t bit = (uint8_t)(1u << (dst & 7u));
            if (!(reachable[dst >> 3] & bit)) {
                reachable[dst >> 3] |= bit;
                if (tail >= block_count) return false;
                queue[tail++] = dst;
            }
        }
        for (uint8_t k = 0; k < blocks[b].extra_succ_count; ++k) {
            const uint16_t dst = blocks[b].extra_succ[k];
            const uint8_t bit = (uint8_t)(1u << (dst & 7u));
            if (!(reachable[dst >> 3] & bit)) {
                reachable[dst >> 3] |= bit;
                if (tail >= block_count) return false;
                queue[tail++] = dst;
            }
        }
    }
    for (uint16_t b = 0; b < block_count; ++b)
        if (!(reachable[b >> 3] & (uint8_t)(1u << (b & 7u))))
            return false;

    /* Entry must be the unique CFG root. */
    for (uint16_t b = 0; b < block_count; ++b) {
        if (b == 0u) continue;
        if (blocks[b].succ0 == 0u || blocks[b].succ1 == 0u)
            return false;
        for (uint8_t k = 0; k < blocks[b].extra_succ_count; ++k)
            if (blocks[b].extra_succ[k] == 0u)
                return false;
    }

    memset(dom, 0, plane * sizeof(uint64_t));
    memset(next, 0, plane * sizeof(uint64_t));
    dom[0] = UINT64_C(1);
    for (uint16_t b = 1; b < block_count; ++b) {
        uint64_t *row = dom + (size_t)b * words;
        for (size_t w = 0; w < words; ++w) row[w] = UINT64_MAX;
        if ((block_count & 63u) != 0u)
            row[words - 1u] &= (UINT64_C(1) << (block_count & 63u)) - 1u;
    }

    bool changed = true;
    uint32_t iterations = 0;
    const uint32_t limit = (uint32_t)block_count * 9u;
    while (changed && iterations++ < limit) {
        changed = false;
        next[0] = UINT64_C(1);
        for (uint16_t b = 1; b < block_count; ++b) {
            uint64_t *row = next + (size_t)b * words;
            bool has_pred = false;
            for (size_t w = 0; w < words; ++w) row[w] = UINT64_MAX;
            for (uint16_t p = 0; p < block_count; ++p) {
                if (blocks[p].succ0 != b && blocks[p].succ1 != b &&
                    !espb_jit_ir_block_lists_extra(&blocks[p], b))
                    continue;
                const uint64_t *pred_row = dom + (size_t)p * words;
                for (size_t w = 0; w < words; ++w) row[w] &= pred_row[w];
                has_pred = true;
            }
            if (!has_pred) return false;
            row[b >> 6] |= UINT64_C(1) << (b & 63u);
            const uint64_t *old = dom + (size_t)b * words;
            for (size_t w = 0; w < words; ++w)
                if (row[w] != old[w]) changed = true;
        }
        uint64_t *swap = dom;
        dom = next;
        next = swap;
    }
    if (changed) return false;
    if (dom != dom_scratch)
        memcpy(dom_scratch, dom, plane * sizeof(uint64_t));
    dom = dom_scratch;

    idom[0] = ESPB_JIT_IR_NO_BLOCK;
    for (uint16_t b = 1; b < block_count; ++b) {
        const uint64_t *b_dom = dom + (size_t)b * words;
        uint16_t candidate = ESPB_JIT_IR_NO_BLOCK;
        for (uint16_t d = 0; d < block_count; ++d) {
            if (d == b || !(b_dom[d >> 6] &
                            (UINT64_C(1) << (d & 63u)))) continue;
            bool deepest = true;
            const uint64_t *d_dom = dom + (size_t)d * words;
            for (uint16_t other = 0; other < block_count; ++other) {
                if (other == b || other == d ||
                    !(b_dom[other >> 6] &
                      (UINT64_C(1) << (other & 63u)))) continue;
                if (!(d_dom[other >> 6] &
                      (UINT64_C(1) << (other & 63u)))) {
                    deepest = false;
                    break;
                }
            }
            if (deepest) {
                if (candidate != ESPB_JIT_IR_NO_BLOCK) return false;
                candidate = d;
            }
        }
        if (candidate == ESPB_JIT_IR_NO_BLOCK) return false;
        idom[b] = candidate;
    }

    memset(frontier, 0, plane * sizeof(uint64_t));
    for (uint16_t b = 0; b < block_count; ++b) {
        uint16_t pred_count = 0;
        for (uint16_t p = 0; p < block_count; ++p)
            if (espb_jit_ir_block_has_succ(&blocks[p], b)) ++pred_count;
        if (pred_count < 2u) continue;
        for (uint16_t p = 0; p < block_count; ++p) {
            if (!espb_jit_ir_block_has_succ(&blocks[p], b)) continue;
            uint16_t runner = p, steps = 0;
            while (runner != idom[b]) {
                if (runner >= block_count || ++steps > block_count)
                    return false;
                frontier[(size_t)runner * words + (b >> 6)] |=
                    UINT64_C(1) << (b & 63u);
                runner = idom[runner];
                if (runner == ESPB_JIT_IR_NO_BLOCK) return false;
            }
        }
    }
    return true;
}

/*
 * Compact immediate-dominator construction using reverse-postorder and the
 * Cooper-Harvey-Kennedy intersect algorithm. Working storage is O(block_count).
 */
static inline bool espb_jit_ir_compute_cfg_idom_compact(
    const EspbJitIRBlock *blocks, uint16_t count, uint8_t *visited,
    uint16_t *stack, uint8_t *stack_edge, uint16_t *postorder,
    uint16_t *rpo_index, uint16_t *idom)
{
    if (!blocks || !visited || !stack || !stack_edge || !postorder ||
        !rpo_index || !idom || count == 0u) return false;
    memset(visited, 0, count);
    for (uint16_t b = 0; b < count; ++b) {
        idom[b] = ESPB_JIT_IR_NO_BLOCK;
        uint16_t succ[ESPB_JIT_IR_MAX_EXTRA_SUCC + 2u];
        const uint8_t succ_count =
            espb_jit_ir_block_succ_list(&blocks[b], succ);
        for (uint8_t e = 0; e < succ_count; ++e) {
            if (succ[e] >= count) return false;
            if (b != 0u && succ[e] == 0u) return false;
        }
        /* Duplicate edges are legal for multi-way terminators (fallthrough
           switch cases); dominance treats predecessors as a set. */
    }
    uint16_t depth = 1u, post_count = 0u;
    stack[0] = 0u;
    stack_edge[0] = 0u;
    visited[0] = 1u;
    while (depth != 0u) {
        const uint16_t node = stack[depth - 1u];
        const uint8_t edge = stack_edge[depth - 1u];
        uint16_t succ[ESPB_JIT_IR_MAX_EXTRA_SUCC + 2u];
        const uint8_t succ_count =
            espb_jit_ir_block_succ_list(&blocks[node], succ);
        if (edge < succ_count) {
            stack_edge[depth - 1u] = (uint8_t)(edge + 1u);
            const uint16_t next = succ[edge];
            if (!visited[next]) {
                if (depth >= count) return false;
                visited[next] = 1u;
                stack[depth] = next;
                stack_edge[depth] = 0u;
                ++depth;
            }
        } else {
            if (post_count >= count) return false;
            postorder[post_count++] = node;
            --depth;
        }
    }
    if (post_count != count) return false;
    for (uint16_t i = 0; i < count; ++i)
        rpo_index[postorder[count - 1u - i]] = i;
    idom[0] = 0u;
    bool changed = true;
    uint32_t iterations = 0u;
    const uint32_t limit = (uint32_t)count * count + 1u;
    while (changed && iterations++ < limit) {
        changed = false;
        for (uint16_t ri = 1u; ri < count; ++ri) {
            const uint16_t block = postorder[count - 1u - ri];
            uint16_t next_idom = ESPB_JIT_IR_NO_BLOCK;
            for (uint16_t pred = 0; pred < count; ++pred) {
                if (idom[pred] == ESPB_JIT_IR_NO_BLOCK ||
                    !espb_jit_ir_block_has_succ(&blocks[pred], block))
                    continue;
                if (next_idom == ESPB_JIT_IR_NO_BLOCK) {
                    next_idom = pred;
                    continue;
                }
                uint16_t a = pred, b = next_idom, steps = 0u;
                while (a != b) {
                    while (rpo_index[a] > rpo_index[b]) {
                        a = idom[a];
                        if (a == ESPB_JIT_IR_NO_BLOCK || ++steps > count) return false;
                    }
                    while (rpo_index[b] > rpo_index[a]) {
                        b = idom[b];
                        if (b == ESPB_JIT_IR_NO_BLOCK || ++steps > count) return false;
                    }
                }
                next_idom = a;
            }
            if (next_idom == ESPB_JIT_IR_NO_BLOCK) return false;
            if (idom[block] != next_idom) {
                idom[block] = next_idom;
                changed = true;
            }
        }
    }
    if (changed) return false;
    idom[0] = ESPB_JIT_IR_NO_BLOCK;
    return true;
}

/* Compact idom with legacy bitset frontier output for the existing PHI placer. */
static inline bool espb_jit_ir_compute_cfg_dominance_compact(
    const EspbJitIRBlock *blocks, uint16_t count, uint8_t *visited,
    uint16_t *stack, uint8_t *stack_edge, uint16_t *postorder,
    uint16_t *rpo_index, uint16_t *idom, uint64_t *frontier)
{
    if (!frontier || !espb_jit_ir_compute_cfg_idom_compact(
            blocks, count, visited, stack, stack_edge, postorder,
            rpo_index, idom)) return false;
    size_t words = ((size_t)count + 63u) / 64u;
    memset(frontier, 0, (size_t)count * words * sizeof(uint64_t));
    for (uint16_t join = 0; join < count; ++join) {
        uint16_t preds = 0u;
        for (uint16_t p = 0; p < count; ++p)
            if (espb_jit_ir_block_has_succ(&blocks[p], join)) ++preds;
        if (preds < 2u) continue;
        for (uint16_t p = 0; p < count; ++p) {
            if (!espb_jit_ir_block_has_succ(&blocks[p], join)) continue;
            uint16_t runner = p, steps = 0u;
            while (runner != idom[join]) {
                if (runner >= count || ++steps > count) return false;
                frontier[(size_t)runner * words + (join >> 6)] |=
                    UINT64_C(1) << (join & 63u);
                runner = idom[runner];
                if (runner == ESPB_JIT_IR_NO_BLOCK) return false;
            }
        }
    }
    return true;
}

/*
 * Build a sparse CSR dominance frontier from compact idoms. Capacity is
 * explicit: offsets[count+1], marks[count], cursor[count], and up to
 * edge_capacity uint16_t frontier block IDs. Overflow rejects SSA admission.
 */
static inline bool espb_jit_ir_compute_cfg_dominance_sparse(
    const EspbJitIRBlock *blocks, uint16_t count,
    uint8_t *visited, uint16_t *stack, uint8_t *stack_edge,
    uint16_t *postorder, uint16_t *rpo_index, uint16_t *idom,
    uint32_t *offsets, uint32_t offset_capacity,
    uint16_t *frontier_blocks, uint32_t edge_capacity,
    uint16_t *marks, uint16_t mark_capacity,
    uint32_t *cursor, uint32_t cursor_capacity,
    uint32_t *out_edge_count)
{
    if (out_edge_count) *out_edge_count = 0u;
    if (!out_edge_count || !offsets || !frontier_blocks || !marks || !cursor ||
        offset_capacity < (uint32_t)count + 1u ||
        mark_capacity < count || cursor_capacity < count ||
        !espb_jit_ir_compute_cfg_idom_compact(
            blocks, count, visited, stack, stack_edge, postorder,
            rpo_index, idom)) return false;
    memset(offsets, 0, ((size_t)count + 1u) * sizeof(uint32_t));
    memset(marks, 0, (size_t)count * sizeof(uint16_t));

    /* Count unique frontier members per source row. */
    for (uint16_t join = 0; join < count; ++join) {
        uint16_t pred_count = 0u;
        for (uint16_t pred = 0; pred < count; ++pred)
            if (espb_jit_ir_block_has_succ(&blocks[pred], join))
                ++pred_count;
        if (pred_count < 2u) continue;
        const uint16_t epoch = (uint16_t)(join + 1u);
        for (uint16_t pred = 0; pred < count; ++pred) {
            if (!espb_jit_ir_block_has_succ(&blocks[pred], join)) continue;
            uint16_t runner = pred, steps = 0u;
            while (runner != idom[join]) {
                if (runner >= count || ++steps > count) return false;
                if (marks[runner] != epoch) {
                    marks[runner] = epoch;
                    if (offsets[runner + 1u] == UINT32_MAX) return false;
                    ++offsets[runner + 1u];
                }
                runner = idom[runner];
                if (runner == ESPB_JIT_IR_NO_BLOCK) return false;
            }
        }
    }

    uint32_t total = 0u;
    for (uint16_t b = 0; b < count; ++b) {
        const uint32_t row_count = offsets[b + 1u];
        offsets[b] = total;
        if (row_count > UINT32_MAX - total) return false;
        total += row_count;
        if (total > edge_capacity) return false;
        cursor[b] = offsets[b];
    }
    offsets[count] = total;
    memset(marks, 0, (size_t)count * sizeof(uint16_t));

    /* Fill CSR rows; epoch marks remove duplicate runner contributions. */
    for (uint16_t join = 0; join < count; ++join) {
        uint16_t pred_count = 0u;
        for (uint16_t pred = 0; pred < count; ++pred)
            if (espb_jit_ir_block_has_succ(&blocks[pred], join))
                ++pred_count;
        if (pred_count < 2u) continue;
        const uint16_t epoch = (uint16_t)(join + 1u);
        for (uint16_t pred = 0; pred < count; ++pred) {
            if (!espb_jit_ir_block_has_succ(&blocks[pred], join)) continue;
            uint16_t runner = pred, steps = 0u;
            while (runner != idom[join]) {
                if (runner >= count || ++steps > count) return false;
                if (marks[runner] != epoch) {
                    marks[runner] = epoch;
                    if (cursor[runner] >= offsets[runner + 1u]) return false;
                    frontier_blocks[cursor[runner]++] = join;
                }
                runner = idom[runner];
                if (runner == ESPB_JIT_IR_NO_BLOCK) return false;
            }
        }
    }
    for (uint16_t b = 0; b < count; ++b)
        if (cursor[b] != offsets[b + 1u]) return false;
    *out_edge_count = total;
    return true;
}

/* Iterated dominance-frontier PHI placement over sparse CSR rows. */
static inline bool espb_jit_ir_place_phis_sparse(
    uint16_t block_count, uint8_t register_count, const EspbJitRegMask *def_mask,
    const uint32_t *frontier_offsets, const uint16_t *frontier_blocks,
    uint32_t frontier_edge_count, EspbJitRegMask *phi_mask,
    uint16_t *worklist, uint8_t *queued)
{
    if (!def_mask || !frontier_offsets || !frontier_blocks || !phi_mask ||
        !worklist || !queued || block_count == 0u || register_count == 0u ||
        register_count > ESPB_JIT_REG_MASK_REGS || frontier_offsets[0] != 0u ||
        frontier_offsets[block_count] != frontier_edge_count) return false;
    for (uint16_t b = 0; b < block_count; ++b) {
        if (espb_jit_reg_mask_exceeds(&def_mask[b], register_count) ||
            frontier_offsets[b] > frontier_offsets[b + 1u] ||
            frontier_offsets[b + 1u] > frontier_edge_count) return false;
        espb_jit_reg_mask_zero(&phi_mask[b]);
    }
    for (uint8_t reg = 0; reg < register_count; ++reg) {
        memset(queued, 0, block_count);
        uint16_t head = 0u, tail = 0u;
        for (uint16_t b = 0; b < block_count; ++b) {
            if (espb_jit_reg_mask_test(&def_mask[b], reg)) {
                if (tail >= block_count) return false;
                worklist[tail++] = b; queued[b] = 1u;
            }
        }
        while (head < tail) {
            const uint16_t source = worklist[head++];
            for (uint32_t i = frontier_offsets[source];
                 i < frontier_offsets[source + 1u]; ++i) {
                const uint16_t target = frontier_blocks[i];
                if (target >= block_count) return false;
                if (espb_jit_reg_mask_test(&phi_mask[target], reg)) continue;
                espb_jit_reg_mask_set(&phi_mask[target], reg);
                if (!espb_jit_reg_mask_test(&def_mask[target], reg) &&
                    !queued[target]) {
                    if (tail >= block_count) return false;
                    worklist[tail++] = target; queued[target] = 1u;
                }
            }
        }
    }
    return true;
}

/*
 * Compute block-level liveness before PHI placement. frontier_marks and
 * frontier_cursor are reused after dominance/frontier construction, so this
 * adds no per-function workspace allocation.
 */
static inline bool espb_jit_ir_compute_block_live_in_masks(
    const EspbJitIRBlock *blocks, uint16_t block_count,
    const EspbJitIRInsn *insns, uint16_t instruction_count,
    uint8_t register_count, const EspbJitRegMask *def_mask,
    EspbJitRegMask *use_masks, EspbJitRegMask *live_in_masks)
{
    if (!blocks || !insns || !def_mask || !use_masks || !live_in_masks ||
        block_count == 0u || register_count == 0u ||
        register_count > ESPB_JIT_REG_MASK_REGS)
        return false;
    for (uint16_t b = 0; b < block_count; ++b) {
        const uint32_t first = blocks[b].first_insn;
        const uint32_t end = first + blocks[b].insn_count;
        if (end > instruction_count ||
            espb_jit_reg_mask_exceeds(&def_mask[b], register_count))
            return false;
        EspbJitRegMask defined, use;
        espb_jit_reg_mask_zero(&defined);
        espb_jit_reg_mask_zero(&use);
        for (uint32_t i = first; i < end; ++i) {
            const EspbJitIRInsn *in = &insns[i];
            if (in->operand_count > ESPB_JIT_IR_MAX_OPERANDS) return false;
            for (uint8_t op = 0; op < in->operand_count; ++op) {
                const uint16_t reg = in->operand[op];
                if (reg >= register_count) return false;
                if (!espb_jit_reg_mask_test(&defined, reg))
                    espb_jit_reg_mask_set(&use, reg);
            }
            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                if (in->result >= register_count) return false;
                espb_jit_reg_mask_set(&defined, in->result);
            }
            if (in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) {
                if (in->result2 >= register_count) return false;
                espb_jit_reg_mask_set(&defined, in->result2);
            }
        }
        use_masks[b] = use;
        live_in_masks[b] = use;
    }

    const uint32_t iteration_limit =
        (uint32_t)block_count * (uint32_t)register_count + 1u;
    for (uint32_t iteration = 0; iteration < iteration_limit; ++iteration) {
        bool changed = false;
        for (uint16_t rev = block_count; rev > 0u; --rev) {
            const uint16_t b = (uint16_t)(rev - 1u);
            EspbJitRegMask live_out, next_in;
            espb_jit_reg_mask_zero(&live_out);
            uint16_t succ[ESPB_JIT_IR_MAX_EXTRA_SUCC + 2u];
            const uint8_t succ_count =
                espb_jit_ir_block_succ_list(&blocks[b], succ);
            for (uint8_t e = 0; e < succ_count; ++e) {
                if (succ[e] >= block_count) return false;
                espb_jit_reg_mask_or(&live_out, &live_in_masks[succ[e]]);
            }
            next_in = use_masks[b];
            espb_jit_reg_mask_and_not_or(&next_in, &live_out, &def_mask[b]);
            if (!espb_jit_reg_mask_equal(&next_in, &live_in_masks[b])) {
                live_in_masks[b] = next_in;
                changed = true;
            }
        }
        if (!changed) return true;
    }
    return false;
}

/*
 * Pruned Cytron PHI placement: only place a PHI where the original bytecode
 * register is live-in. This avoids dead PHIs requiring undefined predecessor
 * values and keeps entry initialization limited to genuinely read-before-
 * write registers.
 */
static inline bool espb_jit_ir_place_phis_pruned_sparse(
    uint16_t block_count, uint8_t register_count, const EspbJitRegMask *def_mask,
    const uint32_t *frontier_offsets, const uint16_t *frontier_blocks,
    uint32_t frontier_edge_count, const EspbJitRegMask *live_in_masks,
    EspbJitRegMask *phi_mask, uint16_t *worklist, uint8_t *queued)
{
    if (!live_in_masks || !def_mask || !frontier_offsets || !frontier_blocks ||
        !phi_mask || !worklist || !queued || block_count == 0u ||
        register_count == 0u || register_count > ESPB_JIT_REG_MASK_REGS ||
        frontier_offsets[0] != 0u ||
        frontier_offsets[block_count] != frontier_edge_count) return false;
    for (uint16_t b = 0; b < block_count; ++b) {
        if (espb_jit_reg_mask_exceeds(&def_mask[b], register_count) ||
            espb_jit_reg_mask_exceeds(&live_in_masks[b], register_count) ||
            frontier_offsets[b] > frontier_offsets[b + 1u] ||
            frontier_offsets[b + 1u] > frontier_edge_count) return false;
        espb_jit_reg_mask_zero(&phi_mask[b]);
    }
    for (uint8_t reg = 0; reg < register_count; ++reg) {
        memset(queued, 0, block_count);
        uint16_t head = 0u, tail = 0u;
        for (uint16_t b = 0; b < block_count; ++b) {
            if (espb_jit_reg_mask_test(&def_mask[b], reg)) {
                if (tail >= block_count) return false;
                worklist[tail++] = b;
                queued[b] = 1u;
            }
        }
        while (head < tail) {
            const uint16_t source = worklist[head++];
            for (uint32_t i = frontier_offsets[source];
                 i < frontier_offsets[source + 1u]; ++i) {
                const uint16_t target = frontier_blocks[i];
                if (target >= block_count) return false;
                if (!espb_jit_reg_mask_test(&live_in_masks[target], reg) ||
                    espb_jit_reg_mask_test(&phi_mask[target], reg)) continue;
                espb_jit_reg_mask_set(&phi_mask[target], reg);
                if (!espb_jit_reg_mask_test(&def_mask[target], reg) &&
                    !queued[target]) {
                    if (tail >= block_count) return false;
                    worklist[tail++] = target;
                    queued[target] = 1u;
                }
            }
        }
    }
    return true;
}

/*
 * Dominance-frontier support for Cytron-style SSA phi placement.
 * The caller first runs espb_jit_ir_validate_dominance() and supplies its
 * dominator matrix. frontier is a block_count x ceil(block_count/64) bitset.
 */
static inline size_t espb_jit_ir_frontier_scratch_words(uint16_t block_count)
{
    return (size_t)block_count * (((size_t)block_count + 63u) / 64u);
}

static inline bool espb_jit_ir_compute_idom_frontier(
    const EspbJitIR *ir, const uint64_t *dom, uint16_t *idom,
    uint64_t *frontier)
{
    if (!ir || !dom || !idom || !frontier ||
        !espb_jit_ir_validate(ir)) return false;

    const uint16_t count = ir->block_count;
    const size_t words = ((size_t)count + 63u) / 64u;
    memset(frontier, 0, (size_t)count * words * sizeof(uint64_t));
    idom[0] = ESPB_JIT_IR_NO_BLOCK;

    /* The immediate dominator is the strict dominator dominated by every
       other strict dominator. A valid CFG has exactly one such block. */
    for (uint16_t b = 1; b < count; ++b) {
        const uint64_t *b_dom = dom + (size_t)b * words;
        uint16_t candidate = ESPB_JIT_IR_NO_BLOCK;
        for (uint16_t d = 0; d < count; ++d) {
            if (d == b || !(b_dom[d >> 6] & (UINT64_C(1) << (d & 63u))))
                continue;
            bool deepest = true;
            const uint64_t *d_dom = dom + (size_t)d * words;
            for (uint16_t other = 0; other < count; ++other) {
                if (other == b || other == d ||
                    !(b_dom[other >> 6] & (UINT64_C(1) << (other & 63u))))
                    continue;
                if (!(d_dom[other >> 6] & (UINT64_C(1) << (other & 63u)))) {
                    deepest = false;
                    break;
                }
            }
            if (deepest) {
                if (candidate != ESPB_JIT_IR_NO_BLOCK) return false;
                candidate = d;
            }
        }
        if (candidate == ESPB_JIT_IR_NO_BLOCK) return false;
        idom[b] = candidate;
    }

    /* Standard runner algorithm, including loop self-frontiers. */
    for (uint16_t b = 0; b < count; ++b) {
        uint16_t predecessor_count = 0;
        for (uint16_t p = 0; p < count; ++p)
            if (espb_jit_ir_has_edge(ir, p, b)) ++predecessor_count;
        if (predecessor_count < 2u) continue;

        for (uint16_t p = 0; p < count; ++p) {
            if (!espb_jit_ir_has_edge(ir, p, b)) continue;
            uint16_t runner = p;
            uint16_t steps = 0;
            while (runner != idom[b]) {
                if (runner >= count || ++steps > count) return false;
                frontier[(size_t)runner * words + (b >> 6)] |=
                    UINT64_C(1) << (b & 63u);
                runner = idom[runner];
                if (runner == ESPB_JIT_IR_NO_BLOCK) return false;
            }
        }
    }
    return true;
}


/*
 * Iterated dominance-frontier phi placement for up to 128 bytecode registers.
 * def_mask[b] identifies registers assigned in block b. phi_mask is the
 * resulting per-block placement mask. frontier is a per-block bitset over
 * blocks. worklist and queued each hold block_count entries; all storage is
 * caller-owned.
 */
static inline bool espb_jit_ir_place_phis(
    uint16_t block_count, uint8_t register_count,
    const EspbJitRegMask *def_mask, const uint64_t *frontier,
    EspbJitRegMask *phi_mask, uint16_t *worklist, uint8_t *queued)
{
    if (!def_mask || !frontier || !phi_mask || !worklist || !queued ||
        block_count == 0 || register_count == 0 ||
        register_count > ESPB_JIT_REG_MASK_REGS)
        return false;

    const size_t words = ((size_t)block_count + 63u) / 64u;
    for (uint16_t b = 0; b < block_count; ++b) {
        if (espb_jit_reg_mask_exceeds(&def_mask[b], register_count))
            return false;
        espb_jit_reg_mask_zero(&phi_mask[b]);
    }

    for (uint8_t reg = 0; reg < register_count; ++reg) {
        memset(queued, 0, (size_t)block_count);
        uint16_t head = 0, tail = 0;

        for (uint16_t b = 0; b < block_count; ++b) {
            if (espb_jit_reg_mask_test(&def_mask[b], reg)) {
                if (tail >= block_count) return false;
                worklist[tail++] = b;
                queued[b] = 1;
            }
        }

        while (head < tail) {
            const uint16_t source = worklist[head++];
            const uint64_t *row = frontier + (size_t)source * words;
            for (uint16_t target = 0; target < block_count; ++target) {
                if (!(row[target >> 6] & (UINT64_C(1) << (target & 63u))))
                    continue;
                if (espb_jit_reg_mask_test(&phi_mask[target], reg)) continue;

                espb_jit_reg_mask_set(&phi_mask[target], reg);
                if (!espb_jit_reg_mask_test(&def_mask[target], reg) &&
                    !queued[target]) {
                    if (tail >= block_count) return false;
                    worklist[tail++] = target;
                    queued[target] = 1;
                }
            }
        }
    }
    return true;
}



/*
 * Common decoded-instruction contract shared by architecture frontends.
 * Register IDs remain bytecode-register numbers until SSA renaming; widths
 * travel beside the logical IR so lowering never has to reconstruct them from
 * lossy read/write masks. A decoded instruction may define up to two results.
 */


typedef struct {
    uint8_t operand_width[ESPB_JIT_IR_MAX_OPERANDS];
    uint8_t result_width[2];
} EspbJitIRInsnSemantics;

/* Convert architecture-decoded register operands into the common IR input.
 * This is intentionally a representation conversion only: CFG construction,
 * SSA renaming, and physical-register policy remain separate stages.
 */
static inline bool espb_jit_ir_lower_decoded_insns_strided(
    const void *records, size_t record_stride, size_t decoded_offset,
    uint16_t count,
    uint8_t register_count, EspbJitIRInsn *insns,
    EspbJitIRInsnSemantics *semantics,
    uint16_t *failure_detail)
{
    if (failure_detail) *failure_detail = 0u;
    if (!records || !insns || !semantics || count == 0 ||
        record_stride < sizeof(EspbJitIRDecodedInsn) ||
        decoded_offset > record_stride - sizeof(EspbJitIRDecodedInsn) ||
        (count > 1u && (size_t)(count - 1u) >
            (SIZE_MAX - decoded_offset - sizeof(EspbJitIRDecodedInsn)) / record_stride) ||
        register_count == 0 || register_count > ESPB_JIT_REG_MASK_REGS) {
        if (failure_detail) *failure_detail = 0x9F00u;
        return false;
    }

#define ESPB_JIT_IR_DECODED_AT(index) \
    ((const EspbJitIRDecodedInsn *)((const uint8_t *)records + \
        (size_t)(index) * record_stride + decoded_offset))
    for (uint16_t i = 0; i < count; ++i) {
        const EspbJitIRDecodedInsn *src = ESPB_JIT_IR_DECODED_AT(i);
        if (src->operand_count > ESPB_JIT_IR_MAX_OPERANDS ||
            src->result_count > 2u) {
            if (failure_detail)
                *failure_detail = (uint16_t)(0x9000u |
                    ((i & 0x1FFu) << 4) | 0x1u);
            return false;
        }

        EspbJitIRInsn *dst = &insns[i];
        dst->result = ESPB_JIT_IR_NO_VALUE;
        for (uint8_t op = 0; op < ESPB_JIT_IR_MAX_OPERANDS; ++op)
            dst->operand[op] = ESPB_JIT_IR_NO_VALUE;
        dst->operand_count = src->operand_count;
        dst->opcode = src->opcode;
        dst->flags = 0;
        dst->reserved = 0;
        dst->result2 = ESPB_JIT_IR_NO_VALUE;
        memset(&semantics[i], 0, sizeof(semantics[i]));

        for (uint8_t op = 0; op < src->operand_count; ++op) {
            if (src->operand_reg[op] >= register_count ||
                (src->operand_width[op] != 32u &&
                 src->operand_width[op] != 64u)) {
                if (failure_detail)
                    *failure_detail = (uint16_t)(0x9000u |
                        ((i & 0x1FFu) << 4) | 0x3u);
                return false;
            }
            dst->operand[op] = src->operand_reg[op];
            semantics[i].operand_width[op] = src->operand_width[op];
        }
        for (uint8_t result = 0; result < src->result_count; ++result) {
            const uint8_t reg = src->result_reg[result];
            if (reg >= register_count ||
                (src->result_width[result] != 32u &&
                 src->result_width[result] != 64u) ||
                (result != 0u && reg == src->result_reg[0])) {
                if (failure_detail)
                    *failure_detail = (uint16_t)(0x9000u |
                        ((i & 0x1FFu) << 4) | 0x4u);
                return false;
            }
            if (result == 0u) dst->result = reg;
            else {
                dst->flags = ESPB_JIT_IR_INSN_HAS_RESULT2;
                dst->result2 = reg;
            }
            semantics[i].result_width[result] = src->result_width[result];
        }
    }
    return true;
#undef ESPB_JIT_IR_DECODED_AT
}

static inline bool espb_jit_ir_lower_decoded_insns(
    const EspbJitIRDecodedInsn *decoded, uint16_t count,
    uint8_t register_count, EspbJitIRInsn *insns,
    EspbJitIRInsnSemantics *semantics)
{
    return espb_jit_ir_lower_decoded_insns_strided(
        decoded, sizeof(*decoded), 0u, count, register_count, insns, semantics,
        NULL);
}

/* Collect per-block definitions from register-number instruction records. */
static inline bool espb_jit_ir_collect_def_masks(
    const EspbJitIRBlock *blocks, uint16_t block_count,
    const EspbJitIRInsn *insns, uint16_t insn_count,
    uint8_t register_count, EspbJitRegMask *def_mask)
{
    if (!blocks || !insns || !def_mask || block_count == 0 ||
        register_count == 0 || register_count > ESPB_JIT_REG_MASK_REGS)
        return false;
    for (uint16_t b = 0; b < block_count; ++b) {
        if ((uint32_t)blocks[b].first_insn + blocks[b].insn_count > insn_count)
            return false;
        espb_jit_reg_mask_zero(&def_mask[b]);
        for (uint16_t n = 0; n < blocks[b].insn_count; ++n) {
            const EspbJitIRInsn *in = &insns[blocks[b].first_insn + n];
            if (in->flags & (uint8_t)~ESPB_JIT_IR_INSN_HAS_RESULT2) return false;
            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                if (in->result >= register_count) return false;
                espb_jit_reg_mask_set(&def_mask[b], in->result);
            }
            if (in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) {
                if (in->result2 >= register_count ||
                    in->result2 == in->result) return false;
                espb_jit_reg_mask_set(&def_mask[b], in->result2);
            }
            if (espb_jit_reg_mask_exceeds(&def_mask[b], register_count))
                return false;
        }
    }
    return true;
}

/* Materialize PHI descriptors and contiguous predecessor-input reservations
 * from the placement masks produced by espb_jit_ir_place_phis(). */
static inline bool espb_jit_ir_build_phi_layout(
    const EspbJitIRBlock *blocks, uint16_t block_count,
    uint8_t register_count, const EspbJitRegMask *phi_mask,
    EspbJitIRPhi *phis, uint16_t phi_capacity,
    EspbJitIRPhiInput *inputs, uint16_t input_capacity,
    uint16_t *out_phi_count, uint16_t *out_input_count)
{
    if (!blocks || !phi_mask || !out_phi_count || !out_input_count ||
        (phi_capacity && !phis) || (input_capacity && !inputs) ||
        block_count == 0 || register_count == 0 ||
        register_count > ESPB_JIT_REG_MASK_REGS)
        return false;
    *out_phi_count = 0;
    *out_input_count = 0;
    uint32_t phi_total = 0, input_total = 0;

    for (uint16_t b = 0; b < block_count; ++b) {
        if (espb_jit_reg_mask_exceeds(&phi_mask[b], register_count))
            return false;
        uint16_t predecessors = 0;
        for (uint16_t p = 0; p < block_count; ++p) {
            if ((blocks[p].succ0 != ESPB_JIT_IR_NO_BLOCK &&
                 blocks[p].succ0 >= block_count) ||
                (blocks[p].succ1 != ESPB_JIT_IR_NO_BLOCK &&
                 blocks[p].succ1 >= block_count)) return false;
            if (espb_jit_ir_block_has_succ(&blocks[p], b)) ++predecessors;
        }
        bool has_phi = false;
        for (uint8_t reg = 0; reg < register_count; ++reg)
            if (espb_jit_reg_mask_test(&phi_mask[b], reg)) has_phi = true;
        if (has_phi && predecessors < 2u) return false;
        for (uint8_t reg = 0; reg < register_count; ++reg) {
            if (!espb_jit_reg_mask_test(&phi_mask[b], reg)) continue;
            if (++phi_total > phi_capacity ||
                input_total + predecessors > input_capacity ||
                input_total + predecessors > UINT16_MAX) return false;
            phis[phi_total - 1u] = (EspbJitIRPhi){
                reg, (uint16_t)input_total, predecessors
            };
            for (uint16_t k = 0; k < predecessors; ++k)
                inputs[input_total + k] = (EspbJitIRPhiInput){
                    ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_VALUE
                };
            input_total += predecessors;
        }
    }
    *out_phi_count = (uint16_t)phi_total;
    *out_input_count = (uint16_t)input_total;
    return true;
}

/* Iterative SSA renaming from bytecode-register IDs to SSA value IDs.
 * Input instruction operands/results and PHI results are register numbers.
 * PHI input ranges must be reserved and sized to each block's predecessor
 * count. idom is a precomputed immediate-dominator tree rooted at block 0.
 * All workspaces are caller-owned; no recursion or dynamic allocation.
 */
#define ESPB_JIT_IR_RENAME_FAIL(code) do { if (failure_detail) *failure_detail = (code); return false; } while (0)
static inline bool espb_jit_ir_rename_registers_ex(
    EspbJitIRBlock *blocks, uint16_t block_count,
    EspbJitIRInsn *insns, const EspbJitIRInsnSemantics *semantics,
    uint16_t insn_count, bool per_definition_width,
    EspbJitIRPhi *phis, uint16_t phi_count,
    EspbJitIRPhiInput *phi_inputs, uint16_t phi_input_capacity,
    EspbJitIRValue *values, uint16_t value_capacity,
    uint8_t register_count, EspbJitRegMask argument_mask,
    const uint8_t *register_types, const uint8_t *register_widths,
    const uint16_t *idom,
    uint16_t *phi_regs, uint16_t *current,
    uint16_t *out_values, uint8_t *processed,
    uint16_t *out_value_count, EspbJitIR *out_ir,
    uint16_t *failure_detail)
{
    if (failure_detail) *failure_detail = 0u;
    if (!blocks || !insns || (per_definition_width && !semantics) ||
        !values || !idom || !register_types || !register_widths ||
        !phi_regs || !current || !out_values || !processed ||
        !out_value_count || !out_ir || block_count == 0 ||
        register_count == 0 || register_count > ESPB_JIT_REG_MASK_REGS ||
        value_capacity == 0)
        ESPB_JIT_IR_RENAME_FAIL(1u);

    if (espb_jit_reg_mask_exceeds(&argument_mask, register_count))
        ESPB_JIT_IR_RENAME_FAIL(2u);
    for (uint8_t r = 0; r < register_count; ++r)
        if (register_widths[r] != 32u && register_widths[r] != 64u)
            ESPB_JIT_IR_RENAME_FAIL(3u);

    for (uint16_t b = 0; b < block_count; ++b) {
        const EspbJitIRBlock *block = &blocks[b];
        if ((uint32_t)block->first_insn + block->insn_count > insn_count ||
            (uint32_t)block->first_phi + block->phi_count > phi_count ||
            (b == 0u ? idom[b] != ESPB_JIT_IR_NO_BLOCK :
             (idom[b] >= block_count || idom[b] == b)) ||
            (block->succ0 != ESPB_JIT_IR_NO_BLOCK && block->succ0 >= block_count) ||
            (block->succ1 != ESPB_JIT_IR_NO_BLOCK && block->succ1 >= block_count))
            ESPB_JIT_IR_RENAME_FAIL(4u);
        {
            uint16_t succ[ESPB_JIT_IR_MAX_EXTRA_SUCC + 2u];
            const uint8_t succ_count =
                espb_jit_ir_block_succ_list(block, succ);
            for (uint8_t e = 0; e < succ_count; ++e)
                if (succ[e] >= block_count) ESPB_JIT_IR_RENAME_FAIL(4u);
        }
    }

    memset(processed, 0, (size_t)block_count);
    for (uint16_t p = 0; p < phi_count; ++p) phi_regs[p] = phis[p].result;
    for (uint16_t v = 0; v < value_capacity; ++v) {
        values[v].def_block = ESPB_JIT_IR_NO_BLOCK;
        values[v].def_insn = ESPB_JIT_IR_NO_VALUE;
        values[v].type = 0;
        values[v].flags = 0;
    }

    uint16_t value_count = 0;
    for (uint8_t r = 0; r < register_count; ++r)
        current[r] = ESPB_JIT_IR_NO_VALUE;
    for (uint8_t r = 0; r < register_count; ++r) {
        if (!espb_jit_reg_mask_test(&argument_mask, r)) continue;
        if (value_count >= value_capacity) ESPB_JIT_IR_RENAME_FAIL(5u);
        values[value_count] = (EspbJitIRValue){
            0, ESPB_JIT_IR_NO_VALUE, register_types[r],
            (uint8_t)(ESPB_JIT_IR_VALUE_ARGUMENT |
                (register_widths[r] == 64u ? ESPB_JIT_IR_VALUE_WIDTH64 : 0u))
        };
        current[r] = value_count++;
    }

    uint16_t completed = 0;
    while (completed < block_count) {
        bool progress = false;
        for (uint16_t b = 0; b < block_count; ++b) {
            if (processed[b] || (b != 0u && !processed[idom[b]])) continue;
            if (b != 0u)
                memcpy(current, out_values + (size_t)idom[b] * register_count,
                       (size_t)register_count * sizeof(uint16_t));

            const EspbJitIRBlock *block = &blocks[b];
            for (uint16_t p = 0; p < block->phi_count; ++p) {
                const uint16_t pi = (uint16_t)(block->first_phi + p);
                const uint16_t reg = phi_regs[pi];
                if (reg >= register_count || value_count >= value_capacity)
                    ESPB_JIT_IR_RENAME_FAIL(6u);
                for (uint16_t q = 0; q < p; ++q)
                    if (phi_regs[block->first_phi + q] == reg) ESPB_JIT_IR_RENAME_FAIL(7u);
                const uint16_t id = value_count++;
                phis[pi].result = id;
                values[id] = (EspbJitIRValue){
                    b, ESPB_JIT_IR_NO_VALUE, register_types[reg],
                    (register_widths[reg] == 64u) ?
                        ESPB_JIT_IR_VALUE_WIDTH64 : 0u
                };
                current[reg] = id;
            }

            for (uint16_t n = 0; n < block->insn_count; ++n) {
                const uint16_t ii = (uint16_t)(block->first_insn + n);
                EspbJitIRInsn *in = &insns[ii];
                if (in->operand_count > ESPB_JIT_IR_MAX_OPERANDS ||
                    (in->flags & (uint8_t)~ESPB_JIT_IR_INSN_HAS_RESULT2))
                    ESPB_JIT_IR_RENAME_FAIL(8u);
                for (uint8_t op = 0; op < in->operand_count; ++op) {
                    const uint16_t reg = in->operand[op];
                    if (reg >= register_count) ESPB_JIT_IR_RENAME_FAIL(9u);
                    if (current[reg] == ESPB_JIT_IR_NO_VALUE) {
                        if (failure_detail)
                            *failure_detail = (uint16_t)(0x0900u | (reg & 0x3Fu));
                        return false;
                    }
                    in->operand[op] = current[reg];
                }

                const uint16_t defs[2] = {
                    in->result,
                    (in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) ?
                        in->result2 : ESPB_JIT_IR_NO_VALUE
                };
                for (uint8_t d = 0; d < 2u; ++d) {
                    const uint16_t reg = defs[d];
                    if (reg == ESPB_JIT_IR_NO_VALUE) continue;
                    if (reg >= register_count || (d == 1u && reg == defs[0]) ||
                        value_count >= value_capacity) ESPB_JIT_IR_RENAME_FAIL(10u);
                    const uint16_t id = value_count++;
                    const uint8_t value_width = per_definition_width
                        ? semantics[ii].result_width[d] : register_widths[reg];
                    if (value_width != 32u && value_width != 64u)
                        ESPB_JIT_IR_RENAME_FAIL(14u);
                    values[id] = (EspbJitIRValue){
                        b, ii, register_types[reg],
                        (value_width == 64u) ? ESPB_JIT_IR_VALUE_WIDTH64 : 0u
                    };
                    current[reg] = id;
                    if (d == 0u) in->result = id;
                    else in->result2 = id;
                }
            }

            memcpy(out_values + (size_t)b * register_count, current,
                   (size_t)register_count * sizeof(uint16_t));
            processed[b] = 1;
            ++completed;
            progress = true;
        }
        if (!progress) ESPB_JIT_IR_RENAME_FAIL(11u);
    }

    uint32_t total_inputs = 0;
    for (uint16_t b = 0; b < block_count; ++b) {
        const EspbJitIRBlock *block = &blocks[b];
        for (uint16_t p = 0; p < block->phi_count; ++p) {
            const uint16_t pi = (uint16_t)(block->first_phi + p);
            const uint16_t reg = phi_regs[pi];
            uint16_t pred_count = 0;
            for (uint16_t pred = 0; pred < block_count; ++pred)
                if (espb_jit_ir_block_has_succ(&blocks[pred], b))
                    ++pred_count;
            if (phis[pi].first_input != total_inputs ||
                phis[pi].input_count != pred_count ||
                (uint32_t)phis[pi].first_input + pred_count > phi_input_capacity)
                ESPB_JIT_IR_RENAME_FAIL(12u);
            total_inputs += pred_count;
            if (total_inputs > UINT16_MAX) ESPB_JIT_IR_RENAME_FAIL(13u);
            uint16_t slot = 0;
            for (uint16_t pred = 0; pred < block_count; ++pred) {
                if (!espb_jit_ir_block_has_succ(&blocks[pred], b)) continue;
                const uint16_t value =
                    out_values[(size_t)pred * register_count + reg];
                if (value == ESPB_JIT_IR_NO_VALUE) {
                    if (failure_detail)
                        *failure_detail = (uint16_t)(0x8000u | (reg & 0x3Fu));
                    return false;
                }
                phi_inputs[phis[pi].first_input + slot++] =
                    (EspbJitIRPhiInput){pred, value};
            }
        }
    }

    if (per_definition_width) {
        for (uint16_t p = 0; p < phi_count; ++p) {
            const EspbJitIRPhi *phi = &phis[p];
            if (phi->input_count == 0u || phi->result >= value_count)
                ESPB_JIT_IR_RENAME_FAIL(15u);
            uint8_t width_flag = 0u;
            for (uint16_t k = 0u; k < phi->input_count; ++k) {
                const uint16_t value = phi_inputs[phi->first_input + k].value;
                if (value >= value_count) ESPB_JIT_IR_RENAME_FAIL(16u);
                width_flag |= (uint8_t)(
                    values[value].flags & ESPB_JIT_IR_VALUE_WIDTH64);
            }
            values[phi->result].flags = (uint8_t)(
                (values[phi->result].flags &
                 (uint8_t)~ESPB_JIT_IR_VALUE_WIDTH64) | width_flag);
        }
    }

    *out_value_count = value_count;
    *out_ir = (EspbJitIR){
        blocks, insns, phis, phi_inputs, values, block_count, insn_count,
        phi_count, (uint16_t)total_inputs, value_count
    };
    if (!espb_jit_ir_validate(out_ir)) ESPB_JIT_IR_RENAME_FAIL(99u);
    return true;
}

static inline bool espb_jit_ir_rename_registers(
    EspbJitIRBlock *blocks, uint16_t block_count,
    EspbJitIRInsn *insns, uint16_t insn_count,
    EspbJitIRPhi *phis, uint16_t phi_count,
    EspbJitIRPhiInput *phi_inputs, uint16_t phi_input_capacity,
    EspbJitIRValue *values, uint16_t value_capacity,
    uint8_t register_count, EspbJitRegMask argument_mask,
    const uint8_t *register_types, const uint8_t *register_widths,
    const uint16_t *idom,
    uint16_t *phi_regs, uint16_t *current,
    uint16_t *out_values, uint8_t *processed,
    uint16_t *out_value_count, EspbJitIR *out_ir,
    uint16_t *failure_detail)
{
    return espb_jit_ir_rename_registers_ex(
        blocks, block_count, insns, NULL, insn_count, false,
        phis, phi_count, phi_inputs, phi_input_capacity,
        values, value_capacity, register_count, argument_mask,
        register_types, register_widths, idom, phi_regs, current,
        out_values, processed, out_value_count, out_ir, failure_detail);
}

#undef ESPB_JIT_IR_RENAME_FAIL

/*
 * Caller-owned workspace for the complete decoder-record -> CFG -> SSA path.
 * Allocate block arrays for block_capacity, instruction arrays for
 * instruction_count, out_values for block_capacity * register_count, CSR
 * offsets/cursors/marks for block_capacity, and frontier IDs up to the
 * explicit frontier_edge_capacity. Immediate dominators use O(block_capacity)
 * scratch; sparse frontier storage scales with actual frontier edges. No staging decoded array,
 * heap allocation, recursion, or VLA is used.
 */
typedef struct {
    EspbJitIRBlock *blocks;
    uint16_t block_capacity;
    uint16_t instruction_capacity;
    size_t reachable_insns_byte_capacity;
    size_t leaders_byte_capacity;
    uint16_t queue_capacity;
    uint8_t register_capacity;
    uint32_t out_value_capacity;
    uint32_t frontier_offset_capacity;
    uint32_t frontier_edge_capacity;
    uint32_t frontier_cursor_capacity;
    uint16_t frontier_mark_capacity;
    uint8_t *reachable_insns, *leaders;
    uint8_t *phi_queued, *processed;
    uint16_t *queue, *insn_to_block, *rpo_index, *idom;
    EspbJitRegMask *def_mask, *phi_mask;
    uint16_t *phi_worklist;
    uint16_t *phi_regs, *current, *out_values;
    uint32_t *frontier_offsets, *frontier_cursor;
    uint16_t *frontier_blocks, *frontier_marks;
    EspbJitRegMask *use_masks, *live_in_masks;
    EspbJitIRInsn *insns;
    EspbJitIRInsnSemantics *semantics;
    EspbJitIRPhi *phis;
    uint16_t phi_capacity;
    EspbJitIRPhiInput *phi_inputs;
    uint16_t phi_input_capacity;
    EspbJitIRValue *values;
    uint16_t value_capacity;
    uint32_t frontier_edge_count;
    uint8_t failure_stage; /* Diagnostic stage for backend fallback decisions. */
    uint16_t failure_detail; /* Detailed SSA rename rejection reason. */
} EspbJitIRBuildWorkspace;

/*
 * Validate a backend allocation before it is handed to code generation.
 * Each live value is either fully resident (one/two physical registers) or
 * fully spilled. Overlapping intervals may not share a physical register or
 * spill slot. This O(V^2) validator is intended for bounded analysis/debug
 * admission, not for the runtime execution path.
 */
static inline bool espb_jit_ir_validate_allocation(
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *physical_lo, const uint8_t *physical_hi,
    const uint16_t *spill_slots, uint8_t no_phys, uint16_t no_spill)
{
    if (value_count && (!intervals || !physical_lo || !physical_hi ||
                        !spill_slots)) return false;
    for (uint16_t v = 0; v < value_count; ++v) {
        const uint8_t lo = physical_lo[v], hi = physical_hi[v];
        const bool spilled = spill_slots[v] != no_spill;
        if ((intervals[v].width != 32u && intervals[v].width != 64u) ||
            intervals[v].first > intervals[v].last) return false;
        if (lo == no_phys) {
            if (hi != no_phys || !spilled) return false;
        } else {
            if (spilled) return false;
            if (intervals[v].width == 32u && hi != no_phys) return false;
            if (intervals[v].width == 64u &&
                (hi == no_phys || hi == lo)) return false;
        }
        if (spilled) {
            for (uint16_t p = 0; p < v; ++p)
                if (spill_slots[p] == spill_slots[v]) return false;
        }
        for (uint16_t p = 0; p < v; ++p) {
            if (physical_lo[p] == no_phys) continue;
            const bool overlaps =
                intervals[p].first <= intervals[v].last &&
                intervals[v].first <= intervals[p].last;
            if (!overlaps) continue;
            if (lo != no_phys &&
                (physical_lo[p] == lo || physical_hi[p] == lo ||
                 (hi != no_phys &&
                  (physical_lo[p] == hi || physical_hi[p] == hi))))
                return false;
        }
    }
    return true;
}

/*
 * A bytecode register has one static width in this SSA model. Reject mixed
 * width definitions/uses rather than silently assigning an invalid physical
 * register shape; callers can retain the legacy fallback for such functions.
 */
static inline bool espb_jit_ir_validate_register_widths_ex(
    const EspbJitIRInsn *insns, const EspbJitIRInsnSemantics *semantics,
    uint16_t instruction_count, uint8_t register_count,
    const uint8_t *register_widths, bool per_definition_width)
{
    if (!insns || !semantics || !register_widths || register_count == 0u ||
        register_count > ESPB_JIT_REG_MASK_REGS) return false;
    for (uint8_t r = 0; r < register_count; ++r)
        if (register_widths[r] != 32u && register_widths[r] != 64u) return false;
    for (uint16_t i = 0; i < instruction_count; ++i) {
        const EspbJitIRInsn *in = &insns[i];
        const EspbJitIRInsnSemantics *sem = &semantics[i];
        for (uint8_t op = 0; op < in->operand_count; ++op) {
            const uint16_t reg = in->operand[op];
            if (reg >= register_count) return false;
            /*
             * END observes both ABI return words, so its decoded v0 operand
             * can carry width=64 even when the bytecode value is I32. This is
             * an ABI boundary observation, not a mixed-width SSA use.
             */
            if ((in->opcode == 0x0Fu || in->opcode == 0x02u || in->opcode == 0x03u) &&
                reg == 0u && register_widths[reg] == 32u &&
                sem->operand_width[op] == 64u) continue;
            /*
             * An explicitly I32 opcode may read the low word of an I64
             * bytecode register. The interpreter's V_I32 access has the same
             * semantics; this does not narrow or redefine the SSA value.
             */
            if (register_widths[reg] == 64u &&
                sem->operand_width[op] == 32u) continue;
            if (sem->operand_width[op] != register_widths[reg]) return false;
        }
        const uint16_t results[2] = {
            in->result,
            (in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) ?
                in->result2 : ESPB_JIT_IR_NO_VALUE
        };
        for (uint8_t d = 0; d < 2u; ++d) {
            if (results[d] == ESPB_JIT_IR_NO_VALUE) continue;
            if (results[d] >= register_count) return false;
            if (per_definition_width) {
                if (sem->result_width[d] != 32u &&
                    sem->result_width[d] != 64u) return false;
            } else if (sem->result_width[d] != register_widths[results[d]]) {
                return false;
            }
        }
    }
    return true;
}

static inline bool espb_jit_ir_validate_register_widths(
    const EspbJitIRInsn *insns, const EspbJitIRInsnSemantics *semantics,
    uint16_t instruction_count, uint8_t register_count,
    const uint8_t *register_widths)
{
    return espb_jit_ir_validate_register_widths_ex(
        insns, semantics, instruction_count, register_count,
        register_widths, false);
}

/*
 * Run CFG construction, dominance/frontier, PHI placement and SSA renaming
 * directly from backend records containing an embedded decoded instruction.
 * All capacities are explicit so target backends can bound RAM before use.
 */
static inline bool espb_jit_ir_build_ssa_strided_ex(
    const void *records, size_t record_stride, size_t decoded_offset,
    uint16_t instruction_count, uint8_t register_count,
    EspbJitRegMask argument_mask, const uint8_t *register_types,
    const uint8_t *register_widths, bool per_definition_width,
    EspbJitIRBuildWorkspace *ws, uint16_t *out_block_count,
    uint16_t *out_value_count, EspbJitIR *out_ir)
{
    if (out_block_count) *out_block_count = 0;
    if (out_value_count) *out_value_count = 0;
    if (!records || !register_types || !register_widths || !ws || !out_block_count ||
        !out_value_count || !out_ir || instruction_count == 0 ||
        register_count == 0 || register_count > ESPB_JIT_REG_MASK_REGS ||
        ws->block_capacity == 0 ||
        instruction_count > ws->instruction_capacity ||
        ws->reachable_insns_byte_capacity <
            (((size_t)instruction_count + 7u) / 8u) ||
        ws->leaders_byte_capacity <
            (((size_t)instruction_count + 7u) / 8u) ||
        register_count > ws->register_capacity ||
        ws->queue_capacity < (instruction_count > ws->block_capacity ?
                             instruction_count : ws->block_capacity) ||
        !ws->blocks || !ws->reachable_insns || !ws->leaders ||
        !ws->phi_queued || !ws->processed ||
        !ws->queue || !ws->insn_to_block || !ws->rpo_index || !ws->idom ||
        !ws->def_mask || !ws->phi_mask || !ws->phi_worklist ||
        !ws->phi_regs || !ws->current || !ws->out_values ||
        !ws->frontier_offsets || !ws->frontier_cursor ||
        !ws->frontier_blocks || !ws->frontier_marks ||
        !ws->use_masks || !ws->live_in_masks || !ws->insns ||
        !ws->semantics || !ws->phis || !ws->phi_inputs || !ws->values)
        return false;

    /*
     * Validate every caller-owned workspace extent before the first write.
     * Dominators use O(B) scratch and the frontier is sparse CSR; bitset
     * capacities for instruction reachability/leaders are checked separately.
     */
    if (ws->frontier_offset_capacity < (uint32_t)ws->block_capacity + 1u ||
        ws->frontier_cursor_capacity < ws->block_capacity ||
        ws->frontier_mark_capacity < ws->block_capacity ||
        (uint64_t)ws->block_capacity * register_count >
            ws->out_value_capacity)
        return false;

    uint16_t block_count = 0;
    ws->failure_stage = 1u;
    ws->failure_detail = 0u;
    if (!espb_jit_ir_lower_decoded_insns_strided(
            records, record_stride, decoded_offset, instruction_count,
            register_count, ws->insns, ws->semantics, &ws->failure_detail))
        return false;
    ws->failure_stage = 2u;
    if (!espb_jit_ir_validate_register_widths_ex(
            ws->insns, ws->semantics, instruction_count,
            register_count, register_widths, per_definition_width)) {
        ws->failure_detail = 0x7FFFu;
        for (uint8_t r = 0; r < register_count; ++r) {
            if (register_widths[r] != 32u && register_widths[r] != 64u) {
                ws->failure_detail = (uint16_t)(0x3000u | r);
                break;
            }
        }
        for (uint16_t i = 0; i < instruction_count &&
             ws->failure_detail == 0x7FFFu; ++i) {
            const EspbJitIRInsn *in = &ws->insns[i];
            const EspbJitIRInsnSemantics *sem = &ws->semantics[i];
            for (uint8_t op = 0; op < in->operand_count; ++op) {
                const uint16_t reg = in->operand[op];
                if (reg >= register_count) {
                    ws->failure_detail = (uint16_t)(0x4000u | (i & 0xFFu));
                    break;
                }
                if (!((in->opcode == 0x0Fu || in->opcode == 0x02u ||
                       in->opcode == 0x03u) && reg == 0u &&
                      register_widths[reg] == 32u &&
                      sem->operand_width[op] == 64u) &&
                    !(register_widths[reg] == 64u &&
                      sem->operand_width[op] == 32u) &&
                    sem->operand_width[op] != register_widths[reg]) {
                    ws->failure_detail = (uint16_t)(0x1000u |
                        ((i & 0x7Fu) << 5) | ((op & 0x3u) << 3) |
                        (reg & 0x7u));
                    break;
                }
            }
            if (ws->failure_detail != 0x7FFFu) break;
            const uint16_t results[2] = {
                in->result,
                (in->flags & ESPB_JIT_IR_INSN_HAS_RESULT2) ?
                    in->result2 : ESPB_JIT_IR_NO_VALUE
            };
            for (uint8_t d = 0; d < 2u; ++d) {
                const uint16_t reg = results[d];
                if (reg != ESPB_JIT_IR_NO_VALUE &&
                    (reg >= register_count ||
                     (per_definition_width
                        ? (sem->result_width[d] != 32u &&
                           sem->result_width[d] != 64u)
                        : sem->result_width[d] != register_widths[reg]))) {
                    ws->failure_detail = (uint16_t)(0x2000u |
                        ((i & 0x7Fu) << 1) | d);
                    break;
                }
            }
        }
        return false;
    }
    ws->failure_stage = 3u;
    if (!espb_jit_ir_build_blocks_strided(
            records, record_stride, decoded_offset, instruction_count,
            ws->reachable_insns, ws->queue, ws->leaders, ws->insn_to_block,
            ws->blocks, ws->block_capacity, &block_count)) return false;
    ws->failure_stage = 4u;
    if (!espb_jit_ir_compute_cfg_dominance_sparse(
            ws->blocks, block_count, ws->processed, ws->queue,
            ws->phi_queued, ws->phi_worklist, ws->rpo_index,
            ws->idom, ws->frontier_offsets, ws->frontier_offset_capacity,
            ws->frontier_blocks, ws->frontier_edge_capacity,
            ws->frontier_marks, ws->frontier_mark_capacity,
            ws->frontier_cursor, ws->frontier_cursor_capacity, &ws->frontier_edge_count))
        return false;
    ws->failure_stage = 5u;
    if (!espb_jit_ir_collect_def_masks(
            ws->blocks, block_count, ws->insns, instruction_count,
            register_count, ws->def_mask)) return false;
    if (!espb_jit_ir_compute_block_live_in_masks(
            ws->blocks, block_count, ws->insns, instruction_count,
            register_count, ws->def_mask, ws->use_masks,
            ws->live_in_masks)) return false;
    ws->failure_stage = 6u;
    if (!espb_jit_ir_place_phis_pruned_sparse(
            block_count, register_count, ws->def_mask, ws->frontier_offsets,
            ws->frontier_blocks, ws->frontier_edge_count, ws->live_in_masks,
            ws->phi_mask, ws->phi_worklist, ws->phi_queued)) return false;

    uint16_t phi_count = 0, phi_input_count = 0;
    ws->failure_stage = 7u;
    if (!espb_jit_ir_build_phi_layout(
            ws->blocks, block_count, register_count, ws->phi_mask,
            ws->phis, ws->phi_capacity, ws->phi_inputs,
            ws->phi_input_capacity, &phi_count, &phi_input_count))
        return false;

    ws->failure_stage = 8u;
    /* PHIs are emitted in block/register order; attach their owning ranges. */
    uint16_t first_phi = 0;
    for (uint16_t b = 0; b < block_count; ++b) {
        uint16_t count = 0;
        for (uint8_t reg = 0; reg < register_count; ++reg)
            if (espb_jit_reg_mask_test(&ws->phi_mask[b], reg)) ++count;
        if ((uint32_t)first_phi + count > phi_count) return false;
        ws->blocks[b].first_phi = first_phi;
        ws->blocks[b].phi_count = count;
        first_phi = (uint16_t)(first_phi + count);
    }
    if (first_phi != phi_count) return false;

    ws->failure_stage = 9u;
    if (!espb_jit_ir_rename_registers_ex(
            ws->blocks, block_count, ws->insns, ws->semantics,
            instruction_count, per_definition_width,
            ws->phis, phi_count, ws->phi_inputs, ws->phi_input_capacity,
            ws->values, ws->value_capacity, register_count, argument_mask,
            register_types, register_widths, ws->idom, ws->phi_regs, ws->current,
            ws->out_values, ws->processed, out_value_count, out_ir,
            &ws->failure_detail))
        return false;

    ws->failure_stage = 10u;
    if (!espb_jit_ir_validate_dominance_idom(out_ir, ws->idom))
        return false;

    ws->failure_stage = 11u;
    *out_block_count = block_count;
    return true;
}

static inline bool espb_jit_ir_build_ssa_strided(
    const void *records, size_t record_stride, size_t decoded_offset,
    uint16_t instruction_count, uint8_t register_count,
    EspbJitRegMask argument_mask, const uint8_t *register_types,
    const uint8_t *register_widths, EspbJitIRBuildWorkspace *ws,
    uint16_t *out_block_count, uint16_t *out_value_count, EspbJitIR *out_ir)
{
    return espb_jit_ir_build_ssa_strided_ex(
        records, record_stride, decoded_offset, instruction_count,
        register_count, argument_mask, register_types, register_widths,
        false, ws, out_block_count, out_value_count, out_ir);
}

#endif /* ESPB_JIT_IR_H */
