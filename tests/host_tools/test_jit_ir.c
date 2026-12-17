#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "espb_jit_ir.h"
#include "espb_jit_analysis.h"
#include "arch/jit_riscv_ssa_alloc.h"
#include "arch/jit_xtensa_ssa_alloc.h"

static bool has(const uint64_t *bits, uint16_t value)
{
    return (bits[value >> 6] & (UINT64_C(1) << (value & 63u))) != 0;
}

static EspbJitRegMask mask_zero_v(void)
{
    EspbJitRegMask m;
    espb_jit_reg_mask_zero(&m);
    return m;
}

static EspbJitRegMask mask_one(unsigned reg)
{
    EspbJitRegMask m = mask_zero_v();
    espb_jit_reg_mask_set(&m, reg);
    return m;
}

static EspbJitRegMask mask_two(unsigned a, unsigned b)
{
    EspbJitRegMask m = mask_one(a);
    espb_jit_reg_mask_set(&m, b);
    return m;
}

static EspbJitRegMask mask_three(unsigned a, unsigned b, unsigned c)
{
    EspbJitRegMask m = mask_two(a, b);
    espb_jit_reg_mask_set(&m, c);
    return m;
}

static bool mask_eq_v(EspbJitRegMask a, EspbJitRegMask b)
{
    return espb_jit_reg_mask_equal(&a, &b);
}

int main(void)
{
    /* END's ABI high-word observation must not turn an I32 SSA value into I64. */
    {
        EspbJitIRInsn end_insn = {0};
        EspbJitIRInsnSemantics end_semantics = {0};
        const uint8_t i32_widths[] = {32u};
        end_insn.opcode = 0x0Fu;
        end_insn.operand[0] = 0u;
        end_insn.operand_count = 1u;
        end_insn.result = ESPB_JIT_IR_NO_VALUE;
        end_semantics.operand_width[0] = 64u;
        assert(espb_jit_ir_validate_register_widths(
            &end_insn, &end_semantics, 1u, 1u, i32_widths));
        end_insn.opcode = 0x21u;
        assert(!espb_jit_ir_validate_register_widths(
            &end_insn, &end_semantics, 1u, 1u, i32_widths));

        /* An I32 comparison reads the low word of an I64 register. */
        const uint8_t i64_widths[] = {64u};
        end_insn.opcode = 0xC0u;
        end_semantics.operand_width[0] = 32u;
        assert(espb_jit_ir_validate_register_widths(
            &end_insn, &end_semantics, 1u, 1u, i64_widths));
    }

    /* Unreachable decoded instructions remain outside the SSA CFG. */
    {
        const EspbJitIRBlock reachable_block[] = {
            {0, 2, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        EspbJitIRInsn reachable_insns[] = {
            {2u, {0u, 1u, ESPB_JIT_IR_NO_VALUE}, 2u, 0x21u, 0u, 0u,
             ESPB_JIT_IR_NO_VALUE},
            {ESPB_JIT_IR_NO_VALUE,
             {2u, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE},
             1u, 0x0Fu, 0u, 0u, ESPB_JIT_IR_NO_VALUE},
            /* This trailing END is unreachable after the preceding END. */
            {ESPB_JIT_IR_NO_VALUE,
             {0u, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE},
             1u, 0x0Fu, 0u, 0u, ESPB_JIT_IR_NO_VALUE}
        };
        const EspbJitIRValue reachable_values[] = {
            {0u, ESPB_JIT_IR_NO_VALUE, 0u, ESPB_JIT_IR_VALUE_ARGUMENT},
            {0u, ESPB_JIT_IR_NO_VALUE, 0u, ESPB_JIT_IR_VALUE_ARGUMENT},
            {0u, 0u, 0u, 0u}
        };
        const EspbJitIR reachable_ir = {
            reachable_block, reachable_insns, NULL, NULL, reachable_values,
            1u, 3u, 0u, 0u, 3u
        };
        assert(espb_jit_ir_validate(&reachable_ir));
    }

    /* Diamond: entry -> left/right -> merge, with one PHI at merge. */
    static const EspbJitIRBlock blocks[] = {
        {0, 0, 0, 0, 1, 2, 0, {0, 0, 0, 0, 0, 0}},
        {0, 1, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
        {1, 1, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
        {2, 1, 0, 1, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
    };
    static const EspbJitIRInsn insns[] = {
        {0, {ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 0, 1, 0, 0, 0},
        {1, {ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 0, 1, 0, 0, 0},
        {3, {2, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 1, 2, 0, 0, 0},
    };
    static const EspbJitIRPhi phis[] = {{2, 0, 2}};
    static const EspbJitIRPhiInput inputs[] = {{1, 0}, {2, 1}};
    static const EspbJitIRValue values[] = {
        {1, 0, 0, 0}, {2, 1, 0, 0}, {3, ESPB_JIT_IR_NO_VALUE, 0, 0}, {3, 2, 0, 0},
    };
    static const EspbJitIR ir = {
        blocks, insns, phis, inputs, values, 4, 3, 1, 2, 4
    };
    uint64_t scratch[3 * 4], live_in[4], live_out[4];
    uint64_t dom_scratch[2 * 4], frontier[4];
    uint8_t reachable[4];

    assert(espb_jit_ir_validate(&ir));
    {
        EspbJitIRInsn call_insns[3];
        memcpy(call_insns, insns, sizeof(call_insns));
        call_insns[0].opcode = 0x0Au; /* CALL */
        call_insns[1].opcode = 0x21u; /* inline arithmetic */
        call_insns[2].opcode = 0x40u; /* inline immediate arithmetic */
        EspbJitIR call_ir = ir;
        call_ir.insns = call_insns;
        /* Subslot positions: the call raised for block 1's first instruction
           sits at (positions[1] + 1 + 0) * 2 = 6, between its operand reads
           and its result definition, matching the subslot interval builder. */
        const uint32_t positions[] = {0u, 2u, 5u, 8u};
        const EspbJitIRLiveInterval ranges[] = {
            {0u, 10u, 0u, 32u, 0u, 0u}, /* strictly spans the call */
            {3u, 4u, 0u, 32u, 0u, 0u},  /* dies before the call */
            {0u, 3u, 0u, 32u, 0u, 0u},  /* dead long before the call */
            {0u, 8u, 0u, 64u, 0u, 0u}   /* spans the call, 64-bit */
        };
        uint8_t crosses[4] = {9u, 9u, 9u, 9u};
        assert(espb_jit_ir_mark_call_crossings(
            &call_ir, positions, 4u, ranges, 4u, crosses, 4u));
        assert(crosses[0] == 1u && crosses[1] == 0u &&
               crosses[2] == 0u && crosses[3] == 1u);
    }
    assert(espb_jit_ir_dominance_scratch_words(4) == 8u);
    assert(espb_jit_ir_validate_dominance(&ir, dom_scratch, reachable));
    assert(espb_jit_ir_liveness(&ir, scratch, live_in, live_out));
    assert(has(live_out + 1, 0)); /* left edge carries left's PHI input */
    assert(!has(live_out + 1, 1));
    assert(has(live_out + 2, 1)); /* right edge carries right's PHI input */
    assert(!has(live_out + 2, 0));
    assert(!has(live_in + 3, 2)); /* PHI result is defined at block entry */
    assert(has(live_in + 3, 2) == false);



    /* Immediate dominators and dominance frontiers drive SSA phi placement. */
    {
        uint16_t idom[4];
        assert(espb_jit_ir_frontier_scratch_words(4) == 4u);
        assert(espb_jit_ir_compute_idom_frontier(&ir, dom_scratch, idom,
                                                  frontier));
        assert(idom[0] == ESPB_JIT_IR_NO_BLOCK);
        assert(idom[1] == 0 && idom[2] == 0 && idom[3] == 0);
        assert((frontier[1] & (UINT64_C(1) << 3)) != 0);
        assert((frontier[2] & (UINT64_C(1) << 3)) != 0);
        assert((frontier[0] & (UINT64_C(1) << 3)) == 0);
    }


    /* Decoder branch metadata builds a compact CFG without an existing IR. */
    {
        const EspbJitIRDecodedInsn decoded[] = {
            {.branch_kind = 2, .target_index = 2},
            {.branch_kind = 0, .target_index = -1},
            {.branch_kind = 0, .target_index = -1},
            {.branch_kind = 3, .target_index = -1}
        };
        uint8_t cfg_reachable[1], cfg_leaders[1];
        uint16_t cfg_queue[4], cfg_map[4], cfg_count = 0;
        EspbJitIRBlock cfg_blocks[4];
        assert(espb_jit_ir_build_blocks(
            decoded, 4, cfg_reachable, cfg_queue, cfg_leaders,
            cfg_map, cfg_blocks, 4, &cfg_count));
        assert(cfg_count == 3);
        assert(cfg_blocks[0].first_insn == 0 &&
               cfg_blocks[0].insn_count == 1 &&
               cfg_blocks[0].succ0 == 2 && cfg_blocks[0].succ1 == 1);
        assert(cfg_blocks[1].first_insn == 1 &&
               cfg_blocks[1].insn_count == 1 && cfg_blocks[1].succ0 == 2);
        assert(cfg_blocks[2].first_insn == 2 &&
               cfg_blocks[2].insn_count == 2);
        assert(cfg_map[0] == 0 && cfg_map[1] == 1 &&
               cfg_map[2] == 2 && cfg_map[3] == 2);
    }

    /* A real loop CFG preserves the backedge and places its header in the
       dominance frontier of both the latch and its predecessor. */
    {
        const EspbJitIRDecodedInsn decoded[] = {
            {.branch_kind = 1, .target_index = 1},
            {.branch_kind = 2, .target_index = 4},
            {.branch_kind = 0, .target_index = -1},
            {.branch_kind = 1, .target_index = 1},
            {.branch_kind = 3, .target_index = -1}
        };
        uint8_t reachable[1], leaders[1];
        uint16_t queue[5], map[5], block_count = 0;
        EspbJitIRBlock loop_cfg[5];
        uint16_t idom[4];
        uint64_t dom[8], frontier[4];
        assert(espb_jit_ir_build_blocks(
            decoded, 5, reachable, queue, leaders, map,
            loop_cfg, 5, &block_count));
        assert(block_count == 4);
        assert(loop_cfg[0].succ0 == 1);
        assert(loop_cfg[1].succ0 == 3 && loop_cfg[1].succ1 == 2);
        assert(loop_cfg[2].succ0 == 1);
        assert(loop_cfg[3].succ0 == ESPB_JIT_IR_NO_BLOCK);
        assert(espb_jit_ir_compute_cfg_dominance(
            loop_cfg, block_count, dom, reachable, queue, idom, frontier));
        assert(idom[1] == 0 && idom[2] == 1 && idom[3] == 1);
        assert((frontier[2] & (UINT64_C(1) << 1)) != 0u);
    }

    /* A BR_TABLE terminator contributes every table case plus the default as
       real CFG edges, so liveness and phi placement see all N+1 successors. */
    {
        const EspbJitIRDecodedInsn decoded[] = {
            {.branch_kind = ESPB_JIT_IR_BRANCH_KIND_TABLE, .target_index = 5,
             .branch_target_count = 2,
             .branch_targets = {2, 3, -1, -1, -1, -1}},
            {.branch_kind = 3, .target_index = -1},
            {.branch_kind = 3, .target_index = -1},
            {.branch_kind = 3, .target_index = -1},
            {.branch_kind = 3, .target_index = -1},
            {.branch_kind = 3, .target_index = -1}
        };
        uint8_t reachable[1], leaders[1];
        uint16_t queue[6], map[6], block_count = 0;
        EspbJitIRBlock table_cfg[6];
        assert(espb_jit_ir_build_blocks(
            decoded, 6, reachable, queue, leaders, map,
            table_cfg, 6, &block_count));
        assert(block_count == 4);
        assert(table_cfg[0].succ0 == 3);
        assert(table_cfg[0].extra_succ_count == 2);
        assert(table_cfg[0].extra_succ[0] == 1 &&
               table_cfg[0].extra_succ[1] == 2);
        const EspbJitIR table_ir = {
            table_cfg, NULL, NULL, NULL, NULL,
            block_count, 0, 0, 0, 0
        };
        assert(espb_jit_ir_has_edge(&table_ir, 0, 3));
        assert(espb_jit_ir_has_edge(&table_ir, 0, 1));
        assert(espb_jit_ir_has_edge(&table_ir, 0, 2));
        assert(!espb_jit_ir_has_edge(&table_ir, 0, 4));
        assert(!espb_jit_ir_has_edge(&table_ir, 0, 0));
    }

    /* CFG dominance must be available before constructing an SSA IR. */
    {
        uint16_t cfg_idom[4], cfg_queue[4];
        uint64_t cfg_dom[8], cfg_frontier[4];
        uint8_t cfg_reachable[1];
        assert(espb_jit_ir_compute_cfg_dominance(
            blocks, 4, cfg_dom, cfg_reachable, cfg_queue, cfg_idom,
            cfg_frontier));
        assert(cfg_idom[0] == ESPB_JIT_IR_NO_BLOCK);
        assert(cfg_idom[1] == 0 && cfg_idom[2] == 0 && cfg_idom[3] == 0);
        assert(memcmp(cfg_frontier, frontier, sizeof(frontier)) == 0);
        assert(memcmp(cfg_dom, dom_scratch, 4u * sizeof(uint64_t)) == 0);
    }

    /* 64-register SSA masks must preserve the top register bit. */
    {
        EspbJitIRBlock blocks[4] = {0};
        EspbJitIRInsn insns[2] = {
            {.result = 63u, .result2 = ESPB_JIT_IR_NO_VALUE},
            {.result = 63u, .result2 = ESPB_JIT_IR_NO_VALUE}
        };
        EspbJitRegMask defs[4], phi_masks[4];
        uint64_t frontier[4] = {0};
        uint8_t queued[4] = {0};
        uint16_t worklist[4];
        blocks[0].succ0 = 1u; blocks[0].succ1 = 2u;
        blocks[1].first_insn = 0u; blocks[1].insn_count = 1u;
        blocks[1].succ0 = 3u;
        blocks[2].first_insn = 1u; blocks[2].insn_count = 1u;
        blocks[2].succ0 = 3u;
        blocks[3].first_insn = 2u;
        frontier[1] |= UINT64_C(1) << 3;
        frontier[2] |= UINT64_C(1) << 3;
        assert(espb_jit_ir_collect_def_masks(
            blocks, 4u, insns, 2u, 64u, defs));
        assert(espb_jit_reg_mask_test(&defs[1], 63u) &&
               espb_jit_reg_mask_test(&defs[2], 63u));
        assert(espb_jit_ir_place_phis(
            4u, 64u, defs, frontier, phi_masks, worklist, queued));
        assert(espb_jit_reg_mask_test(&phi_masks[3], 63u));
    }

    /* Iterated dominance-frontier placement for diamond and loop variables. */
    {
        const EspbJitRegMask defs[] = {mask_zero_v(), mask_one(1u),
                                       mask_one(1u), mask_zero_v()};
        EspbJitRegMask phi_masks[4]; uint16_t worklist[4];
        uint8_t queued[4];
        assert(espb_jit_ir_place_phis(4, 2, defs, frontier,
                                     phi_masks, worklist, queued));
        assert(espb_jit_reg_mask_test(&phi_masks[3], 1u));
        assert(!espb_jit_reg_mask_test(&phi_masks[1], 1u));
    }

    /* A definition from one arm must not be used in the other arm. */
    {
        EspbJitIRInsn bad_insns[3];
        EspbJitIR bad = ir;
        for (unsigned i = 0; i < 3; ++i) bad_insns[i] = insns[i];
        bad_insns[1].operand[0] = 0;
        bad_insns[1].operand_count = 1;
        bad.insns = bad_insns;
        assert(espb_jit_ir_validate(&bad));
        assert(!espb_jit_ir_validate_dominance(&bad, dom_scratch, reachable));
    }
    /* A same-block use before its definition is invalid even when the value
       and instruction ownership metadata are structurally consistent. */
    {
        EspbJitIRInsn bad_insns[3];
        EspbJitIRValue bad_values[4];
        EspbJitIR bad = ir;
        for (unsigned i = 0; i < 3; ++i) bad_insns[i] = insns[i];
        for (unsigned i = 0; i < 4; ++i) bad_values[i] = values[i];
        bad_insns[2].operand[0] = 3;
        bad_values[3].def_block = 3;
        bad_values[3].def_insn = 2;
        bad.insns = bad_insns;
        bad.values = bad_values;
        assert(espb_jit_ir_validate(&bad));
        assert(!espb_jit_ir_validate_dominance(&bad, dom_scratch, reachable));
    }

    /* A PHI input must correspond to a real incoming CFG edge. */
    {
        EspbJitIRPhiInput bad_inputs[] = {{0, 0}, {2, 1}};
        EspbJitIR bad = ir;
        bad.phi_inputs = bad_inputs;
        assert(!espb_jit_ir_validate(&bad));
    }
    /* Loop: entry -> header -> body -> header, with an exit edge. The loop
       PHI receives the initial value and the value produced on the backedge. */
    {
        static const EspbJitIRBlock loop_blocks[] = {
            {0, 1, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {1, 0, 0, 1, 2, 3, 0, {0, 0, 0, 0, 0, 0}},
            {1, 1, 1, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {2, 1, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        static const EspbJitIRInsn loop_insns[] = {
            {0, {ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 0, 1, 0, 0, 0},
            {2, {1, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 1, 2, 0, 0, 0},
            {3, {1, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 1, 3, 0, 0, 0},
        };
        static const EspbJitIRPhi loop_phis[] = {{1, 0, 2}};
        static const EspbJitIRPhiInput loop_inputs[] = {{0, 0}, {2, 2}};
        static const EspbJitIRValue loop_values[] = {
            {0, 0, 0, 0},
            {1, ESPB_JIT_IR_NO_VALUE, 0, 0},
            {2, 1, 0, 0},
            {3, 2, 0, 0},
        };
        const EspbJitIR loop_ir = {
            loop_blocks, loop_insns, loop_phis, loop_inputs, loop_values,
            4, 3, 1, 2, 4
        };
        uint64_t loop_scratch[3 * 4], loop_live_in[4], loop_live_out[4];
        uint64_t loop_dom[2 * 4];
        uint8_t loop_reachable[4];
        assert(espb_jit_ir_validate(&loop_ir));
        assert(espb_jit_ir_validate_dominance(&loop_ir, loop_dom, loop_reachable));
        assert(espb_jit_ir_liveness(&loop_ir, loop_scratch,
                                    loop_live_in, loop_live_out));
        assert(has(loop_live_out + 0, 0)); /* entry value travels into the PHI */
        assert(!has(loop_live_in + 1, 1)); /* PHI defines its result at header */
        assert(has(loop_live_out + 2, 2)); /* backedge carries next iteration value */
        assert(has(loop_live_in + 2, 1)); /* body consumes the current PHI value */
        assert(has(loop_live_in + 3, 1)); /* exit consumes the current PHI value */

        uint16_t loop_idom[4];
        uint64_t loop_frontier[4];
        assert(espb_jit_ir_compute_idom_frontier(&loop_ir, loop_dom,
                                                  loop_idom, loop_frontier));
        assert(loop_idom[1] == 0 && loop_idom[2] == 1 && loop_idom[3] == 1);
        assert((loop_frontier[2] & (UINT64_C(1) << 1)) != 0);
        assert((loop_frontier[1] & (UINT64_C(1) << 1)) != 0);

        {
            const EspbJitRegMask loop_defs[] = {mask_one(0u), mask_zero_v(),
                                                mask_one(0u), mask_zero_v()};
            EspbJitRegMask loop_phi_masks[4]; uint16_t loop_worklist[4];
            uint8_t loop_queued[4];
            assert(espb_jit_ir_place_phis(4, 1, loop_defs, loop_frontier,
                loop_phi_masks, loop_worklist, loop_queued));
            assert(espb_jit_reg_mask_test(&loop_phi_masks[1], 0u));
        }


    }


    /* Function arguments are SSA definitions at entry, not PHIs or
       instruction results. They must not be reported as live-in values. */
    {
        static const EspbJitIRBlock arg_blocks[] = {
            {0, 1, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {1, 1, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        static const EspbJitIRInsn arg_insns[] = {
            {1, {0, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 1, 2, 0, 0, 0},
            {2, {1, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, 1, 2, 0, 0, 0},
        };
        static const EspbJitIRValue arg_values[] = {
            {0, ESPB_JIT_IR_NO_VALUE, 0, ESPB_JIT_IR_VALUE_ARGUMENT},
            {0, 0, 0, 0},
            {1, 1, 0, 0},
        };
        const EspbJitIR arg_ir = {
            arg_blocks, arg_insns, NULL, NULL, arg_values, 2, 2, 0, 0, 3
        };
        uint64_t arg_scratch[6], arg_live_in[2], arg_live_out[2];
        uint64_t arg_dom[4];
        uint8_t arg_reachable[2];
        assert(espb_jit_ir_validate(&arg_ir));
        assert(espb_jit_ir_validate_dominance(&arg_ir, arg_dom, arg_reachable));
        assert(espb_jit_ir_liveness(&arg_ir, arg_scratch,
                                    arg_live_in, arg_live_out));
        assert(!has(arg_live_in, 0));
        assert(!has(arg_live_in, 1));
        assert(has(arg_live_out, 1));
        {
            EspbJitIRValue invalid_values[3];
            for (unsigned i = 0; i < 3; ++i) invalid_values[i] = arg_values[i];
            invalid_values[0].def_block = 1;
            EspbJitIR invalid = arg_ir;
            invalid.values = invalid_values;
            assert(!espb_jit_ir_validate(&invalid));
        }
    }

    /* Ordered decoded operands must preserve duplicates while the legacy
       read mask remains a set. Immediate-only definitions have no sources. */
    {
        const EspbJitAnalysisInsn decoded[] = {
            { .read_mask = (uint16_t)(1u << 3), .write_mask = (uint16_t)(1u << 4),
              .decoded = {.opcode = 0x21, .result_reg = {4, 0},
                          .operand_reg = {3, 3, 0}, .operand_count = 2,
                          .result_count = 1} },
            { .write_mask = (uint16_t)(1u << 5),
              .decoded = {.opcode = 0x18, .result_reg = {5, 0},
                          .result_count = 1} },
        };
        assert(espb_jit_analysis_validate_operands(decoded, 2, 5));
        {
            EspbJitAnalysisInsn invalid[2];
            invalid[0] = decoded[0];
            invalid[1] = decoded[1];
            invalid[0].decoded.operand_reg[1] = 2; /* mask omitted a real source */
            assert(!espb_jit_analysis_validate_operands(invalid, 2, 5));
            invalid[0] = decoded[0];
            invalid[0].decoded.result_reg[0] = 6; /* destination and write set disagree */
            assert(!espb_jit_analysis_validate_operands(invalid, 2, 6));
        }
    }


    /* RISC-V decoder width materialization preserves ordered duplicate
       operands and distinguishes a 64-bit result from 32-bit sources. */
    {
        EspbJitAnalysisInsn insn = {
            .high_read_mask = (uint8_t)(1u << 3),
            .i64_mask = (uint8_t)(1u << 4),
            .decoded = {.result_reg = {4, 0}, .operand_reg = {3, 3, 0},
                        .operand_count = 2, .result_count = 1}
        };
        assert(espb_jit_analysis_materialize_widths(&insn, 7));
        assert(insn.decoded.operand_width[0] == 64 && insn.decoded.operand_width[1] == 64);
        assert(insn.decoded.result_width[0] == 64);
        /* A branch to code end synthesizes the function result operand after
           opcode decoding; width materialization must happen after that. */
        insn.decoded.branch_kind = 2;
        insn.decoded.operand_reg[0] = 0;
        insn.decoded.operand_count = 1;
        insn.high_read_mask = 1u;
        assert(espb_jit_analysis_materialize_widths(&insn, 7));
        assert(insn.decoded.operand_width[0] == 64);
        insn.decoded.operand_reg[1] = 8;
        insn.decoded.operand_count = 2;
        assert(!espb_jit_analysis_materialize_widths(&insn, 7));
    }

    /* Strided backend records expose their embedded common decode without
       allocating a second contiguous instruction array. */
    {
        typedef struct {
            uint32_t backend_cookie;
            EspbJitIRDecodedInsn decoded;
        } StridedDecodedInsn;
        const StridedDecodedInsn stream[] = {
            {0, {.opcode = 0x03, .operand_count = 1,
                 .operand_reg = {0, 0, 0}, .operand_width = {32, 0, 0},
                 .branch_kind = 2, .target_index = 2}},
            {0, {.opcode = 0x18, .result_count = 1,
                 .result_reg = {1, 0}, .result_width = {32, 0},
                 .branch_kind = 0, .target_index = -1}},
            {0, {.opcode = 0x0F, .operand_count = 1,
                 .operand_reg = {1, 0, 0}, .operand_width = {32, 0, 0},
                 .branch_kind = 3, .target_index = -1}}
        };
        uint8_t reachable[1], leaders[1];
        uint16_t queue[3], map[3], block_count = 0;
        EspbJitIRBlock blocks[3];
        assert(espb_jit_ir_build_reachable_strided(
            stream, sizeof(stream[0]), offsetof(StridedDecodedInsn, decoded),
            3, reachable, queue));
        assert((reachable[0] & 0x07u) == 0x07u);
        assert(espb_jit_ir_build_blocks_strided(
            stream, sizeof(stream[0]), offsetof(StridedDecodedInsn, decoded),
            3, reachable, queue, leaders, map, blocks, 3, &block_count));
        assert(block_count == 3);
        assert(blocks[0].succ0 == 2 && blocks[0].succ1 == 1);
        EspbJitIRInsn lowered[3];
        EspbJitIRInsnSemantics semantics[3];
        assert(espb_jit_ir_lower_decoded_insns_strided(
            stream, sizeof(stream[0]), offsetof(StridedDecodedInsn, decoded),
            3, 2, lowered, semantics, NULL));
        assert(lowered[0].operand_count == 1 && lowered[0].operand[0] == 0);
        assert(lowered[1].result == 1 && semantics[1].result_width[0] == 32);
    }

    /* Shared CFG builder: decoded diamond, loop backedge, and bad target. */
    {
        const uint8_t kinds[] = {2, 1, 0, 3};
        const int16_t targets[] = {2, 3, -1, -1};
        uint8_t reachable[1], leaders[1];
        uint16_t queue[4], map[4], block_count = 0;
        EspbJitAnalysisBlock blocks[4];
        assert(espb_jit_analysis_build_blocks(kinds, targets, 4,
            reachable, queue, leaders, map, blocks, 4, &block_count));
        assert(block_count == 4);
        assert(map[0] == 0 && map[1] == 1 && map[2] == 2 && map[3] == 3);
        assert(blocks[0].succ0 == 2 && blocks[0].succ1 == 1);
        assert(blocks[1].succ0 == 3);
        assert(blocks[2].succ0 == 3);
        assert(blocks[3].succ0 == ESPB_JIT_ANALYSIS_NO_BLOCK);

        {
            const uint8_t loop_kinds[] = {0, 2, 3};
            const int16_t loop_targets[] = {-1, 1, -1};
            uint8_t loop_reachable[1], loop_leaders[1];
            uint16_t loop_queue[3], loop_map[3], loop_count = 0;
            EspbJitAnalysisBlock loop_blocks[3];
            assert(espb_jit_analysis_build_blocks(loop_kinds, loop_targets, 3,
                loop_reachable, loop_queue, loop_leaders, loop_map,
                loop_blocks, 3, &loop_count));
            assert(loop_count == 3);
            assert(loop_blocks[0].succ0 == 1);
            assert(loop_blocks[1].succ0 == 1 && loop_blocks[1].succ1 == 2);
            assert(loop_blocks[2].succ0 == ESPB_JIT_ANALYSIS_NO_BLOCK);
        }
        {
            const uint8_t bad_kinds[] = {1, 3};
            const int16_t bad_targets[] = {9, -1};
            assert(!espb_jit_analysis_build_blocks(bad_kinds, bad_targets, 2,
                reachable, queue, leaders, map, blocks, 4, &block_count));
            assert(block_count == 0);
        }
    }

    /* A decoded instruction may define two independent SSA values.
       The second result is opt-in so legacy zero-initialized fields stay inert. */
    {
        static const EspbJitIRBlock multi_blocks[] = {
            {0, 2, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        static const EspbJitIRInsn multi_insns[] = {
            {
                .result = 0,
                .operand = {ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE,
                            ESPB_JIT_IR_NO_VALUE},
                .operand_count = 0, .opcode = 0x40,
                .flags = ESPB_JIT_IR_INSN_HAS_RESULT2, .result2 = 1
            },
            {
                .result = 2,
                .operand = {1, ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE},
                .operand_count = 1, .opcode = 0x41
            },
        };
        static const EspbJitIRValue multi_values[] = {
            {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 1, 0, 0},
        };
        const EspbJitIR multi_ir = {
            multi_blocks, multi_insns, NULL, NULL, multi_values,
            1, 2, 0, 0, 3
        };
        uint64_t multi_scratch[3], multi_in[1], multi_out[1];
        assert(espb_jit_ir_validate(&multi_ir));
        assert(espb_jit_ir_liveness(&multi_ir, multi_scratch,
                                    multi_in, multi_out));
        assert(!has(multi_in, 1));
        assert(!has(multi_out, 1));
        {
            EspbJitIRInsn invalid_insns[2] = {multi_insns[0], multi_insns[1]};
            EspbJitIRValue invalid_values[3] = {
                multi_values[0], multi_values[1], multi_values[2]
            };
            invalid_insns[0].result2 = 3;
            EspbJitIR invalid = multi_ir;
            invalid.insns = invalid_insns;
            assert(!espb_jit_ir_validate(&invalid));
            invalid_insns[0].result2 = 1;
            invalid_values[1].def_insn = 1;
            invalid.values = invalid_values;
            assert(!espb_jit_ir_validate(&invalid));
        }
    }


    /* Rename register-number IR through a diamond dominator tree. */
    {
        EspbJitIRBlock rename_blocks[] = {
            {0, 0, 0, 0, 1, 2, 0, {0, 0, 0, 0, 0, 0}},
            {0, 1, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {1, 1, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {2, 1, 0, 1, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        EspbJitIRInsn rename_insns[] = {
            {.result = 0, .operand = {ESPB_JIT_IR_NO_VALUE,
                ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, .opcode = 10},
            {.result = 0, .operand = {ESPB_JIT_IR_NO_VALUE,
                ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, .opcode = 11},
            {.result = 1, .operand = {0, ESPB_JIT_IR_NO_VALUE,
                ESPB_JIT_IR_NO_VALUE}, .operand_count = 1, .opcode = 12},
        };
        EspbJitIRPhi rename_phis[1];
        EspbJitIRPhiInput rename_inputs[2];
        EspbJitRegMask rename_defs[4];
        EspbJitRegMask rename_phi_mask[4]; uint16_t rename_work[4];
        uint8_t rename_queued[4];
        uint16_t rename_phi_count, rename_input_count;
        EspbJitIRValue rename_values[4];
        const uint8_t rename_types[] = {1, 1};
        const uint8_t rename_widths[] = {64, 32};
        const uint16_t rename_idom[] = {
            ESPB_JIT_IR_NO_BLOCK, 0, 0, 0
        };
        uint16_t rename_phi_regs[1], rename_current[2];
        uint16_t rename_out[8], rename_value_count;
        uint8_t rename_processed[4];
        EspbJitIR renamed;
        uint64_t rename_dom[8];
        uint8_t rename_reachable[4];

        assert(espb_jit_ir_collect_def_masks(
            rename_blocks, 4, rename_insns, 3, 2, rename_defs));
        assert(!espb_jit_reg_mask_any(&rename_defs[0]) &&
               mask_eq_v(rename_defs[1], mask_one(0u)) &&
               mask_eq_v(rename_defs[2], mask_one(0u)) &&
               mask_eq_v(rename_defs[3], mask_one(1u)));
        assert(espb_jit_ir_place_phis(4, 2, rename_defs, frontier,
                                     rename_phi_mask, rename_work,
                                     rename_queued));
        assert(mask_eq_v(rename_phi_mask[3], mask_one(0u)));
        assert(espb_jit_ir_build_phi_layout(
            rename_blocks, 4, 2, rename_phi_mask, rename_phis, 1,
            rename_inputs, 2, &rename_phi_count, &rename_input_count));
        assert(rename_phi_count == 1 && rename_input_count == 2);
        assert(espb_jit_ir_rename_registers(
            rename_blocks, 4, rename_insns, 3, rename_phis, rename_phi_count,
            rename_inputs, rename_input_count, rename_values, 4, 2,
            mask_zero_v(),
            rename_types, rename_widths, rename_idom, rename_phi_regs, rename_current,
            rename_out, rename_processed, &rename_value_count, &renamed, NULL));
        assert(rename_value_count == 4);
        assert(rename_phis[0].result == 2);
        assert((renamed.values[0].flags & ESPB_JIT_IR_VALUE_WIDTH64) != 0u);
        assert((renamed.values[1].flags & ESPB_JIT_IR_VALUE_WIDTH64) != 0u);
        assert((renamed.values[2].flags & ESPB_JIT_IR_VALUE_WIDTH64) != 0u);
        assert((renamed.values[3].flags & ESPB_JIT_IR_VALUE_WIDTH64) == 0u);
        assert(rename_inputs[0].pred == 1 && rename_inputs[0].value == 0);
        assert(rename_inputs[1].pred == 2 && rename_inputs[1].value == 1);
        assert(rename_insns[2].operand[0] == 2);
        assert(rename_insns[2].result == 3);
        assert(espb_jit_ir_validate(&renamed));
        assert(espb_jit_ir_validate_dominance(&renamed, rename_dom,
                                               rename_reachable));
    }


    /* Loop-header PHI receives the backedge's final version. */
    {
        EspbJitIRBlock loop_blocks[] = {
            {0, 1, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {1, 1, 0, 1, 2, 3, 0, {0, 0, 0, 0, 0, 0}},
            {2, 1, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {3, 1, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        EspbJitIRInsn loop_insns[] = {
            {.result = 0, .operand = {ESPB_JIT_IR_NO_VALUE,
                ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, .opcode = 20},
            {.result = ESPB_JIT_IR_NO_VALUE, .operand = {0,
                ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE},
                .operand_count = 1, .opcode = 21},
            {.result = 0, .operand = {ESPB_JIT_IR_NO_VALUE,
                ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE}, .opcode = 22},
            {.result = ESPB_JIT_IR_NO_VALUE, .operand = {0,
                ESPB_JIT_IR_NO_VALUE, ESPB_JIT_IR_NO_VALUE},
                .operand_count = 1, .opcode = 23},
        };
        EspbJitIRPhi loop_phis[] = {{0, 0, 2}};
        EspbJitIRPhiInput loop_inputs[2];
        EspbJitIRValue loop_values[3];
        const uint8_t loop_types[] = {1};
        const uint8_t loop_widths[] = {64};
        const uint16_t loop_idom[] = {
            ESPB_JIT_IR_NO_BLOCK, 0, 1, 1
        };
        uint16_t loop_phi_regs[1], loop_current[1];
        uint16_t loop_out[4], loop_value_count;
        uint8_t loop_processed[4];
        EspbJitIR loop_ir;
        uint64_t loop_dom[8];
        uint8_t loop_reachable[4];

        assert(espb_jit_ir_rename_registers(
            loop_blocks, 4, loop_insns, 4, loop_phis, 1,
            loop_inputs, 2, loop_values, 4, 1, mask_zero_v(),
            loop_types, loop_widths, loop_idom, loop_phi_regs, loop_current,
            loop_out, loop_processed, &loop_value_count, &loop_ir, NULL));
        assert(loop_value_count == 3);
        assert(loop_phis[0].result == 1);
        assert((loop_ir.values[1].flags & ESPB_JIT_IR_VALUE_WIDTH64) != 0u);
        assert(loop_inputs[0].pred == 0 && loop_inputs[0].value == 0);
        assert(loop_inputs[1].pred == 2 && loop_inputs[1].value == 2);
        assert(loop_insns[1].operand[0] == 1);
        assert(loop_insns[3].operand[0] == 1);
        assert(espb_jit_ir_validate_dominance(&loop_ir, loop_dom,
                                               loop_reachable));
    }

    /* normalized decoded-instruction ABI: Xtensa dual-result and RISC-V
       single-result records preserve ordered registers and operand widths. */
    {
        const EspbJitIRDecodedInsn decoded[] = {
            {
                .opcode = 0xD5, .operand_count = 3, .result_count = 2,
                .operand_reg = {1, 2, 3}, .result_reg = {4, 5},
                .operand_width = {64, 64, 32}, .result_width = {64, 32}
            },
            {
                .opcode = 0x21, .operand_count = 2, .result_count = 1,
                .operand_reg = {6, 6, 0}, .result_reg = {7, 0},
                .operand_width = {32, 32, 0}, .result_width = {32, 0}
            },
            {
                .opcode = 0x18, .operand_count = 0, .result_count = 1,
                .result_reg = {8, 0}, .result_width = {32, 0}
            }
        };
        EspbJitIRInsn lowered[3];
        EspbJitIRInsnSemantics semantics[3];
        assert(espb_jit_ir_lower_decoded_insns(
            decoded, 3, 9, lowered, semantics));
        assert(lowered[0].operand_count == 3 && lowered[0].operand[0] == 1 &&
               lowered[0].operand[1] == 2 && lowered[0].operand[2] == 3);
        assert(lowered[0].result == 4 &&
               (lowered[0].flags & ESPB_JIT_IR_INSN_HAS_RESULT2) &&
               lowered[0].result2 == 5);
        assert(semantics[0].operand_width[0] == 64 &&
               semantics[0].operand_width[2] == 32 &&
               semantics[0].result_width[0] == 64 &&
               semantics[0].result_width[1] == 32);
        assert(lowered[1].operand[0] == 6 && lowered[1].operand[1] == 6 &&
               lowered[1].result == 7 && lowered[1].flags == 0 &&
               lowered[1].result2 == ESPB_JIT_IR_NO_VALUE);
        assert(lowered[2].operand_count == 0 && lowered[2].result == 8);
        {
            EspbJitIRDecodedInsn invalid[3];
            memcpy(invalid, decoded, sizeof(decoded));
            invalid[0].result_reg[1] = invalid[0].result_reg[0];
            assert(!espb_jit_ir_lower_decoded_insns(
                invalid, 3, 9, lowered, semantics));
            memcpy(invalid, decoded, sizeof(decoded));
            invalid[0].operand_width[1] = 16;
            assert(!espb_jit_ir_lower_decoded_insns(
                invalid, 3, 9, lowered, semantics));
            memcpy(invalid, decoded, sizeof(decoded));
            invalid[2].result_reg[0] = 9;
            assert(!espb_jit_ir_lower_decoded_insns(
                invalid, 3, 9, lowered, semantics));
        }
    }


    /* End-to-end decoded stream -> CFG -> dominance -> PHI -> SSA.
       This models a real diamond: two arms define the same bytecode register
       and the join consumes it. */
    {
        const EspbJitIRDecodedInsn decoded[6] = {
            {.opcode = 0x00, .operand_count = 0, .result_count = 0, .target_index = -1},
            {.opcode = 0x03, .operand_count = 1, .operand_reg = {0, 0, 0},
             .operand_width = {32, 0, 0}, .branch_kind = 2, .target_index = 4},
            {.opcode = 0x18, .result_count = 1, .result_reg = {1, 0},
             .result_width = {32, 0}, .target_index = -1},
            {.opcode = 0x02, .branch_kind = 1, .target_index = 5},
            {.opcode = 0x18, .result_count = 1, .result_reg = {1, 0},
             .result_width = {32, 0}, .target_index = -1},
            {.opcode = 0x0F, .operand_count = 1, .operand_reg = {1, 0, 0},
             .operand_width = {32, 0, 0}, .branch_kind = 3, .target_index = -1}
        };
        EspbJitIRInsn ir_insns[6];
        EspbJitIRInsnSemantics semantics[6];
        EspbJitIRBlock blocks[6];
        uint8_t reachable_insns[1], leaders[1];
        uint16_t queue[6], insn_to_block[6], block_count = 0;
        uint64_t frontier[4];
        uint8_t reachable_blocks[1];
        uint16_t idom[6], phi_work[6]; EspbJitRegMask def_mask[6], phi_mask[6];
        uint8_t phi_queued[6];
        EspbJitIRPhi phis[6];
        EspbJitIRPhiInput phi_inputs[12];
        uint16_t phi_count = 0, phi_input_count = 0;
        EspbJitIRValue values[8];
        uint8_t reg_types[2] = {1, 1};
        const uint8_t reg_widths[2] = {32, 32};
        uint16_t phi_regs[6], current[2], out_values[8], value_count = 0;
        uint8_t processed[6];
        EspbJitIR ir;

        assert(espb_jit_ir_lower_decoded_insns(
            decoded, 6, 2, ir_insns, semantics));
        assert(espb_jit_ir_build_blocks(
            decoded, 6, reachable_insns, queue, leaders,
            insn_to_block, blocks, 6, &block_count));
        assert(block_count == 4);
        assert(espb_jit_ir_compute_cfg_dominance(
            blocks, block_count, dom_scratch, reachable_blocks, queue,
            idom, frontier));
        assert(espb_jit_ir_collect_def_masks(
            blocks, block_count, ir_insns, 6, 2, def_mask));
        assert(espb_jit_ir_place_phis(
            block_count, 2, def_mask, frontier, phi_mask, phi_work,
            phi_queued));
        assert(mask_eq_v(phi_mask[3], mask_one(1u)));
        assert(espb_jit_ir_build_phi_layout(
            blocks, block_count, 2, phi_mask, phis, 6, phi_inputs, 12,
            &phi_count, &phi_input_count));
        assert(phi_count == 1 && phi_input_count == 2);
        /* Attach the emitted PHI ranges to their owning blocks. */
        {
            uint16_t first_phi = 0;
            for (uint16_t b = 0; b < block_count; ++b) {
                blocks[b].first_phi = first_phi;
                blocks[b].phi_count = 0;
                for (uint8_t reg = 0; reg < 2; ++reg)
                    if (espb_jit_reg_mask_test(&phi_mask[b], reg))
                        ++blocks[b].phi_count;
                first_phi = (uint16_t)(first_phi + blocks[b].phi_count);
            }
            assert(first_phi == phi_count);
        }
        assert(espb_jit_ir_rename_registers(
            blocks, block_count, ir_insns, 6, phis, phi_count,
            phi_inputs, phi_input_count, values, 8, 2, mask_one(0u),
            reg_types, reg_widths, idom, phi_regs, current, out_values, processed,
            &value_count, &ir, NULL));
        assert(value_count == 4);
        assert(phis[0].result == 3);
        assert(phi_inputs[0].value != ESPB_JIT_IR_NO_VALUE);
        assert(phi_inputs[1].value != ESPB_JIT_IR_NO_VALUE);
        assert(phi_inputs[0].value != phi_inputs[1].value);
        assert(ir_insns[5].operand[0] == phis[0].result);
        assert(espb_jit_ir_validate(&ir));
        assert(espb_jit_ir_validate_dominance(&ir, dom_scratch,
                                               reachable_blocks));
    }


    /* Full decoded loop pipeline: CFG construction must feed a loop-header
       PHI whose backedge input is the increment's final SSA definition. */
    {
        const EspbJitIRDecodedInsn decoded[7] = {
            {.opcode = 0x18, .result_count = 1, .result_reg = {0, 0},
             .result_width = {32, 0}, .target_index = -1},
            {.opcode = 0x02, .branch_kind = 1, .target_index = 2},
            {.opcode = 0x21, .operand_count = 1, .operand_reg = {0, 0, 0},
             .operand_width = {32, 0, 0}, .target_index = -1},
            {.opcode = 0x03, .operand_count = 1, .operand_reg = {0, 0, 0},
             .operand_width = {32, 0, 0}, .branch_kind = 2, .target_index = 6},
            {.opcode = 0x40, .operand_count = 1, .result_count = 1,
             .operand_reg = {0, 0, 0}, .result_reg = {0, 0},
             .operand_width = {32, 0, 0}, .result_width = {32, 0}, .target_index = -1},
            {.opcode = 0x02, .branch_kind = 1, .target_index = 2},
            {.opcode = 0x0F, .operand_count = 1, .operand_reg = {0, 0, 0},
             .operand_width = {32, 0, 0}, .branch_kind = 3, .target_index = -1}
        };
        EspbJitIRInsn ir_insns[7];
        EspbJitIRInsnSemantics semantics[7];
        EspbJitIRBlock blocks[7];
        uint8_t reachable_insns[1], leaders[1], reachable_blocks[1];
        uint16_t queue[7], insn_to_block[7], block_count = 0;
        uint64_t dom_scratch[8], frontier[4];
        uint16_t idom[7], phi_work[7]; EspbJitRegMask def_mask[7], phi_mask[7];
        uint8_t phi_queued[7];
        EspbJitIRPhi phis[7];
        EspbJitIRPhiInput phi_inputs[14];
        uint16_t phi_count = 0, phi_input_count = 0;
        EspbJitIRValue values[4];
        const uint8_t reg_types[1] = {1};
        const uint8_t reg_widths[1] = {32};
        uint16_t phi_regs[7], current[1], out_values[8], value_count = 0;
        uint8_t processed[7];
        EspbJitIR ir;

        assert(espb_jit_ir_lower_decoded_insns(
            decoded, 7, 1, ir_insns, semantics));
        assert(espb_jit_ir_build_blocks(
            decoded, 7, reachable_insns, queue, leaders,
            insn_to_block, blocks, 7, &block_count));
        assert(block_count == 4);
        assert(espb_jit_ir_compute_cfg_dominance(
            blocks, block_count, dom_scratch, reachable_blocks, queue,
            idom, frontier));
        assert(idom[1] == 0 && idom[2] == 1 && idom[3] == 1);
        assert(espb_jit_ir_collect_def_masks(
            blocks, block_count, ir_insns, 7, 1, def_mask));
        assert(espb_jit_ir_place_phis(
            block_count, 1, def_mask, frontier, phi_mask, phi_work,
            phi_queued));
        assert(mask_eq_v(phi_mask[1], mask_one(0u)));
        assert(espb_jit_ir_build_phi_layout(
            blocks, block_count, 1, phi_mask, phis, 7, phi_inputs, 14,
            &phi_count, &phi_input_count));
        assert(phi_count == 1 && phi_input_count == 2);
        {
            uint16_t first_phi = 0;
            for (uint16_t b = 0; b < block_count; ++b) {
                blocks[b].first_phi = first_phi;
                blocks[b].phi_count =
                    espb_jit_reg_mask_any(&phi_mask[b]) ? 1u : 0u;
                first_phi = (uint16_t)(first_phi + blocks[b].phi_count);
            }
            assert(first_phi == phi_count);
        }
        assert(espb_jit_ir_rename_registers(
            blocks, block_count, ir_insns, 7, phis, phi_count,
            phi_inputs, phi_input_count, values, 4, 1, mask_zero_v(),
            reg_types, reg_widths, idom, phi_regs, current, out_values, processed,
            &value_count, &ir, NULL));
        assert(value_count == 3);
        assert(phis[0].result == 1);
        assert(phi_inputs[0].pred == 0 && phi_inputs[0].value == 0);
        assert(phi_inputs[1].pred == 2 && phi_inputs[1].value == 2);
        assert(ir_insns[2].operand[0] == phis[0].result);
        assert(ir_insns[4].operand[0] == phis[0].result);
        assert(ir_insns[6].operand[0] == phis[0].result);
        assert(espb_jit_ir_validate(&ir));
        assert(espb_jit_ir_validate_dominance(
            &ir, dom_scratch, reachable_blocks));
    }

    /* End-to-end strided backend record -> SSA orchestration. */
    {
        typedef struct {
            uint32_t backend_cookie;
            EspbJitIRDecodedInsn decoded;
        } BackendInsn;
        const BackendInsn records[6] = {
            {0xA0u, {.opcode = 0x00, .target_index = -1}},
            {0xA1u, {.opcode = 0x03, .operand_count = 1,
                     .operand_reg = {0, 0, 0}, .operand_width = {32, 0, 0},
                     .branch_kind = 2, .target_index = 4}},
            {0xA2u, {.opcode = 0x18, .result_count = 1,
                     .result_reg = {1, 0}, .result_width = {32, 0},
                     .target_index = -1}},
            {0xA3u, {.opcode = 0x02, .branch_kind = 1, .target_index = 5}},
            {0xA4u, {.opcode = 0x18, .result_count = 1,
                     .result_reg = {1, 0}, .result_width = {32, 0},
                     .target_index = -1}},
            {0xA5u, {.opcode = 0x0F, .operand_count = 1,
                     .operand_reg = {1, 0, 0}, .operand_width = {32, 0, 0},
                     .branch_kind = 3, .target_index = -1}}
        };
        EspbJitIRInsn insns[6];
        EspbJitIRInsnSemantics semantics[6];
        EspbJitIRBlock blocks[4];
        uint8_t reachable_insns[1], leaders[1];
        uint8_t phi_queued[4], processed[4];
        uint32_t frontier_offsets[5], frontier_cursor[4];
        uint16_t frontier_blocks[16], frontier_marks[4];
        uint16_t queue[6], insn_to_block[6], idom[4];
        uint8_t cfg_visited[4], cfg_stack_edge[4];
        uint16_t cfg_stack[4], cfg_postorder[4], rpo_index[4];
        EspbJitRegMask def_mask[4], phi_mask[4]; uint16_t phi_worklist[4];
        uint16_t phi_regs[4], current[2], out_values[8];
        EspbJitRegMask use_masks[4], live_in_masks[4];
        EspbJitIRPhi phis[4];
        EspbJitIRPhiInput phi_inputs[8];
        EspbJitIRValue values[8];
        const uint8_t reg_types[2] = {1, 1};
        const uint8_t reg_widths[2] = {32, 32};
        EspbJitIRBuildWorkspace ws = {
            .blocks = blocks, .block_capacity = 4,
            .instruction_capacity = 6,
            .reachable_insns_byte_capacity = 1, .leaders_byte_capacity = 1,
            .queue_capacity = 6,
            .register_capacity = 2, .out_value_capacity = 8,
            .frontier_offset_capacity = 5, .frontier_edge_capacity = 16,
            .frontier_cursor_capacity = 4, .frontier_mark_capacity = 4,
            .reachable_insns = reachable_insns, .leaders = leaders,
            .phi_queued = phi_queued,
            .processed = processed, .queue = queue,
            .insn_to_block = insn_to_block, .rpo_index = rpo_index, .idom = idom,
            .def_mask = def_mask, .phi_mask = phi_mask,
            .phi_worklist = phi_worklist, .phi_regs = phi_regs,
            .current = current, .out_values = out_values,
            .frontier_offsets = frontier_offsets,
            .frontier_cursor = frontier_cursor,
            .frontier_blocks = frontier_blocks, .frontier_marks = frontier_marks,
            .use_masks = use_masks, .live_in_masks = live_in_masks,
            .insns = insns, .semantics = semantics,
            .phis = phis, .phi_capacity = 4,
            .phi_inputs = phi_inputs, .phi_input_capacity = 8,
            .values = values, .value_capacity = 8
        };
        uint16_t block_count = 0, value_count = 0;
        uint32_t block_positions[4], position_count = 0;
        EspbJitIRLiveInterval intervals[8];
        EspbJitIR ir;
        assert(espb_jit_ir_lower_decoded_insns_strided(
            records, sizeof(records[0]), offsetof(BackendInsn, decoded),
            6, 2, insns, semantics, NULL));
        assert(espb_jit_ir_validate_register_widths(
            insns, semantics, 6, 2, reg_widths));
        {
            const uint8_t mixed_widths[2] = {32, 64};
            assert(!espb_jit_ir_validate_register_widths(
                insns, semantics, 6, 2, mixed_widths));
        }
        const bool built_cfg = espb_jit_ir_build_ssa_strided(
            records, sizeof(records[0]), offsetof(BackendInsn, decoded),
            6, 2, mask_one(0u), reg_types, reg_widths, &ws, &block_count,
            &value_count, &ir);
        if (!built_cfg)
            fprintf(stderr, "SSA builder failure: stage=%u detail=%u\\n",
                    (unsigned)ws.failure_stage, (unsigned)ws.failure_detail);
        assert(built_cfg);
        /* CFG dominance must not overwrite the instruction-to-block map. */
        for (uint16_t i = 0; i < 6u; ++i) {
            uint16_t expected_owner = ESPB_JIT_IR_NO_BLOCK;
            for (uint16_t b = 0; b < block_count; ++b) {
                const uint16_t first = blocks[b].first_insn;
                const uint16_t end = (uint16_t)(first + blocks[b].insn_count);
                if (i >= first && i < end) expected_owner = b;
            }
            assert(insn_to_block[i] == expected_owner);
        }
        assert(block_count == 4 && value_count == 4);
        assert(ir.phi_count == 1 && ir.phi_input_count == 2);
        assert(ws.frontier_edge_count == 2u);
        assert(frontier_offsets[0] == 0u && frontier_offsets[4] == 2u);
        assert(phis[0].result == 3);
        assert(phi_inputs[0].value != phi_inputs[1].value);
        assert(insns[5].operand[0] == phis[0].result);
        assert(espb_jit_ir_validate(&ir));
        assert(espb_jit_ir_compute_cfg_idom_compact(
            blocks, block_count, cfg_visited, cfg_stack, cfg_stack_edge,
            cfg_postorder, rpo_index, idom));
        assert(espb_jit_ir_build_rpo_live_intervals(
            &ir, rpo_index, 4, block_positions, 4, intervals, 8,
            &position_count));
        assert(position_count == 14u);
        for (uint16_t v = 0; v < value_count; ++v)
            assert(intervals[v].first <= intervals[v].last);
        assert(intervals[3].first == block_positions[values[3].def_block]);
        assert(intervals[3].width == 32u);
        /* PHI inputs are live on their respective predecessor edges. */
        for (uint16_t k = 0; k < phis[0].input_count; ++k) {
            const EspbJitIRPhiInput *input =
                &phi_inputs[phis[0].first_input + k];
            const EspbJitIRBlock *pred = &blocks[input->pred];
            const uint32_t edge_position =
                block_positions[input->pred] + pred->insn_count + 1u;
            assert(intervals[input->value].last >= edge_position);
        }
        /* A value used only by the second predecessor's PHI edge must not
           be extended to the successor block's exit position. */
        {
            const uint16_t edge_value = phi_inputs[1].value;
            const uint16_t edge_pred = phi_inputs[1].pred;
            const uint32_t edge_position =
                block_positions[edge_pred] +
                blocks[edge_pred].insn_count + 1u;
            assert(intervals[edge_value].last == edge_position);
        }
        position_count = 99u;
        assert(!espb_jit_ir_build_rpo_live_intervals(
            &ir, insn_to_block, 4, block_positions, 3, intervals, 8,
            &position_count));
        assert(position_count == 0u);

        /* Bitset capacities are independently checked before first write. */
        ws.reachable_insns_byte_capacity = 0;
        block_count = value_count = 99;
        assert(!espb_jit_ir_build_ssa_strided(
            records, sizeof(records[0]), offsetof(BackendInsn, decoded),
            6, 2, mask_one(0u), reg_types, reg_widths, &ws,
            &block_count, &value_count, &ir));
        assert(block_count == 0 && value_count == 0);
        ws.reachable_insns_byte_capacity = 1;
        /* Reject undersized caller-owned scratch before touching buffers. */
        ws.frontier_edge_capacity = 1;
        block_count = value_count = 99;
        assert(!espb_jit_ir_build_ssa_strided(
            records, sizeof(records[0]), offsetof(BackendInsn, decoded),
            6, 2, mask_one(0u), reg_types, reg_widths, &ws,
            &block_count, &value_count, &ir));
        assert(block_count == 0 && value_count == 0);
    }

    /* Compact CHK immediate dominators agree with the reference CFG solver. */
    {
        const EspbJitIRBlock cfg[] = {
            {0, 0, 0, 0, 1, 2, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        uint8_t visited[4], edge[4];
        uint16_t stack[4], postorder[4], rpo_index[4], compact_idom[4];
        uint16_t queue[4], dense_idom[4];
        uint64_t dense_dom[8], dense_frontier[4];
        uint8_t reachable[1];
        assert(espb_jit_ir_compute_cfg_idom_compact(
            cfg, 4, visited, stack, edge, postorder, rpo_index, compact_idom));
        assert(espb_jit_ir_compute_cfg_dominance(
            cfg, 4, dense_dom, reachable, queue, dense_idom, dense_frontier));
        for (uint16_t b = 1; b < 4; ++b)
            assert(compact_idom[b] == dense_idom[b]);
        assert(compact_idom[0] == ESPB_JIT_IR_NO_BLOCK);

        /* Loop with a backedge: header's idom is entry, body idom is header. */
        {
            const EspbJitIRBlock loop[] = {
                {0, 0, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
                {0, 0, 0, 0, 2, 3, 0, {0, 0, 0, 0, 0, 0}},
                {0, 0, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
                {0, 0, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
            };
            assert(espb_jit_ir_compute_cfg_idom_compact(
                loop, 4, visited, stack, edge, postorder, rpo_index, compact_idom));
            assert(compact_idom[1] == 0u);
            assert(compact_idom[2] == 1u);
            assert(compact_idom[3] == 1u);
        }
    }

    /* Compact CHK immediate dominators agree with the reference solver. */
    {
        const EspbJitIRBlock cfg[] = {
            {0, 0, 0, 0, 1, 2, 0, {0, 0, 0, 0, 0, 0}}, {0, 0, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, 3, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        uint8_t visited[4], edge[4];
        uint16_t stack[4], postorder[4], rpo_index[4], compact_idom[4];
        uint16_t queue[4], dense_idom[4];
        uint64_t dense_dom[8], dense_frontier[4];
        uint8_t reachable[1];
        assert(espb_jit_ir_compute_cfg_idom_compact(
            cfg, 4, visited, stack, edge, postorder, rpo_index, compact_idom));
        assert(espb_jit_ir_compute_cfg_dominance(
            cfg, 4, dense_dom, reachable, queue, dense_idom, dense_frontier));
        for (uint16_t b = 1; b < 4; ++b) assert(compact_idom[b] == dense_idom[b]);
        assert(compact_idom[0] == ESPB_JIT_IR_NO_BLOCK);
        const EspbJitIRBlock loop[] = {
            {0, 0, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, 2, 3, 0, {0, 0, 0, 0, 0, 0}}, {0, 0, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        assert(espb_jit_ir_compute_cfg_idom_compact(
            loop, 4, visited, stack, edge, postorder, rpo_index, compact_idom));
        assert(compact_idom[1] == 0u && compact_idom[2] == 1u &&
               compact_idom[3] == 1u);
    }

    /* Sparse frontier preserves the loop-header self-frontier edge. */
    {
        const EspbJitIRBlock loop_cfg[] = {
            {0, 0, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, 2, 3, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, 1, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}},
            {0, 0, 0, 0, ESPB_JIT_IR_NO_BLOCK, ESPB_JIT_IR_NO_BLOCK, 0, {0, 0, 0, 0, 0, 0}}
        };
        uint8_t visited[4], stack_edge[4];
        uint16_t stack[4], postorder[4], rpo_index[4], idom[4], marks[4];
        uint16_t frontier_blocks[4]; EspbJitRegMask phi_mask[4];
        EspbJitRegMask defs[4] = {mask_zero_v(), mask_zero_v(), mask_one(0u),
                                  mask_zero_v()};
        uint16_t worklist[4];
        uint8_t queued[4];
        uint32_t offsets[5], cursor[4], edge_count = 0;
        assert(espb_jit_ir_compute_cfg_dominance_sparse(
            loop_cfg, 4, visited, stack, stack_edge, postorder, rpo_index,
            idom, offsets, 5, frontier_blocks, 4, marks, 4, cursor, 4,
            &edge_count));
        assert(idom[1] == 0u && idom[2] == 1u && idom[3] == 1u);
        assert(edge_count == 2u);
        assert(offsets[0] == 0u && offsets[1] == 0u &&
               offsets[2] == 1u && offsets[3] == 2u && offsets[4] == 2u);
        assert(frontier_blocks[0] == 1u && frontier_blocks[1] == 1u);
        assert(espb_jit_ir_place_phis_sparse(
            4, 1, defs, offsets, frontier_blocks, edge_count,
            phi_mask, worklist, queued));
        assert(mask_eq_v(phi_mask[1], mask_one(0u)));
    }

    /* RISC-V SSA allocator: ABI reservation, call preservation and spilling. */
    {
        const EspbJitIRLiveInterval ranges[] = {
            {0, 10, 1, 32, 0, 0},
            {1, 5, 1, 32, 0, 0},
            {2, 4, 1, 32, 0, 0}
        };
        const uint8_t crosses_call[] = {0, 0, 0};
        const uint8_t pool[] = {10, 11, 19};
        uint16_t order[3], active[3], spill_slots[3], spill_count = 0;
        uint8_t physical[3];
        uint32_t used_callee = 0;
        assert(espb_riscv_ssa_allocate_i32(
            ranges, 3, crosses_call, pool, 3, (UINT32_C(1) << 19),
            true, 10, order, 3, active, 3, physical, 3, spill_slots, 3,
            &spill_count, &used_callee));
        assert(spill_count == 1u);
        assert(physical[0] == ESPB_RISCV_SSA_NO_PHYS && spill_slots[0] == 0u);
        assert(physical[1] == 19u && physical[2] == 11u);
        assert(used_callee == (UINT32_C(1) << 19));
        {
            const EspbJitIRLiveInterval one[] = {{0, 2, 1, 32, 0, 0}};
            const uint8_t no_call[] = {0};
            uint16_t one_order[1], one_active[1], one_spill[1], one_spill_count;
            uint8_t one_phys[1];
            uint32_t one_saved;
            assert(espb_riscv_ssa_allocate(
                one, 1, no_call, one_order, 1, one_active, 1,
                one_phys, 1, one_spill, 1, &one_spill_count, &one_saved));
            assert(one_spill_count == 0u && one_phys[0] == 11u);
        {
            const EspbJitIRLiveInterval pair_ranges[] = {
                {0, 8, 1, 64, 0, 0}, {1, 2, 1, 32, 0, 0}
            };
            const uint8_t pair_calls[] = {1, 0};
            const uint8_t pair_pool[] = {10, 11, 19, 20};
            uint16_t pair_order[2], pair_active[2], pair_spills[2], pair_spill_count;
            uint8_t pair_lo[2], pair_hi[2];
            uint32_t pair_saved;
            assert(espb_riscv_ssa_allocate_values(
                pair_ranges, 2, pair_calls, pair_pool, 4,
                (UINT32_C(1) << 19) | (UINT32_C(1) << 20),
                (UINT32_C(1) << 10) | (UINT32_C(1) << 11),
                pair_order, 2, pair_active, 2, pair_lo, pair_hi, 2,
                pair_spills, 2, &pair_spill_count, &pair_saved));
            assert(pair_spill_count == 1u && pair_spills[0] == 0u);
            assert(pair_lo[0] == ESPB_RISCV_SSA_NO_PHYS &&
                   pair_hi[0] == ESPB_RISCV_SSA_NO_PHYS);
            assert(pair_lo[1] == 19u && pair_hi[1] == ESPB_RISCV_SSA_NO_PHYS);
            assert(pair_saved == (UINT32_C(1) << 19));
            assert(espb_jit_ir_validate_allocation(
                pair_ranges, 2, pair_lo, pair_hi, pair_spills,
                ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_SPILL));
            {
                const uint8_t wide_call[] = {1};
                uint16_t wide_order[1], wide_active[1], wide_spills[1], wide_spill_count;
                uint8_t wide_lo[1], wide_hi[1];
                uint32_t wide_saved;
                assert(espb_riscv_ssa_allocate_native(
                    pair_ranges, 1, wide_call, wide_order, 1, wide_active, 1,
                    wide_lo, wide_hi, 1, wide_spills, 1,
                    &wide_spill_count, &wide_saved));
                assert(wide_spill_count == 0u);
                assert(wide_lo[0] == 19u && wide_hi[0] == 20u);
                assert(espb_jit_ir_validate_allocation(
                    pair_ranges, 1, wide_lo, wide_hi, wide_spills,
                    ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_SPILL));
                assert(!espb_riscv_ssa_allocate_values(
                    pair_ranges, 1, wide_call, pair_pool, 4,
                    (UINT32_C(1) << 19) | (UINT32_C(1) << 20),
                    (UINT32_C(1) << 30), wide_order, 1, wide_active, 1,
                    wide_lo, wide_hi, 1, wide_spills, 1,
                    &wide_spill_count, &wide_saved));
            }
        }
        }

        {
            const EspbJitIRLiveInterval call_ranges[] = {
                {0, 10, 1, 32, 0, 0}, {1, 3, 1, 32, 0, 0}
            };
            const uint8_t call_flags[] = {1, 0};
            const uint8_t call_pool[] = {10, 11, 19, 20};
            uint16_t call_order[2], call_active[2], call_spills[2], call_spill_count;
            uint8_t call_phys[2];
            uint32_t call_saved;
            assert(espb_riscv_ssa_allocate_i32(
                call_ranges, 2, call_flags, call_pool, 4,
                (UINT32_C(1) << 19) | (UINT32_C(1) << 20),
                true, 10, call_order, 2, call_active, 2, call_phys, 2,
                call_spills, 2, &call_spill_count, &call_saved));
            assert(call_spill_count == 0u);
            assert(call_phys[0] == 19u && call_phys[1] == 11u);
            assert(call_saved == (UINT32_C(1) << 19));
        }
        {
            EspbJitIRLiveInterval unsupported[] = {{0, 1, 1, 64, 0, 0}};
            const uint8_t one_call[] = {0}, one_pool[] = {11};
            uint16_t one_order[1], one_active[1], one_spill[1], one_spill_count;
            uint8_t one_phys[1];
            uint32_t one_saved;
            assert(!espb_riscv_ssa_allocate_i32(
                unsupported, 1, one_call, one_pool, 1, 0, false, 0,
                one_order, 1, one_active, 1, one_phys, 1, one_spill, 1,
                &one_spill_count, &one_saved));
        }
    }

    /* Xtensa SSA allocator: call-preserved pool and branch scratch. */
    {
        uint8_t pool[13], pool_count = 0;
        uint32_t preserved = 0, branch_scratch = 0;
        assert(espb_xtensa_ssa_build_pool(
            true, false, false, false, pool, 13, &pool_count,
            &preserved, &branch_scratch));
        assert(pool_count == 9u);
        assert((preserved & (UINT32_C(1) << 3)) == 0u);
        assert((preserved & (UINT32_C(1) << 4)) != 0u);
        assert((preserved & (UINT32_C(1) << 5)) != 0u);
        assert((preserved & (UINT32_C(1) << 7)) != 0u);
        bool saw_a2 = false, saw_a3 = false;
        for (uint8_t i = 0; i < pool_count; ++i) {
            if (pool[i] == 2u) saw_a2 = true;
            if (pool[i] == 3u) saw_a3 = true;
        }
        assert(!saw_a2 && !saw_a3);
        assert((branch_scratch & (UINT32_C(1) << 8)) != 0u);
        for (uint8_t p = 0; p < pool_count; ++p)
            assert(pool[p] != 2u && pool[p] != 3u && pool[p] != 6u &&
                   pool[p] != 10u && pool[p] != 11u);

        /* Leaf SSA allocation must also keep a6 reserved for Value[]. */
        assert(espb_xtensa_ssa_build_pool(
            false, true, false, true, pool, 13, &pool_count,
            &preserved, &branch_scratch));
        assert(pool_count == 9u);
        assert((preserved & (UINT32_C(1) << 6)) == 0u);
        assert((branch_scratch & (UINT32_C(1) << 2)) == 0u);
        assert((branch_scratch & (UINT32_C(1) << 8)) != 0u);
        for (uint8_t p = 0; p < pool_count; ++p)
            assert(pool[p] != 10u && pool[p] != 11u);
        for (uint8_t p = 0; p < pool_count; ++p) assert(pool[p] != 6u);
        assert(espb_xtensa_ssa_build_pool(
            true, false, false, false, pool, 13, &pool_count,
            &preserved, &branch_scratch));

        assert(espb_xtensa_ssa_build_pool(
            true, false, true, false, pool, 13, &pool_count,
            &preserved, &branch_scratch));
        assert((branch_scratch & (UINT32_C(1) << 8)) == 0u);
        assert(pool_count == 8u);
        for (uint8_t p = 0; p < pool_count; ++p)
            assert(pool[p] != 10u && pool[p] != 11u);
        {
            const EspbJitIRLiveInterval pair_ranges[] = {
                {0, 8, 1, 64, 0, 0}, {1, 2, 1, 32, 0, 0}
            };
            const uint8_t pair_calls[] = {1, 0};
            const uint8_t pair_branches[] = {0, 1};
            uint16_t pair_order[2], pair_active[2], pair_spills[2], pair_spill_count;
            uint8_t pair_lo[2], pair_hi[2];
            uint32_t pair_preserved;
            assert(espb_xtensa_ssa_build_pool(
                true, true, false, true, pool, 13, &pool_count,
                &preserved, &branch_scratch));
            assert(espb_xtensa_ssa_allocate_values(
                pair_ranges, 2, pair_calls, pair_branches, pool, pool_count,
                preserved, branch_scratch, pair_order, 2, pair_active, 2,
                pair_lo, pair_hi, 2, pair_spills, 2,
                &pair_spill_count, &pair_preserved));
            assert(pair_spill_count == 0u);
            assert(pair_lo[0] == 4u && pair_hi[0] == 5u);
            assert(pair_lo[1] == 12u && pair_hi[1] == ESPB_XTENSA_SSA_NO_PHYS);
            assert(pair_preserved == ((UINT32_C(1) << 4) | (UINT32_C(1) << 5)));
            assert(espb_jit_ir_validate_allocation(
                pair_ranges, 2, pair_lo, pair_hi, pair_spills,
                ESPB_XTENSA_SSA_NO_PHYS, ESPB_XTENSA_SSA_NO_SPILL));
        }
        {
            /* Call-live values must use ABI-preserved GPRs; if the pool
               has too few, the remaining values are spilled, never clobbered. */
            const EspbJitIRLiveInterval ranges[] = {
                {0, 8, 1, 32, 0, 0}, {1, 8, 1, 32, 0, 0}
            };
            const uint8_t calls[] = {1u, 1u};
            const uint8_t branches[] = {0u, 0u};
            const uint8_t small_pool[] = {4u, 10u};
            uint16_t order[2], active[2], spills[2], spill_count = 0u;
            uint8_t physical_lo[2], physical_hi[2];
            uint32_t used_preserved = 0u;
            assert(espb_xtensa_ssa_allocate_values(
                ranges, 2u, calls, branches, small_pool, 2u,
                UINT32_C(1) << 4, 0u, order, 2u, active, 2u,
                physical_lo, physical_hi, 2u, spills, 2u,
                &spill_count, &used_preserved));
            assert(spill_count == 1u);
            assert(physical_lo[0] == 4u &&
                   physical_lo[1] == ESPB_XTENSA_SSA_NO_PHYS);
            assert(physical_hi[0] == ESPB_XTENSA_SSA_NO_PHYS &&
                   physical_hi[1] == ESPB_XTENSA_SSA_NO_PHYS);
            assert(spills[0] == ESPB_XTENSA_SSA_NO_SPILL && spills[1] == 0u);
            assert(used_preserved == (UINT32_C(1) << 4));
        }
    }

    /* Compact dominators scale past one 64-bit frontier word. */
    {
        EspbJitIRBlock chain[96];
        uint8_t visited[96], edge[96];
        uint16_t stack[96], postorder[96], rpo[96], idom[96];
        for (uint16_t b = 0; b < 96u; ++b) {
            chain[b].succ0 = (b + 1u < 96u) ? (uint16_t)(b + 1u) :
                ESPB_JIT_IR_NO_BLOCK;
            chain[b].succ1 = ESPB_JIT_IR_NO_BLOCK;
            chain[b].extra_succ_count = 0u;
            for (uint8_t k = 0; k < ESPB_JIT_IR_MAX_EXTRA_SUCC; ++k)
                chain[b].extra_succ[k] = ESPB_JIT_IR_NO_BLOCK;
        }
        assert(espb_jit_ir_compute_cfg_idom_compact(
            chain, 96, visited, stack, edge, postorder, rpo, idom));
        assert(idom[0] == ESPB_JIT_IR_NO_BLOCK);
        for (uint16_t b = 1; b < 96u; ++b) assert(idom[b] == b - 1u);
    }

    /* Compact dominators cover a multi-way BR_TABLE terminator: every
       table case is a real successor for postorder, idom and preds. */
    {
        EspbJitIRBlock table_cfg[6];
        uint8_t visited[6], edge[6];
        uint16_t stack[6], postorder[6], rpo[6], idom[6];
        for (uint16_t b = 0; b < 6u; ++b) {
            table_cfg[b].succ0 = ESPB_JIT_IR_NO_BLOCK;
            table_cfg[b].succ1 = ESPB_JIT_IR_NO_BLOCK;
            table_cfg[b].extra_succ_count = 0u;
            for (uint8_t k = 0; k < ESPB_JIT_IR_MAX_EXTRA_SUCC; ++k)
                table_cfg[b].extra_succ[k] = ESPB_JIT_IR_NO_BLOCK;
        }
        /* entry: BR_TABLE -> cases 1,2,3; default 4 */
        table_cfg[0].succ0 = 4u;
        table_cfg[0].extra_succ_count = 3u;
        table_cfg[0].extra_succ[0] = 1u;
        table_cfg[0].extra_succ[1] = 2u;
        table_cfg[0].extra_succ[2] = 3u;
        for (uint16_t b = 1u; b <= 3u; ++b) table_cfg[b].succ0 = 5u;
        table_cfg[4].succ0 = 5u;
        assert(espb_jit_ir_compute_cfg_idom_compact(
            table_cfg, 6, visited, stack, edge, postorder, rpo, idom));
        assert(idom[1] == 0u && idom[2] == 0u && idom[3] == 0u);
        assert(idom[4] == 0u && idom[5] == 0u);
    }

    /* Allocation validator rejects overlapping physical-register reuse. */
    {
        const EspbJitIRLiveInterval overlap[] = {
            {0, 4, 1, 32, 0, 0}, {2, 6, 1, 32, 0, 0}
        };
        const uint8_t lo[] = {11, 11}, hi[] = {
            ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_PHYS
        };
        const uint16_t spills[] = {
            ESPB_RISCV_SSA_NO_SPILL, ESPB_RISCV_SSA_NO_SPILL
        };
        assert(!espb_jit_ir_validate_allocation(
            overlap, 2, lo, hi, spills,
            ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_SPILL));
    }


    /* Sub-slot intervals and RV32C hinted CFG allocator coalesce straight-line and loop PHIs. */
    {
        typedef struct {
            EspbJitIRDecodedInsn decoded;
        } SsaLeafRec;
        /* 06_ssa_leaf: SUB r0, r0, r1; ADD.IMM8 r0, r0, 7; END r0 */
        const SsaLeafRec leaf_recs[3] = {
            {{0x21u, 2u, 1u, {0u, 1u, 0u}, {0u, 0u}, {32u, 32u, 0u}, {32u, 0u}, 0u, -1, 0, {-1, -1, -1, -1, -1, -1}}},
            {{0x40u, 1u, 1u, {0u, 0u, 0u}, {0u, 0u}, {32u, 0u, 0u}, {32u, 0u}, 0u, -1, 0, {-1, -1, -1, -1, -1, -1}}},
            {{0x0Fu, 1u, 0u, {0u, 0u, 0u}, {0u, 0u}, {64u, 0u, 0u}, {0u, 0u}, 3u, -1, 0, {-1, -1, -1, -1, -1, -1}}}
        };
        EspbJitIRBlock blocks[4];
        uint8_t reachable[1], leaders[1], phi_queued[4], processed[4];
        uint16_t queue[4], insn_to_block[3], idom[4], phi_worklist[4]; EspbJitRegMask def_mask[4], phi_mask[4];
        uint16_t build_rpo[4];
        uint16_t phi_regs[8], current[2], out_values[8], frontier_blocks[16], frontier_marks[4];
        EspbJitRegMask use_masks[4], live_in_masks[4];
        uint32_t frontier_offsets[5], frontier_cursor[4];
        EspbJitIRInsn ir_insns[3];
        EspbJitIRInsnSemantics semantics[3];
        EspbJitIRPhi phis[8];
        EspbJitIRPhiInput phi_inputs[16];
        EspbJitIRValue values[16];
        uint8_t reg_types[2] = {1u, 1u}, reg_widths[2] = {32u, 32u};
        EspbJitIRBuildWorkspace ws = {
            .blocks = blocks, .block_capacity = 4u, .instruction_capacity = 3u,
            .reachable_insns_byte_capacity = 1u, .leaders_byte_capacity = 1u,
            .queue_capacity = 4u, .register_capacity = 2u, .out_value_capacity = 8u,
            .frontier_offset_capacity = 5u, .frontier_edge_capacity = 16u,
            .frontier_cursor_capacity = 4u, .frontier_mark_capacity = 4u,
            .reachable_insns = reachable, .leaders = leaders,
            .phi_queued = phi_queued, .processed = processed,
            .queue = queue, .insn_to_block = insn_to_block, .rpo_index = build_rpo, .idom = idom,
            .def_mask = def_mask, .phi_mask = phi_mask, .phi_worklist = phi_worklist,
            .phi_regs = phi_regs, .current = current, .out_values = out_values,
            .frontier_offsets = frontier_offsets, .frontier_cursor = frontier_cursor,
            .frontier_blocks = frontier_blocks, .frontier_marks = frontier_marks,
            .use_masks = use_masks, .live_in_masks = live_in_masks,
            .insns = ir_insns, .semantics = semantics,
            .phis = phis, .phi_capacity = 8u,
            .phi_inputs = phi_inputs, .phi_input_capacity = 16u,
            .values = values, .value_capacity = 16u
        };
        uint16_t bcount = 0u, vcount = 0u;
        EspbJitIR ir;
        assert(espb_jit_ir_build_ssa_strided(
            leaf_recs, sizeof(leaf_recs[0]), offsetof(SsaLeafRec, decoded),
            3u, 2u, mask_two(0u, 1u), reg_types, reg_widths, &ws, &bcount,
            &vcount, &ir));
        assert(bcount == 1u && vcount == 4u);
        uint8_t visited[4], stack_edge[4];
        uint16_t stack[4], postorder[4], rpo[4];
        uint32_t block_pos[4], pos_count = 0u;
        EspbJitIRLiveInterval intervals[16];
        uint8_t xcall[16] = {0}, phys_lo[16], phys_hi[16];
        uint16_t ord[16], act[16], spills[16], spill_count = 0u;
        uint32_t saved = 0u;
        assert(espb_jit_ir_compute_cfg_idom_compact(
            blocks, bcount, visited, stack, stack_edge, postorder, rpo, idom));
        assert(espb_jit_ir_build_rpo_subslot_intervals(
            &ir, rpo, 4u, block_pos, 4u, intervals, 16u, &pos_count));
        assert(espb_riscv_ssa_allocate_native_cfg(
            &ir, intervals, vcount, xcall, ord, 16u, act, 16u,
            phys_lo, phys_hi, 16u, spills, 16u, &spill_count, &saved));
        assert(spill_count == 0u && saved == 0u);
        assert(espb_jit_ir_validate_allocation(
            intervals, vcount, phys_lo, phys_hi, spills,
            ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_SPILL));
        /* Dying input r0 coalesces through v0 -> v2 -> v3 in a2 (12). */
        assert(phys_lo[0] == 12u && phys_lo[1] == 13u &&
               phys_lo[2] == 12u && phys_lo[3] == 12u);
    }

    /* Loop + PHI + liveness extension + RV32C coalesced allocator test. */
    {
        typedef struct { EspbJitIRDecodedInsn decoded; } LoopRec;
        /* r0 = 0; loop: if (r1) { r0 += r2; r1 -= 1; br loop; } end r0 */
        const LoopRec recs[6] = {
            {{0x16u, 0u, 1u, {0u, 0u, 0u}, {0u, 0u}, {0u, 0u, 0u}, {32u, 0u}, 0u, -1, 0, {-1, -1, -1, -1, -1, -1}}}, /* 0: r0 = 0 */
            {{0x03u, 1u, 0u, {1u, 0u, 0u}, {0u, 0u}, {32u, 0u, 0u}, {0u, 0u}, 2u, 3, 0, {-1, -1, -1, -1, -1, -1}}},  /* 1: br_if r1 -> 3 */
            {{0x0Fu, 1u, 0u, {0u, 0u, 0u}, {0u, 0u}, {64u, 0u, 0u}, {0u, 0u}, 3u, -1, 0, {-1, -1, -1, -1, -1, -1}}}, /* 2: end r0 */
            {{0x20u, 2u, 1u, {0u, 2u, 0u}, {0u, 0u}, {32u, 32u, 0u}, {32u, 0u}, 0u, -1, 0, {-1, -1, -1, -1, -1, -1}}},/* 3: r0 += r2 */
            {{0x41u, 1u, 1u, {1u, 0u, 0u}, {1u, 0u}, {32u, 0u, 0u}, {32u, 0u}, 0u, -1, 0, {-1, -1, -1, -1, -1, -1}}}, /* 4: r1 -= 1 */
            {{0x02u, 0u, 0u, {0u, 0u, 0u}, {0u, 0u}, {0u, 0u, 0u}, {0u, 0u}, 1u, 1, 0, {-1, -1, -1, -1, -1, -1}}},  /* 5: br -> 1 */
        };
        EspbJitIRBlock blocks[8];
        uint8_t reachable[1], leaders[1], phi_queued[8], processed[8];
        uint16_t queue[8], insn_to_block[6], idom[8], phi_worklist[8]; EspbJitRegMask def_mask[8], phi_mask[8];
        uint16_t build_rpo[8];
        uint16_t phi_regs[24], current[3], out_values[24], frontier_blocks[32], frontier_marks[8];
        EspbJitRegMask use_masks[8], live_in_masks[8];
        uint32_t frontier_offsets[9], frontier_cursor[8];
        EspbJitIRInsn ir_insns[6];
        EspbJitIRInsnSemantics semantics[6];
        EspbJitIRPhi phis[16];
        EspbJitIRPhiInput phi_inputs[32];
        EspbJitIRValue values[32];
        uint8_t reg_types[3] = {1u, 1u, 1u}, reg_widths[3] = {32u, 32u, 32u};
        EspbJitIRBuildWorkspace ws = {
            .blocks = blocks, .block_capacity = 8u, .instruction_capacity = 6u,
            .reachable_insns_byte_capacity = 1u, .leaders_byte_capacity = 1u,
            .queue_capacity = 8u, .register_capacity = 3u, .out_value_capacity = 24u,
            .frontier_offset_capacity = 9u, .frontier_edge_capacity = 32u,
            .frontier_cursor_capacity = 8u, .frontier_mark_capacity = 8u,
            .reachable_insns = reachable, .leaders = leaders,
            .phi_queued = phi_queued, .processed = processed,
            .queue = queue, .insn_to_block = insn_to_block, .rpo_index = build_rpo, .idom = idom,
            .def_mask = def_mask, .phi_mask = phi_mask, .phi_worklist = phi_worklist,
            .phi_regs = phi_regs, .current = current, .out_values = out_values,
            .frontier_offsets = frontier_offsets, .frontier_cursor = frontier_cursor,
            .frontier_blocks = frontier_blocks, .frontier_marks = frontier_marks,
            .use_masks = use_masks, .live_in_masks = live_in_masks,
            .insns = ir_insns, .semantics = semantics,
            .phis = phis, .phi_capacity = 16u,
            .phi_inputs = phi_inputs, .phi_input_capacity = 32u,
            .values = values, .value_capacity = 32u
        };
        uint16_t bcount = 0u, vcount = 0u;
        EspbJitIR ir;
        assert(espb_jit_ir_build_ssa_strided(
            recs, sizeof(recs[0]), offsetof(LoopRec, decoded),
            6u, 3u, mask_three(0u, 1u, 2u), reg_types, reg_widths, &ws,
            &bcount, &vcount, &ir));
        assert(bcount == 4u && ir.phi_count >= 2u);
        uint8_t visited[8], stack_edge[8];
        uint16_t stack[8], postorder[8], rpo[8];
        uint32_t block_pos[8], pos_count = 0u;
        EspbJitIRLiveInterval intervals[32];
        assert(espb_jit_ir_compute_cfg_idom_compact(
            blocks, bcount, visited, stack, stack_edge, postorder, rpo, idom));
        assert(espb_jit_ir_build_rpo_subslot_intervals(
            &ir, rpo, 8u, block_pos, 8u, intervals, 32u, &pos_count));
        uint64_t live_scratch[32], live_in[16], live_out[16];
        assert(espb_jit_ir_liveness(&ir, live_scratch, live_in, live_out));
        uint16_t value_groups[32];
        uint8_t group_conflicts[32u * 4u];
        uint64_t live_temp[4];
        const uint16_t conflict_stride = (uint16_t)((vcount + 7u) / 8u);
        for (uint16_t v = 0; v < vcount; ++v) value_groups[v] = v;
        assert(espb_jit_ir_build_group_interference(
            &ir, value_groups, vcount, group_conflicts, conflict_stride,
            live_scratch, 32u, live_in, live_out, 16u, live_temp, 4u));
        for (uint16_t g = 0; g < vcount; ++g) {
            assert(!(group_conflicts[(size_t)g * conflict_stride + (g >> 3)] &
                     (uint8_t)(1u << (g & 7u))));
        }
        for (uint16_t b = 0; b < bcount; ++b) {
            const uint32_t end_pos = (block_pos[b] + (uint32_t)blocks[b].insn_count + 1u) * 2u;
            uint64_t bits = live_out[b];
            while (bits != 0u) {
                const uint32_t v = (uint32_t)__builtin_ctzll(bits);
                if (v < vcount && intervals[v].last < end_pos) intervals[v].last = end_pos;
                bits &= bits - 1u;
            }
        }
        uint8_t xcall[32] = {0}, phys_lo[32], phys_hi[32];
        uint16_t ord[32], act[32], spills[32], spill_count = 0u;
        uint32_t saved = 0u;
        assert(espb_riscv_ssa_allocate_native_cfg(
            &ir, intervals, vcount, xcall, ord, 32u, act, 32u,
            phys_lo, phys_hi, 32u, spills, 32u, &spill_count, &saved));
        assert(spill_count == 0u && saved == 0u);
        assert(espb_jit_ir_validate_allocation(
            intervals, vcount, phys_lo, phys_hi, spills,
            ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_SPILL));
        /* Entry arg r2 must stay alive across backedge and never alias r0 or r1 PHIs. */
        const uint16_t r2_arg = ir_insns[3].operand[1];
        for (uint16_t p = 0; p < ir.phi_count; ++p) {
            const uint16_t phi_result = ir.phis[p].result;
            assert(phys_lo[phi_result] != phys_lo[r2_arg]);
            assert(group_conflicts[(size_t)phi_result * conflict_stride +
                                   (r2_arg >> 3)] &
                   (uint8_t)(1u << (r2_arg & 7u)));
        }
    }

    /* Xtensa PHI-group graph coloring must preserve holes between SSA versions. */
    {
        const EspbJitIRLiveInterval groups[3] = {
            {.first = 0u, .last = 10u, .width = 32u},
            {.first = 3u, .last = 7u, .width = 32u},
            {.first = 1u, .last = 1u, .width = 32u}
        };
        const uint8_t crosses_call[3] = {0u, 0u, 0u};
        const uint8_t crosses_branch[3] = {0u, 0u, 0u};
        /* Only groups 0 and 2 interfere. Group 1 lies in the hole between
           the two disjoint SSA versions belonging to group 0. */
        const uint8_t conflicts[3] = {0x04u, 0x00u, 0x01u};
        const uint8_t pool[2] = {3u, 4u};
        uint16_t order[3];
        uint8_t physical_lo[3], physical_hi[3];
        uint16_t spill_slots[3], spill_count = 0u;
        uint32_t used_preserved = 0u;
        assert(espb_xtensa_ssa_allocate_groups(
            groups, crosses_call, crosses_branch, 3u,
            conflicts, 1u, pool, 2u, 0u, 0u,
            order, 3u, physical_lo, physical_hi, 3u,
            spill_slots, 3u, &spill_count, &used_preserved,
            &(uint8_t){0u}));
        assert(physical_lo[0] == physical_lo[1]);
        assert(physical_lo[0] != physical_lo[2]);
        assert(physical_hi[0] == ESPB_XTENSA_SSA_NO_PHYS &&
               physical_hi[1] == ESPB_XTENSA_SSA_NO_PHYS &&
               physical_hi[2] == ESPB_XTENSA_SSA_NO_PHYS);
        assert(used_preserved == 0u);
        assert(spill_count == 0u);
    }

    /* Xtensa PHI groups spill as a whole 64-bit family when the graph cannot
       be colored. Every member of a PHI-connected group shares one 8-byte slot. */
    {
        const EspbJitIRLiveInterval groups[3] = {
            {.first = 0u, .last = 8u, .width = 64u},
            {.first = 1u, .last = 7u, .width = 64u},
            {.first = 2u, .last = 6u, .width = 64u}
        };
        const uint8_t crosses_call[3] = {0u, 0u, 0u};
        const uint8_t crosses_branch[3] = {0u, 0u, 0u};
        const uint8_t conflicts[3] = {0x06u, 0x05u, 0x03u};
        const uint8_t pool[4] = {3u, 4u, 5u, 7u};
        uint16_t order[3], spill_slots[3], spill_count = 0u;
        uint8_t physical_lo[3], physical_hi[3];
        uint32_t used_preserved = 0u;
        assert(espb_xtensa_ssa_allocate_groups(
            groups, crosses_call, crosses_branch, 3u,
            conflicts, 1u, pool, 4u, 0u, 0u,
            order, 3u, physical_lo, physical_hi, 3u,
            spill_slots, 3u, &spill_count, &used_preserved,
            &(uint8_t){0u}));
        assert(spill_count == 1u);
        uint8_t spilled = 0u, resident = 0u;
        for (uint8_t g = 0; g < 3u; ++g) {
            if (spill_slots[g] != ESPB_XTENSA_SSA_NO_SPILL) {
                spilled++;
                assert(spill_slots[g] == 0u);
                assert(physical_lo[g] == ESPB_XTENSA_SSA_NO_PHYS);
                assert(physical_hi[g] == ESPB_XTENSA_SSA_NO_PHYS);
            } else {
                resident++;
                assert(physical_lo[g] != ESPB_XTENSA_SSA_NO_PHYS);
                assert(physical_hi[g] != ESPB_XTENSA_SSA_NO_PHYS);
                assert(physical_lo[g] != physical_hi[g]);
            }
        }
        assert(spilled == 1u && resident == 2u);
    }

    /* Pair-pressure regression: both target allocators must reclaim two scalars.
       A 64-bit interval can reclaim two long-lived scalar registers instead
       of being spilled merely because the free-register count is one short. */
    {
        const EspbJitIRLiveInterval ranges[] = {
            {0u, 10u, 0u, 32u, 0u, 0u},
            {0u,  9u, 0u, 32u, 0u, 0u},
            {2u,  5u, 0u, 64u, 0u, 0u}
        };
        const uint8_t calls[] = {0u, 0u, 0u};
        const uint8_t branches[] = {0u, 0u, 0u};
        {
            const uint8_t pool[] = {3u, 4u};
            uint16_t order[3], active[3], spills[3], spill_count = 0u;
            uint8_t lo[3], hi[3];
            uint32_t preserved = 0u;
            assert(espb_xtensa_ssa_allocate_values(
                ranges, 3u, calls, branches, pool, 2u, 0u, 0u,
                order, 3u, active, 3u, lo, hi, 3u, spills, 3u,
                &spill_count, &preserved));
            assert(spill_count == 2u);
            assert(lo[2] != ESPB_XTENSA_SSA_NO_PHYS &&
                   hi[2] != ESPB_XTENSA_SSA_NO_PHYS && lo[2] != hi[2]);
            assert(spills[0] != ESPB_XTENSA_SSA_NO_SPILL &&
                   spills[1] != ESPB_XTENSA_SSA_NO_SPILL);
            assert(espb_jit_ir_validate_allocation(
                ranges, 3u, lo, hi, spills,
                ESPB_XTENSA_SSA_NO_PHYS, ESPB_XTENSA_SSA_NO_SPILL));
        }
        {
            const uint8_t pool[] = {12u, 13u};
            uint16_t order[3], active[3], spills[3], spill_count = 0u;
            uint8_t lo[3], hi[3];
            uint32_t saved = 0u;
            assert(espb_riscv_ssa_allocate_values_hinted(
                NULL, ranges, 3u, calls, pool, 2u, 0u, 0u,
                order, 3u, active, 3u, lo, hi, 3u, spills, 3u,
                &spill_count, &saved));
            assert(spill_count == 2u);
            assert(lo[2] != ESPB_RISCV_SSA_NO_PHYS &&
                   hi[2] != ESPB_RISCV_SSA_NO_PHYS && lo[2] != hi[2]);
            assert(spills[0] != ESPB_RISCV_SSA_NO_SPILL &&
                   spills[1] != ESPB_RISCV_SSA_NO_SPILL);
            assert(espb_jit_ir_validate_allocation(
                ranges, 3u, lo, hi, spills,
                ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_SPILL));
        }
    }

    /* A whole live I64 pair is one spill object: reclaiming it for a
       shorter I64 must consume one 8-byte spill slot, not two scalar slots. */
    {
        const EspbJitIRLiveInterval ranges[] = {
            {0u, 10u, 0u, 64u, 0u, 0u},
            {2u,  5u, 0u, 64u, 0u, 0u}
        };
        const uint8_t calls[] = {0u, 0u};
        const uint8_t branches[] = {0u, 0u};
        {
            const uint8_t pool[] = {3u, 4u};
            uint16_t order[2], active[2], spills[2], spill_count = 0u;
            uint8_t lo[2], hi[2];
            uint32_t preserved = 0u;
            assert(espb_xtensa_ssa_allocate_values(
                ranges, 2u, calls, branches, pool, 2u, 0u, 0u,
                order, 2u, active, 2u, lo, hi, 2u, spills, 2u,
                &spill_count, &preserved));
            assert(spill_count == 1u);
            assert(lo[0] == ESPB_XTENSA_SSA_NO_PHYS &&
                   hi[0] == ESPB_XTENSA_SSA_NO_PHYS);
            assert(spills[0] == 0u &&
                   lo[1] != ESPB_XTENSA_SSA_NO_PHYS &&
                   hi[1] != ESPB_XTENSA_SSA_NO_PHYS &&
                   lo[1] != hi[1]);
            assert(espb_jit_ir_validate_allocation(
                ranges, 2u, lo, hi, spills,
                ESPB_XTENSA_SSA_NO_PHYS, ESPB_XTENSA_SSA_NO_SPILL));
        }
        {
            const uint8_t pool[] = {12u, 13u};
            uint16_t order[2], active[2], spills[2], spill_count = 0u;
            uint8_t lo[2], hi[2];
            uint32_t saved = 0u;
            assert(espb_riscv_ssa_allocate_values_hinted(
                NULL, ranges, 2u, calls, pool, 2u, 0u, 0u,
                order, 2u, active, 2u, lo, hi, 2u, spills, 2u,
                &spill_count, &saved));
            assert(spill_count == 1u);
            assert(lo[0] == ESPB_RISCV_SSA_NO_PHYS &&
                   hi[0] == ESPB_RISCV_SSA_NO_PHYS);
            assert(spills[0] == 0u &&
                   lo[1] != ESPB_RISCV_SSA_NO_PHYS &&
                   hi[1] != ESPB_RISCV_SSA_NO_PHYS &&
                   lo[1] != hi[1]);
            assert(espb_jit_ir_validate_allocation(
                ranges, 2u, lo, hi, spills,
                ESPB_RISCV_SSA_NO_PHYS, ESPB_RISCV_SSA_NO_SPILL));
        }
    }

    puts("ESPB JIT IR liveness tests: PASS");
    return 0;
}
