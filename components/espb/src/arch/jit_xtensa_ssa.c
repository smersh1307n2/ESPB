/*
 * espb component
 * Copyright (C) 2025 Smersh
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
/*
 * Xtensa (ESP32, windowed ABI) SSA physical-register JIT backend.
 *
 * Mirrors the RISC-V SSA backend: the shared ISA-neutral frontend
 * (espb_jit_ssa_pipeline.h) decodes the bytecode, builds pruned SSA with
 * liveness-extended intervals, and the shared linear-scan allocator assigns
 * physical registers; this file lowers the SSA IR to Xtensa machine code.
 *
 * Register model (windowed ABI, call8; a2-a7 verified to survive calls):
 *   a0        return address of THIS function (untouched)
 *   a1        stack pointer (shared by all windows; frame base for spills)
 *   a2        entry: instance (public) / instance (internal)
 *   a3        entry: v_regs base (public) / 0 mode discriminator (internal)
 *   a4-a7     internal-ABI argument homes (preserved across calls)
 *   a2, a3    call-crossing value homes (preserved across calls)
 *   a10, a11  exit staging: the result written to v_regs[0] by the epilogue
 *             and read from a10/a11 by direct internal-ABI callers
 *   a8, a9    emitter scratch (literal pool L32R target, cycle break, temps)
 *   a10-a15   call-clobbered: helper args / direct-call staging / scratch
 *   a13       emitter scratch (never hosts a live value)
 *   a15       v_regs base inside the body, reloaded from the frame after
 *             every call (a15 is clobbered by callees)
 *
 * Values live across calls are kept in a2/a3 or spilled to the frame: the
 * outgoing-argument staging of every helper/direct call overwrites a10-a15.
 *
 * Frame layout (the BOTTOM 32 bytes [a1, a1+32) hold the caller's a0-a3 on
 * window overflow; the TOP 32 bytes [a1+frame-32, a1+frame) hold this
 * function's own a4-a7 on its window overflow; data lives strictly between):
 *   [32 .. 32+spill_bytes)      spill slots (8 bytes each)
 *   VREGS_OFF = 32+spill_bytes  saved v_regs base (always written)
 *   INST_OFF  = 32+spill_bytes+4 saved instance pointer
 *   CX_OFF    = 32+spill_bytes+8 8-byte cmpxchg expected-value scratch
 */
#include "espb_interpreter_common_types.h"
#include "espb_jit_analysis.h"
#include "espb_jit_opcode_info.h"
#include "espb_jit_ir.h"
#include "../espb_jit_ssa_alloc.h"
#include "espb_api.h"
#include "espb_interpreter_runtime_oc.h"
#include "espb_jit_dispatcher.h"
#include "espb_jit_import_call.h"
#include "espb_jit_indirect_ptr.h"
#include "espb_jit_globals.h"
#include "espb_jit_helpers.h"
#include "espb_exec_memory.h"
#include "espb_heap_manager.h"
#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "esp_memory_utils.h"
#include "esp_log.h"

/* The emitter header uses these diagnostics; keep them available even when
   SSA debug logging is compiled out. */
static const char* TAG = "espb_jit_xtensa_ssa";
#ifndef ESPB_JIT_DEBUG
#define ESPB_JIT_DEBUG 0
#endif
#if ESPB_JIT_DEBUG
#define JIT_LOGI ESP_LOGI
#define JIT_LOGD ESP_LOGD
#define JIT_LOGW ESP_LOGW
#else
#define JIT_LOGI(tag, fmt, ...) ((void)0)
#define JIT_LOGD(tag, fmt, ...) ((void)0)
#define JIT_LOGW(tag, fmt, ...) ((void)0)
#endif

#include "arch/jit_xtensa_emit.h"
#include "arch/jit_xtensa_helpers.h"

#if ESPB_JIT_DEBUG
#define XTENSA_JIT_LOGD(...) do { printf(__VA_ARGS__); } while (0)
#else
#define XTENSA_JIT_LOGD(...) ((void)0)
#endif

#define XTENSA_SSA_REJECT() do { \
    XTENSA_JIT_LOGD("[SSA-REJECT-XT] func=%u line=%u\n", (unsigned)func_idx, (unsigned)__LINE__); \
    return false; \
} while (0)

/* Same structural limits as the RISC-V SSA backend so generated code stays
   compact and the shared pipeline bounds hold. */
#define XTENSA_SSA_MAX_INSNS 288
#define XTENSA_SSA_MAX_BLOCKS 64
#define XTENSA_SSA_MAX_REGS 64
#define XTENSA_SSA_MAX_VALUES 512
#define XTENSA_SSA_MAX_PHIS 256
#define XTENSA_SSA_MAX_PHI_INPUTS 512
#define XTENSA_SSA_MAX_FRONTIER 256
#define XTENSA_SSA_MAX_PATCHES 512
#define ESPB_JIT_SSA_HEXDEBUG 0
#define XTENSA_SSA_MAX_MOVES 64

/* Window-overflow save areas: bottom 32 (caller's a0-a3) and top 32
   (this function's a4-a7) of every frame. */
#define XT_SAVE_AREA 32u

/* Windowed ABI registers. */
#define XT_A1 1u   /* sp / frame base */
#define XT_A2 2u   /* call-crossing value home (preserved across calls) */
#define XT_A3 3u   /* call-crossing value home (preserved across calls) */
#define XT_A8 8u   /* emitter scratch (l32r target, cycle break) */
#define XT_A9 9u   /* emitter scratch */
#define XT_A10 10u /* helper argument 0 */
#define XT_A11 11u /* helper argument 1 */
#define XT_A12 12u /* helper argument 2 */
#define XT_A13 13u /* emitter scratch */
#define XT_A14 14u /* helper argument 4 */
#define XT_A15 15u /* v_regs base inside the body */

/* Frame layout offsets (computed per function; spill slots start at 0). */

typedef struct {
    uint8_t is_spill;
    uint8_t phys_reg;
    uint16_t spill_off;
} XtensaSsaLoc;

typedef struct {
    XtensaSsaLoc dst;
    XtensaSsaLoc src;
} XtensaSsaMove;

typedef struct {
    EspbJitIRBuildWorkspace ws;
    EspbJitAnalysisInsn *insns;
    EspbJitIRBlock blocks[XTENSA_SSA_MAX_BLOCKS];
    uint8_t reachable_insns[XTENSA_SSA_MAX_INSNS / 8u],
            leaders[XTENSA_SSA_MAX_INSNS / 8u],
            initialized[XTENSA_SSA_MAX_INSNS / 8u];
    uint8_t phi_queued[XTENSA_SSA_MAX_BLOCKS], processed[XTENSA_SSA_MAX_BLOCKS];
    uint16_t queue[XTENSA_SSA_MAX_INSNS], insn_to_block[XTENSA_SSA_MAX_INSNS];
    uint16_t idom[XTENSA_SSA_MAX_BLOCKS];
    uint8_t cfg_visited[XTENSA_SSA_MAX_BLOCKS], cfg_stack_edge[XTENSA_SSA_MAX_BLOCKS];
    uint16_t cfg_stack[XTENSA_SSA_MAX_BLOCKS], cfg_postorder[XTENSA_SSA_MAX_BLOCKS];
    uint16_t rpo_index[XTENSA_SSA_MAX_BLOCKS];
    EspbJitRegMask def_mask[XTENSA_SSA_MAX_BLOCKS], phi_mask[XTENSA_SSA_MAX_BLOCKS];
    uint16_t phi_worklist[XTENSA_SSA_MAX_BLOCKS];
    uint16_t phi_regs[XTENSA_SSA_MAX_PHIS];
    uint16_t current[XTENSA_SSA_MAX_REGS];
    uint16_t *out_values;
    uint32_t frontier_offsets[XTENSA_SSA_MAX_BLOCKS + 1u];
    uint32_t frontier_cursor[XTENSA_SSA_MAX_BLOCKS];
    uint16_t frontier_blocks[XTENSA_SSA_MAX_FRONTIER];
    uint16_t frontier_marks[XTENSA_SSA_MAX_BLOCKS];
    EspbJitRegMask use_masks[XTENSA_SSA_MAX_BLOCKS], live_in_masks[XTENSA_SSA_MAX_BLOCKS];
    EspbJitIRInsn ir_insns[XTENSA_SSA_MAX_INSNS];
    EspbJitIRInsnSemantics semantics[XTENSA_SSA_MAX_INSNS];
    EspbJitIRPhi phis[XTENSA_SSA_MAX_PHIS];
    EspbJitIRPhiInput phi_inputs[XTENSA_SSA_MAX_PHI_INPUTS];
    EspbJitIRValue values[XTENSA_SSA_MAX_VALUES];
    uint8_t register_types[XTENSA_SSA_MAX_REGS], register_widths[XTENSA_SSA_MAX_REGS];
    uint32_t block_positions[XTENSA_SSA_MAX_BLOCKS];
    EspbJitIRLiveInterval intervals[XTENSA_SSA_MAX_VALUES];
    uint16_t order[XTENSA_SSA_MAX_VALUES], active[XTENSA_SSA_MAX_VALUES];
    uint16_t spill_slots[XTENSA_SSA_MAX_VALUES];
    uint8_t physical_lo[XTENSA_SSA_MAX_VALUES], physical_hi[XTENSA_SSA_MAX_VALUES];
    uint8_t crosses_call[XTENSA_SSA_MAX_VALUES];
    uint8_t vregs_resident[XTENSA_SSA_MAX_VALUES];
    uint16_t use_counts[XTENSA_SSA_MAX_VALUES];
    uint8_t const_kind[XTENSA_SSA_MAX_VALUES];
    uint8_t is_remat[XTENSA_SSA_MAX_VALUES];
    int32_t remat_val[XTENSA_SSA_MAX_VALUES];
    XtensaLiteralPool *pool;
    uint8_t insn_fused_cmp[XTENSA_SSA_MAX_INSNS];
    uint64_t in_mask[XTENSA_SSA_MAX_INSNS];
    uint32_t block_native_off[XTENSA_SSA_MAX_BLOCKS];
    struct {
        uint32_t patch_off;
        uint16_t target_block; /* UINT16_MAX = shared epilogue */
        uint8_t is_cond;       /* 1 = Bcc/BZ imm8, 0 = j imm18 */
    } *patches;
    uint16_t patch_count;
    uint8_t has_call;
    uint8_t use_a15;
    uint16_t direct_call_sites;
} XtensaSsaCompileScratch;

/* Keep the large workspace arrays in independent heap blocks. The aggregate
 * scratch structure otherwise requires one >80 KiB contiguous 8-bit block,
 * even though the target may have enough total free heap split across regions. */
static void xtensa_ssa_scratch_free(XtensaSsaCompileScratch *sc)
{
    if (!sc) return;
    heap_caps_free(sc->insns);
    heap_caps_free(sc->out_values);
    heap_caps_free(sc->patches);
    heap_caps_free(sc);
}

/* Arch hook shared with the RISC-V backend: the Xtensa workspace is allocated
 * per compile call and freed by xtensa_ssa_scratch_free(), so there is nothing
 * cached to release here. */
void espb_jit_ssa_scratch_release(void)
{
}

/* Xtensa native pool: internal-ABI argument registers first (a4-a7) so entry
   arguments land in them, then the remaining call-preserving a2-a3, then the
   call-clobbered a10-a12/a14 (non-crossing values only). a0/a1/a8/a9/a13/a15
   stay reserved for the ABI and the emitter. */
__attribute__((noinline))
static bool xtensa_ssa_alloc_core(
    const EspbJitIR *ir,
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call, const uint8_t *skip_mask, const uint16_t *use_counts, bool allow_a15,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    static const uint8_t pool[11] = { 4, 5, 6, 7, 2, 3, 10, 11, 12, 14, 15 };
    /* Windowed CALL8 preserves all six caller registers a2-a7 (0xFC).
       For leaf functions (no call-crossing values), pass 0 so entry args
       prefer a4-a7 in pool order for zero-shuffle internal ABI entry. */
    bool any_cross = false;
    for (uint16_t v = 0; v < value_count; ++v) {
        if ((!skip_mask || !skip_mask[v]) && crosses_call[v]) { any_cross = true; break; }
    }
    return espb_jit_ssa_allocate_values_hinted_skip_u(
        ir, intervals, value_count, crosses_call, skip_mask, use_counts, pool,
        (allow_a15 && !any_cross) ? 11u : 10u,
        any_cross ? 0x000000FCu : 0u,
        0u, order, order_capacity, active, active_capacity,
        physical_lo, physical_hi, physical_capacity, spill_slots,
        spill_capacity, out_spill_count, out_used_callee_saved);
}

__attribute__((noinline))
static uint16_t xtensa_pack_spill_slots(XtensaSsaCompileScratch *sc,
                                        uint16_t value_count, uint16_t spill_count) {
    uint32_t slot_end[117];
    uint16_t packed = 0u;
    for (uint16_t oi = 0; oi < value_count; ++oi) {
        const uint16_t v = sc->order[oi];
        if (sc->is_remat[v] || sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) continue;
        const uint32_t vs = sc->intervals[v].first;
        uint16_t chosen = UINT16_MAX;
        for (uint16_t s = 0; s < packed; ++s) {
            if (vs > slot_end[s] && (vs - slot_end[s]) > 1u) { chosen = s; break; }
        }
        if (chosen == UINT16_MAX) {
            if (packed >= spill_count) return spill_count;
            chosen = packed++;
        }
        sc->active[v] = chosen;
        slot_end[chosen] = sc->intervals[v].last;
    }
    if (packed > 0u && packed < spill_count) {
        for (uint16_t oi = 0; oi < value_count; ++oi) {
            const uint16_t v = sc->order[oi];
            if (!sc->is_remat[v] && sc->physical_lo[v] == ESPB_JIT_SSA_NO_PHYS)
                sc->spill_slots[v] = sc->active[v];
        }
        return packed;
    }
    return spill_count;
}

static inline bool espb_xtensa_ssa_allocate_native_cfg(
    const EspbJitIR *ir,
    const EspbJitIRLiveInterval *intervals, uint16_t value_count,
    const uint8_t *crosses_call,
    uint16_t *order, uint16_t order_capacity,
    uint16_t *active, uint16_t active_capacity,
    uint8_t *physical_lo, uint8_t *physical_hi, uint16_t physical_capacity,
    uint16_t *spill_slots, uint16_t spill_capacity,
    uint16_t *out_spill_count, uint32_t *out_used_callee_saved)
{
    return xtensa_ssa_alloc_core(
        ir, intervals, value_count, crosses_call, NULL, NULL, false,
        order, order_capacity, active, active_capacity,
        physical_lo, physical_hi, physical_capacity,
        spill_slots, spill_capacity, out_spill_count, out_used_callee_saved);
}

static int8_t xtensa_b4const_idx(int32_t imm) {
    static const int16_t b4c[16] = {
        -1, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 32, 64, 128, 256
    };
    for (int8_t i = 0; i < 16; ++i) {
        if (imm == b4c[i]) return i;
    }
    return -1;
}

static bool xtensa_ssa_direct_arg_reg(uint8_t r) {
    return (r >= 4u && r <= 7u);
}

static bool xtensa_ssa_opcode_may_call(uint8_t opcode) {
    switch (opcode) {
        case 0x0A: /* CALL */
        case 0x1E: case 0x1F: /* LD/ST_GLOBAL helpers */
        case 0x8F: /* ALLOCA helper */
        case 0x33: case 0x34: case 0x36: case 0x37: /* DIV/REM.I64 helpers */
        case 0x53: case 0x54: case 0x55: case 0x56: /* DIV/REM.I64.IMM8 helpers */
        case 0xD7: case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC:
        case 0xDD: case 0xDE: case 0xDF: /* ATOMIC I32: helper calls */
        case 0xEC: case 0xED: /* ATOMIC.LOAD/STORE.I64 */
        case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5:
        case 0xF6: /* ATOMIC I64 RMW/CMPXCHG */
        case 0x09: /* CALL_IMPORT */
        case 0x0B: case 0x0D: /* CALL_INDIRECT[_PTR] */
        case 0x1D: /* LD_GLOBAL_ADDR */
        case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65:
        case 0x67: /* F32 arithmetic/sqrt */
        case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D:
        case 0x6F: /* F64 arithmetic/sqrt */
        case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xA8: case 0xA9:
        case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5:
            /* float/int conversions */
        case 0xCC: case 0xCD: case 0xCE: case 0xCF: /* CMP.I64 signed */
        case 0xD0: case 0xD1: case 0xD2: case 0xD3: /* CMP.I64 unsigned */
        case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
        case 0xE6: case 0xE7: case 0xE8: case 0xE9: case 0xEA: case 0xEB:
            /* F32/F64 comparisons */
        case 0xFC: /* PREFIX: extended ops via helpers */
            return true;
        default:
            return false;
    }
}

/* ---- small emit helpers ---- */


static void ssa_emit_li32(XtensaJitContext *ctx, XtensaLiteralPool *pool, uint8_t rd, int32_t imm);
static inline void xt_mov(XtensaJitContext *ctx, uint8_t dst, uint8_t src) {
    if (dst != src) emit_mov_n(ctx, dst, src);
}

/* ---- value homes ---- */

static uint8_t ssa_read_lo(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                           uint16_t v, uint8_t scratch_reg) {
    if (sc->is_remat[v]) {
        ssa_emit_li32(ctx, sc->pool, scratch_reg, sc->remat_val[v]);
        return scratch_reg;
    }
    const uint8_t resident = sc->vregs_resident[v];
    if (resident != 0u) {
        emit_l32i(ctx, scratch_reg, XT_A15, (uint16_t)((resident - 1u) * 8u));
        return scratch_reg;
    }
    if (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) return sc->physical_lo[v];
    emit_l32i(ctx, scratch_reg, XT_A1, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[v] * 8u));
    return scratch_reg;
}

static uint8_t ssa_read_hi(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                           uint16_t v, uint8_t scratch_reg) {
    if (sc->is_remat[v]) {
        emit_movi_n(ctx, scratch_reg, 0);
        return scratch_reg;
    }
    const uint8_t resident = sc->vregs_resident[v];
    if (resident != 0u) {
        emit_l32i(ctx, scratch_reg, XT_A15, (uint16_t)((resident - 1u) * 8u + 4u));
        return scratch_reg;
    }
    if (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) return sc->physical_hi[v];
    emit_l32i(ctx, scratch_reg, XT_A1, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[v] * 8u + 4u));
    return scratch_reg;
}

static uint8_t ssa_dest_lo(const XtensaSsaCompileScratch *sc, uint16_t v, uint8_t scratch_reg) {
    return (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) ? sc->physical_lo[v] : scratch_reg;
}

static uint8_t ssa_dest_hi(const XtensaSsaCompileScratch *sc, uint16_t v, uint8_t scratch_reg) {
    return (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) ? sc->physical_hi[v] : scratch_reg;
}

static void ssa_commit_lo(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                          uint16_t v, uint8_t reg) {
    const uint8_t resident = sc->vregs_resident[v];
    if (resident != 0u) {
        emit_s32i(ctx, reg, XT_A15, (uint16_t)((resident - 1u) * 8u));
        return;
    }
    if (sc->physical_lo[v] == ESPB_JIT_SSA_NO_PHYS) {
        emit_s32i(ctx, reg, XT_A1, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[v] * 8u));
    } else if (sc->physical_lo[v] != reg) {
        xt_mov(ctx, sc->physical_lo[v], reg);
    }
}

static void ssa_commit_hi(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                          uint16_t v, uint8_t reg) {
    const uint8_t resident = sc->vregs_resident[v];
    if (resident != 0u) {
        emit_s32i(ctx, reg, XT_A15, (uint16_t)((resident - 1u) * 8u + 4u));
        return;
    }
    if (sc->physical_lo[v] == ESPB_JIT_SSA_NO_PHYS) {
        emit_s32i(ctx, reg, XT_A1, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[v] * 8u + 4u));
    } else if (sc->physical_hi[v] != reg) {
        xt_mov(ctx, sc->physical_hi[v], reg);
    }
}

/* Read a value and normalize it into `temp` (a non-pool register: a8/a9/a13),
   so later writes to destination homes cannot clobber the source. */
static uint8_t xt_read_n(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                         uint16_t v, bool hi, uint8_t temp) {
    uint8_t r = hi ? ssa_read_hi(ctx, sc, v, temp) : ssa_read_lo(ctx, sc, v, temp);
    if (r != temp) xt_mov(ctx, temp, r);
    return temp;
}

/* 32-bit materialization into any register (MOVI / MOVI.N / L32R pool). */
static void ssa_emit_li32(XtensaJitContext *ctx, XtensaLiteralPool *pool, uint8_t rd, int32_t imm) {
    emit_load_imm32(ctx, pool, rd, (uint32_t)imm);
}

/* BZ form selectors (gas-verified). */
enum {
    XT_BZ_BEQZ_SEL = 1,
    XT_BZ_BNEZ_SEL = 5,
    XT_BZ_BLTZ_SEL = 9,
    XT_BZ_BGEZ_SEL = 0xD
};

/* Bcc condition nibbles: BEQ=1, BNE=9, BLT=2, BGE=A, BLTU=3, BGEU=B.
   Inverse = nibble ^ 8. */
enum {
    XT_CC_BEQ = 1, XT_CC_BNE = 9, XT_CC_BLT = 2,
    XT_CC_BGE = 0xA, XT_CC_BLTU = 3, XT_CC_BGEU = 0xB
};

static void ssa_reload_vregs_base(XtensaJitContext *ctx, int16_t vregs_off) {
    emit_l32i(ctx, XT_A15, XT_A1, (uint16_t)vregs_off);
}

/* Commit a 64-bit return pair (a10=lo, a11=hi) without clobbering a11 when
   the destination lo register is a11. */
static void xt_commit_pair_a10_a11(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                                   uint16_t res) {
    const uint8_t pd_lo = ssa_dest_lo(sc, res, XT_A9);
    const uint8_t pd_hi = ssa_dest_hi(sc, res, XT_A13);
    if (pd_lo == XT_A11 && pd_hi == XT_A10) {
        xt_mov(ctx, XT_A8, XT_A10);
        xt_mov(ctx, pd_hi, XT_A11);
        xt_mov(ctx, pd_lo, XT_A8);
    } else if (pd_lo == XT_A11) {
        xt_mov(ctx, pd_hi, XT_A11);
        xt_mov(ctx, pd_lo, XT_A10);
    } else {
        xt_mov(ctx, pd_lo, XT_A10);
        xt_mov(ctx, pd_hi, XT_A11);
    }
    ssa_commit_lo(ctx, sc, res, pd_lo);
    ssa_commit_hi(ctx, sc, res, pd_hi);
}

/* Emit inline 64-bit multiply: (lo,hi) = a*b using MULL + MULUH. */
static void xt_emit_mul64_vals(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                               uint16_t v0, uint16_t v1, uint16_t res,
                               uint8_t t4, uint16_t vregs_off, bool imm_b, int8_t simm_b) {
    const bool a64 = (sc->intervals[v0].width == 64u);
    const bool b64 = imm_b ? (simm_b < 0) : (sc->intervals[v1].width == 64u);
    const bool need_a15 = (a64 || b64) && (t4 == XT_A15);
    const uint8_t a_lo = xt_read_n(ctx, sc, v0, false, XT_A8);
    uint8_t b_lo;
    if (imm_b) {
        emit_movi_n(ctx, XT_A9, (int16_t)simm_b);
        b_lo = XT_A9;
    } else {
        b_lo = xt_read_n(ctx, sc, v1, false, XT_A9);
    }
    /* Compute hi into a13 first while a8/a9 keep a_lo/b_lo. */
    emit_muluh3(ctx, XT_A13, a_lo, b_lo);
    if (a64) {
        const uint8_t a_hi = xt_read_n(ctx, sc, v0, true, t4);
        emit_mull3(ctx, t4, a_hi, b_lo);
        emit_add3(ctx, XT_A13, XT_A13, t4);
    }
    if (b64) {
        if (imm_b) {
            emit_sub3(ctx, XT_A13, XT_A13, a_lo);
        } else {
            if (need_a15) ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
            const uint8_t b_hi = xt_read_n(ctx, sc, v1, true, t4);
            emit_mull3(ctx, t4, a_lo, b_hi);
            emit_add3(ctx, XT_A13, XT_A13, t4);
        }
    }
    if (need_a15) ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
    emit_mull3(ctx, XT_A8, a_lo, b_lo);
    ssa_commit_lo(ctx, sc, res, XT_A8);
    ssa_commit_hi(ctx, sc, res, XT_A13);
}

/* Emit inline 64-bit variable shift (0x3B SHL, 0x3C SHR, 0x3D USHR).
   Uses SSL/SSR + SRC + SLL/SRL/SRA; exact for all shift counts 0..63. */
static void xt_emit_shift64_inline(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                                   uint8_t op, uint16_t v0, uint16_t v1, uint16_t res,
                                   bool *ok) {
    const uint8_t a_lo = xt_read_n(ctx, sc, v0, false, XT_A8);
    uint8_t a_hi;
    if (sc->intervals[v0].width == 64u) {
        a_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
    } else {
        emit_movi_n(ctx, XT_A13, 0);
        a_hi = XT_A13;
    }
    const uint8_t sh_src = xt_read_n(ctx, sc, v1, false, XT_A9);
    emit_extui(ctx, XT_A9, sh_src, 0u, 6u);
    if (op == 0x3Bu) emit_ssl(ctx, XT_A9);
    else emit_ssr(ctx, XT_A9);
    /* a9 is masked to 0..63, so signed BGEI a9, 32 (b4const[12]) matches >=u 32. */
    const uint32_t bge_off = emit_bi_s(ctx, 0xE6u, XT_A9, 12u);
    if (op == 0x3Bu) {
        emit_src(ctx, XT_A13, a_hi, a_lo);
        emit_sll_sar(ctx, XT_A8, a_lo);
    } else if (op == 0x3Cu) {
        emit_src(ctx, XT_A8, a_hi, a_lo);
        emit_sra_sar(ctx, XT_A13, a_hi);
    } else {
        emit_src(ctx, XT_A8, a_hi, a_lo);
        emit_srl_sar(ctx, XT_A13, a_hi);
    }
    const uint32_t jend_off = (uint32_t)ctx->offset;
    emit_j_placeholder(ctx);
    if (!patch_bcc_signed_at(ctx, bge_off, (int32_t)ctx->offset)) { *ok = false; return; }
    if (op == 0x3Bu) {
        emit_sll_sar(ctx, XT_A13, a_lo);
        emit_movi_n(ctx, XT_A8, 0);
    } else if (op == 0x3Cu) {
        emit_sra_sar(ctx, XT_A8, a_hi);
        emit_srai(ctx, XT_A13, a_hi, 31u);
    } else {
        emit_srl_sar(ctx, XT_A8, a_hi);
        emit_movi_n(ctx, XT_A13, 0);
    }
    patch_j_at(ctx, jend_off, (int32_t)(ctx->offset - jend_off - 3u));
    ssa_commit_lo(ctx, sc, res, XT_A8);
    ssa_commit_hi(ctx, sc, res, XT_A13);
}

/* i32 XOR/OR/AND against a 32-bit constant (L32R loads directly into a13). */
static void ssa_emit_xor_i32(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                             uint8_t rd, uint8_t rs, int32_t c) {
    if (c == 0) {
        xt_mov(ctx, rd, rs);
        return;
    }
    if (c == -1) {
        emit_movi_n(ctx, XT_A13, -1);
        emit_xor3(ctx, rd, rs, XT_A13);
        return;
    }
    ssa_emit_li32(ctx, pool, XT_A13, c);
    emit_xor3(ctx, rd, rs, XT_A13);
}

/* i32 AND against a 32-bit constant. */
static void ssa_emit_and_i32(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                             uint8_t rd, uint8_t rs, int32_t c) {
    if (c == -1) {
        xt_mov(ctx, rd, rs);
        return;
    }
    if (c == 0) {
        emit_movi_n(ctx, rd, 0);
        return;
    }
    if (c > 0 && ((uint32_t)c & ((uint32_t)c + 1u)) == 0u) {
        uint8_t w = 0;
        uint32_t m = (uint32_t)c;
        while (m >>= 1u) ++w;
        if (w < 16u) {
            emit_extui(ctx, rd, rs, 0, (uint8_t)(w + 1u));
            return;
        }
    }
    ssa_emit_li32(ctx, pool, XT_A13, c);
    emit_and3(ctx, rd, rs, XT_A13);
}

static void ssa_emit_or_i32(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                            uint8_t rd, uint8_t rs, int32_t c) {
    if (c == 0) {
        xt_mov(ctx, rd, rs);
        return;
    }
    ssa_emit_li32(ctx, pool, XT_A13, c);
    emit_or3(ctx, rd, rs, XT_A13);
}

/* Variable 32-bit shifts: SAR is set from the shift register immediately
   before each use (no intervening SAR user). */
static void ssa_emit_shl_reg(XtensaJitContext *ctx, uint8_t rd, uint8_t rs, uint8_t sh) {
    emit_ssl(ctx, sh);
    emit_sll_sar(ctx, rd, rs);
}
static void ssa_emit_shr_reg(XtensaJitContext *ctx, uint8_t rd, uint8_t rs, uint8_t sh) {
    emit_ssr(ctx, sh);
    emit_srl_sar(ctx, rd, rs);
}
static void ssa_emit_sar_reg(XtensaJitContext *ctx, uint8_t rd, uint8_t rs, uint8_t sh) {
    emit_ssr(ctx, sh);
    emit_sra_sar(ctx, rd, rs);
}

/* ---- parallel moves ---- */

static inline bool xt_ssa_loc_eq(XtensaSsaLoc a, XtensaSsaLoc b) {
    if (a.is_spill != b.is_spill) return false;
    return a.is_spill ? (a.spill_off == b.spill_off) : (a.phys_reg == b.phys_reg);
}

static XtensaSsaLoc ssa_val_loc(const XtensaSsaCompileScratch *sc, uint16_t v, bool hi) {
    if (sc->is_remat[v]) {
        XtensaSsaLoc l = {hi ? 3u : 2u, 0u, v};
        return l;
    }
    if (sc->physical_lo[v] != ESPB_JIT_SSA_NO_PHYS) {
        uint8_t reg = hi ? sc->physical_hi[v] : sc->physical_lo[v];
        XtensaSsaLoc l = {0u, reg, 0u};
        return l;
    }
    XtensaSsaLoc l = {1u, 0u, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[v] * 8u + (hi ? 4u : 0u))};
    return l;
}

static void ssa_emit_move_loc(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                              XtensaSsaLoc dst, XtensaSsaLoc src) {
    if (xt_ssa_loc_eq(dst, src)) return;
    if (src.is_spill == 2u) {
        const int32_t imm = sc->remat_val[src.spill_off];
        if (!dst.is_spill) {
            ssa_emit_li32(ctx, sc->pool, dst.phys_reg, imm);
        } else {
            ssa_emit_li32(ctx, sc->pool, XT_A8, imm);
            emit_s32i(ctx, XT_A8, XT_A1, dst.spill_off);
        }
        return;
    }
    if (src.is_spill == 3u) {
        if (!dst.is_spill) {
            emit_movi_n(ctx, dst.phys_reg, 0);
        } else {
            emit_movi_n(ctx, XT_A8, 0);
            emit_s32i(ctx, XT_A8, XT_A1, dst.spill_off);
        }
        return;
    }
    if (!dst.is_spill && !src.is_spill) {
        xt_mov(ctx, dst.phys_reg, src.phys_reg);
    } else if (!dst.is_spill && src.is_spill) {
        emit_l32i(ctx, dst.phys_reg, XT_A1, src.spill_off);
    } else if (dst.is_spill && !src.is_spill) {
        emit_s32i(ctx, src.phys_reg, XT_A1, dst.spill_off);
    } else {
        emit_l32i(ctx, XT_A8, XT_A1, src.spill_off);
        emit_s32i(ctx, XT_A8, XT_A1, dst.spill_off);
    }
}

static uint16_t ssa_collect_edge_moves(const XtensaSsaCompileScratch *sc,
                                       const EspbJitIR *ir,
                                       uint16_t pred, uint16_t succ,
                                       XtensaSsaMove *moves) {
    if (succ >= ir->block_count) return 0u;
    const EspbJitIRBlock *sb = &ir->blocks[succ];
    uint16_t count = 0u;
    for (uint16_t p = 0; p < sb->phi_count; ++p) {
        const EspbJitIRPhi *phi = &ir->phis[sb->first_phi + p];
        uint16_t src_val = ESPB_JIT_IR_NO_VALUE;
        for (uint16_t k = 0; k < phi->input_count; ++k) {
            if (ir->phi_inputs[phi->first_input + k].pred == pred) {
                src_val = ir->phi_inputs[phi->first_input + k].value;
                break;
            }
        }
        if (src_val == ESPB_JIT_IR_NO_VALUE || src_val == phi->result) continue;
        XtensaSsaLoc dst_lo = ssa_val_loc(sc, phi->result, false);
        XtensaSsaLoc src_lo = ssa_val_loc(sc, src_val, false);
        if (!xt_ssa_loc_eq(dst_lo, src_lo) && count < XTENSA_SSA_MAX_MOVES)
            moves[count++] = (XtensaSsaMove){dst_lo, src_lo};
        if (sc->intervals[phi->result].width == 64u) {
            XtensaSsaLoc dst_hi = ssa_val_loc(sc, phi->result, true);
            XtensaSsaLoc src_hi = ssa_val_loc(sc, src_val, true);
            if (!xt_ssa_loc_eq(dst_hi, src_hi) && count < XTENSA_SSA_MAX_MOVES)
                moves[count++] = (XtensaSsaMove){dst_hi, src_hi};
        }
    }
    return count;
}

static void ssa_emit_parallel_moves(XtensaJitContext *ctx, const XtensaSsaCompileScratch *sc,
                                    XtensaSsaMove *moves, uint16_t move_count) {
    uint16_t live = 0u;
    for (uint16_t i = 0; i < move_count; ++i) {
        if (!xt_ssa_loc_eq(moves[i].dst, moves[i].src)) moves[live++] = moves[i];
    }
    move_count = live;
    while (move_count > 0u) {
        int ready_idx = -1;
        for (uint16_t i = 0; i < move_count; ++i) {
            bool read_later = false;
            for (uint16_t j = 0; j < move_count; ++j) {
                if (xt_ssa_loc_eq(moves[i].dst, moves[j].src)) {
                    read_later = true;
                    break;
                }
            }
            if (!read_later) {
                ready_idx = (int)i;
                break;
            }
        }
        if (ready_idx >= 0) {
            ssa_emit_move_loc(ctx, sc, moves[ready_idx].dst, moves[ready_idx].src);
            moves[ready_idx] = moves[--move_count];
        } else {
            const XtensaSsaLoc temp = {0u, XT_A8, 0u};
            const XtensaSsaLoc saved = moves[0].src;
            ssa_emit_move_loc(ctx, sc, temp, saved);
            for (uint16_t j = 0; j < move_count; ++j) {
                if (xt_ssa_loc_eq(moves[j].src, saved)) moves[j].src = temp;
            }
        }
    }
}

/* Publish a value into v_regs[rs] (lo, hi or zero-extend) via a15. */
static void xt_publish_to_vregs(XtensaJitContext *ctx, XtensaSsaCompileScratch *sc,
                                uint16_t v, uint8_t rs) {
    const uint8_t plo = ssa_read_lo(ctx, sc, v, XT_A9);
    emit_s32i(ctx, plo, XT_A15, (uint16_t)(rs * 8u));
    if (sc->intervals[v].width == 64u) {
        const uint8_t phi_w = ssa_read_hi(ctx, sc, v, XT_A13);
        emit_s32i(ctx, phi_w, XT_A15, (uint16_t)(rs * 8u + 4u));
    } else {
        emit_movi_n(ctx, XT_A9, 0);
        emit_s32i(ctx, XT_A9, XT_A15, (uint16_t)(rs * 8u + 4u));
    }
}

static bool ssa_add_patch(XtensaSsaCompileScratch *sc, uint32_t patch_off,
                          uint16_t target_block, uint8_t is_cond) {
    if (sc->patch_count >= XTENSA_SSA_MAX_PATCHES) return false;
    sc->patches[sc->patch_count].patch_off = patch_off;
    sc->patches[sc->patch_count].target_block = target_block;
    sc->patches[sc->patch_count].is_cond = is_cond;
    sc->patch_count++;
    return true;
}


/* Memory access with a full int16 offset: direct when the offset fits the
   encodable range, otherwise base + off computed into scratch a13 (the
   offset constant goes through a9 AFTER the base copy, so a9-based bases
   stay valid). */
static void xt_mem_addr(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                        uint8_t base, int32_t off) {
    if (off == 0) {
        xt_mov(ctx, XT_A13, base);
        return;
    }
    if (off >= -2048 && off <= 2047) {
        emit_movi(ctx, XT_A9, (int16_t)off);
    } else {
        ssa_emit_li32(ctx, pool, XT_A9, off);
    }
    if (base != XT_A13) {
        emit_add3(ctx, XT_A13, base, XT_A9);
    } else {
        emit_add3(ctx, XT_A13, XT_A13, XT_A9);
    }
}

static void ssa_emit_mem_load32(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                                uint8_t rd, uint8_t base, int32_t off) {
    if (off >= 0 && off <= 1020 && (off & 3u) == 0u) {
        emit_l32i(ctx, rd, base, (uint16_t)off);
        return;
    }
    xt_mem_addr(ctx, pool, base, off);
    emit_l32i(ctx, rd, XT_A13, 0u);
}

static void ssa_emit_mem_load16(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                                uint8_t rd, uint8_t base, int32_t off, bool sign) {
    if (off >= 0 && off <= 254 && (off & 1u) == 0u) {
        if (sign) emit_l16si(ctx, rd, base, (uint16_t)off);
        else emit_l16ui(ctx, rd, base, (uint16_t)off);
        return;
    }
    xt_mem_addr(ctx, pool, base, off);
    if (sign) emit_l16si(ctx, rd, XT_A13, 0u);
    else emit_l16ui(ctx, rd, XT_A13, 0u);
}

static void ssa_emit_mem_load8(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                               uint8_t rd, uint8_t base, int32_t off, bool sign) {
    if (off >= 0 && off <= 255) {
        emit_l8ui(ctx, rd, base, (uint16_t)off);
    } else {
        xt_mem_addr(ctx, pool, base, off);
        emit_l8ui(ctx, rd, XT_A13, 0u);
    }
    if (sign) emit_sext8(ctx, rd, rd);
}

static void ssa_emit_mem_store32(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                                 uint8_t val, uint8_t base, int32_t off) {
    if (off >= 0 && off <= 1020 && (off & 3u) == 0u) {
        emit_s32i(ctx, val, base, (uint16_t)off);
        return;
    }
    xt_mem_addr(ctx, pool, base, off);
    emit_s32i(ctx, val, XT_A13, 0u);
}

static void ssa_emit_mem_store16(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                                 uint8_t val, uint8_t base, int32_t off) {
    if (off >= 0 && off <= 254 && (off & 1u) == 0u) {
        emit_s16i(ctx, val, base, (uint16_t)off);
        return;
    }
    xt_mem_addr(ctx, pool, base, off);
    emit_s16i(ctx, val, XT_A13, 0u);
}

static void ssa_emit_mem_store8(XtensaJitContext *ctx, XtensaLiteralPool *pool,
                                uint8_t val, uint8_t base, int32_t off) {
    if (off >= 0 && off <= 255) {
        emit_s8i(ctx, val, base, (uint16_t)off);
        return;
    }
    xt_mem_addr(ctx, pool, base, off);
    emit_s8i(ctx, val, XT_A13, 0u);
}

/* ---- branch helpers ---- */


/* "Branch when TRUE" condition for a CMP opcode, with operand order.
   Returns the Bcc nibble; *swap selects (p2,p1) operand order. */
static bool xtensa_cmp_cond(uint8_t cmp_op, uint8_t *cond, bool *swap) {
    switch (cmp_op) {
        case 0xC0u: *cond = XT_CC_BEQ;  *swap = false; return true; /* EQ  */
        case 0xC1u: *cond = XT_CC_BNE;  *swap = false; return true; /* NE  */
        case 0xC2u: *cond = XT_CC_BLT;  *swap = false; return true; /* LTS: a<b */
        case 0xC3u: *cond = XT_CC_BLT;  *swap = true;  return true; /* GTS: b<a */
        case 0xC4u: *cond = XT_CC_BGE;  *swap = true;  return true; /* LES: b>=a */
        case 0xC5u: *cond = XT_CC_BGE;  *swap = false; return true; /* GES: a>=b */
        case 0xC6u: *cond = XT_CC_BLTU; *swap = false; return true; /* LTU */
        case 0xC7u: *cond = XT_CC_BLTU; *swap = true;  return true; /* GTU */
        case 0xC8u: *cond = XT_CC_BGEU; *swap = true;  return true; /* LEU */
        case 0xC9u: *cond = XT_CC_BGEU; *swap = false; return true; /* GEU */
        default: return false;
    }
}


typedef struct {
    uint16_t val[24];
    int32_t imm[24];
    uint8_t skipped[24];
    uint8_t count;
} XtConstTab;

static __attribute__((noinline)) bool xt_cskipped(const XtConstTab *ct, uint16_t v) {
    for (uint8_t i = 0; i < ct->count; ++i)
        if (ct->val[i] == v) return ct->skipped[i] != 0u;
    return false;
}

static __attribute__((noinline)) bool xt_cget(const XtensaSsaCompileScratch *sc,
                                              const XtConstTab *ct,
                                              uint16_t v, int32_t *out) {
    if (v == ESPB_JIT_IR_NO_VALUE) return false;
    if (sc->is_remat[v]) { *out = sc->remat_val[v]; return true; }
    for (uint8_t i = 0; i < ct->count; ++i) {
        if (ct->val[i] == v) { *out = ct->imm[i]; return true; }
    }
    return false;
}

static __attribute__((noinline)) bool xt_record_const(
    const XtensaSsaCompileScratch *sc, const EspbJitIR *ir, XtConstTab *ct,
    uint16_t idx, uint16_t last, uint16_t v, uint16_t value_count, int32_t imm) {
    uint8_t skip = 0u;
    if (ct->count < 24u && v < value_count &&
        sc->use_counts[v] != 0u && sc->intervals[v].width == 32u) {
        uint16_t seen = 0u;
        bool ok_all = true;
        for (uint16_t j = (uint16_t)(idx + 1u); j <= last && ok_all; ++j) {
            const uint8_t nop = sc->insns[j].decoded.opcode;
            const EspbJitIRInsn *nin = &ir->insns[j];
            for (uint8_t k = 0; k < nin->operand_count; ++k) {
                if (nin->operand[k] != v) continue;
                bool ok_op =
                    (nop == 0x20u || nop == 0x21u || nop == 0x28u ||
                     nop == 0x29u || nop == 0x2Au) ||
                    ((nop == 0x2Bu || nop == 0x2Cu || nop == 0x2Du) && k == 1u) ||
                    ((nop == 0xBEu || nop == 0xD4u || nop == 0xD6u) && k == 0u);
                if (!ok_op && nop >= 0xC0u && nop <= 0xC9u &&
                    !sc->insn_fused_cmp[j] && nin->operand_count == 2u) {
                    const uint16_t ov = nin->operand[1u - k];
                    int32_t dummy = 0;
                    ok_op = (ov != v && xt_cget(sc, ct, ov, &dummy));
                }
                if (!ok_op) { ok_all = false; break; }
                ++seen;
            }
        }
        if (ok_all && seen == sc->use_counts[v]) skip = 1u;
    }
    for (uint8_t i = 0; i < ct->count; ++i) {
        if (ct->val[i] == v) { ct->imm[i] = imm; ct->skipped[i] = skip; return skip != 0u; }
    }
    if (ct->count < 24u) {
        ct->val[ct->count] = v;
        ct->imm[ct->count] = imm;
        ct->skipped[ct->count] = skip;
        ++ct->count;
    }
    return skip != 0u;
}

static __attribute__((noinline)) uint16_t xt_narrow_i32_entries(
    XtensaSsaCompileScratch *sc, const EspbJitIR *ir,
    uint16_t insn_count, uint16_t value_count) {
    uint16_t narrowed = 0u;
    for (uint16_t v = 0; v < value_count; ++v) {
        if (sc->intervals[v].width != 64u) continue;
        if (ir->values[v].def_insn != ESPB_JIT_IR_NO_VALUE) continue;
        bool used64 = false;
        for (uint16_t i = 0; i < insn_count && !used64; ++i) {
            if (sc->insn_to_block[i] == ESPB_JIT_IR_NO_BLOCK) continue;
            const uint8_t dop = sc->insns[i].decoded.opcode;
            for (uint8_t k = 0; k < ir->insns[i].operand_count; ++k) {
                if (ir->insns[i].operand[k] != v) continue;
                if (sc->insns[i].i64_mask != 0u ||
                    dop == 0x09u || dop == 0x0Au || dop == 0x0Bu ||
                    dop == 0x0Du || dop == 0x0Fu || dop == 0x13u) {
                    used64 = true;
                    break;
                }
            }
        }
        for (uint16_t p = 0; p < ir->phi_count && !used64; ++p) {
            for (uint16_t k = 0; k < ir->phis[p].input_count; ++k) {
                if (ir->phi_inputs[ir->phis[p].first_input + k].value == v &&
                    sc->intervals[ir->phis[p].result].width == 64u) {
                    used64 = true;
                    break;
                }
            }
        }
        if (!used64) {
            sc->intervals[v].width = 32u;
            ++narrowed;
        }
    }
    return narrowed;
}

static __attribute__((noinline)) bool xt_try_fold_alu32(
    XtensaJitContext *ctx, XtensaSsaCompileScratch *sc, XtensaLiteralPool *pool,
    const EspbJitIR *ir, XtConstTab *ct, const EspbJitIRInsn *in,
    uint8_t op, uint16_t idx, uint16_t last, uint16_t value_count,
    bool k0, int32_t c0, bool k1, int32_t c1) {
    if (k0 && k1 && (op == 0x20u || op == 0x21u || op == 0x28u ||
                     op == 0x29u || op == 0x2Au || op == 0x2Bu ||
                     op == 0x2Cu || op == 0x2Du)) {
        const uint8_t sh = (uint8_t)((uint32_t)c1 & 31u);
        int32_t fv = 0;
        if (op == 0x20u) fv = (int32_t)((uint32_t)c0 + (uint32_t)c1);
        else if (op == 0x21u) fv = (int32_t)((uint32_t)c0 - (uint32_t)c1);
        else if (op == 0x28u) fv = c0 & c1;
        else if (op == 0x29u) fv = c0 | c1;
        else if (op == 0x2Au) fv = c0 ^ c1;
        else if (op == 0x2Bu) fv = (int32_t)((uint32_t)c0 << sh);
        else if (op == 0x2Cu) fv = c0 >> sh;
        else fv = (int32_t)((uint32_t)c0 >> sh);
        if (xt_record_const(sc, ir, ct, idx, last, in->result, value_count, fv))
            return true;
        const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A8);
        ssa_emit_li32(ctx, pool, pd, fv);
        ssa_commit_lo(ctx, sc, in->result, pd);
        return true;
    }
    if ((op == 0x2Bu || op == 0x2Cu || op == 0x2Du) && k1) {
        const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
        const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A8);
        const uint8_t sh = (uint8_t)((uint32_t)c1 & 31u);
        if (sh == 0u) xt_mov(ctx, pd, p1);
        else if (op == 0x2Bu) emit_slli(ctx, pd, p1, sh);
        else if (op == 0x2Cu) emit_srai(ctx, pd, p1, sh);
        else emit_srli(ctx, pd, p1, sh);
        ssa_commit_lo(ctx, sc, in->result, pd);
        return true;
    }
    if ((op == 0x28u || op == 0x29u || op == 0x2Au) && (k0 || k1)) {
        const uint8_t pvar = ssa_read_lo(ctx, sc, k1 ? in->operand[0] : in->operand[1], XT_A9);
        const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A8);
        const int32_t cv = k1 ? c1 : c0;
        if (op == 0x28u) ssa_emit_and_i32(ctx, pool, pd, pvar, cv);
        else if (op == 0x29u) ssa_emit_or_i32(ctx, pool, pd, pvar, cv);
        else ssa_emit_xor_i32(ctx, pool, pd, pvar, cv);
        ssa_commit_lo(ctx, sc, in->result, pd);
        return true;
    }
    if ((op == 0x20u || op == 0x21u) && (k1 || (op == 0x20u && k0))) {
        const int32_t cv = k1 ? c1 : c0;
        if (cv >= -128 && cv <= 127 && !(op == 0x21u && cv == -128)) {
            const uint8_t pvar = ssa_read_lo(ctx, sc, k1 ? in->operand[0] : in->operand[1], XT_A9);
            const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A8);
            const int8_t simm = (op == 0x20u) ? (int8_t)cv : (int8_t)(-cv);
            if (simm == 0) xt_mov(ctx, pd, pvar);
            else emit_addi(ctx, pd, pvar, simm);
            ssa_commit_lo(ctx, sc, in->result, pd);
            return true;
        }
    }
    return false;
}

static __attribute__((noinline)) bool xt_try_fold_cmp32(
    XtensaJitContext *ctx, XtensaSsaCompileScratch *sc,
    const EspbJitIR *ir, XtConstTab *ct, const EspbJitIRInsn *in,
    uint8_t op, uint16_t idx, uint16_t last, uint16_t value_count) {
    int32_t c0 = 0, c1 = 0;
    if (!xt_cget(sc, ct, in->operand[0], &c0) ||
        !xt_cget(sc, ct, in->operand[1], &c1))
        return false;
    int32_t r = 0;
    switch (op) {
        case 0xC0: r = (c0 == c1); break;
        case 0xC1: r = (c0 != c1); break;
        case 0xC2: r = (c0 <  c1); break;
        case 0xC3: r = (c0 >  c1); break;
        case 0xC4: r = (c0 <= c1); break;
        case 0xC5: r = (c0 >= c1); break;
        case 0xC6: r = ((uint32_t)c0 <  (uint32_t)c1); break;
        case 0xC7: r = ((uint32_t)c0 >  (uint32_t)c1); break;
        case 0xC8: r = ((uint32_t)c0 <= (uint32_t)c1); break;
        default:   r = ((uint32_t)c0 >= (uint32_t)c1); break;
    }
    if (xt_record_const(sc, ir, ct, idx, last, in->result, value_count, r))
        return true;
    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
    emit_movi_n(ctx, pd, (int8_t)r);
    ssa_commit_lo(ctx, sc, in->result, pd);
    return true;
}

static void xtensa_emit_cmp(XtensaJitContext *ctx, XtensaSsaCompileScratch *sc,
                            XtensaLiteralPool *pool, const EspbJitIRInsn *in,
                            uint8_t op, uint16_t value_count, bool *ok) {
    const uint16_t cv0 = in->operand[0], cv1 = in->operand[1];
    const uint8_t ck0 = (cv0 < value_count) ? sc->const_kind[cv0] : 0u;
    const uint8_t ck1 = (cv1 == cv0) ? ck0 : ((cv1 < value_count) ? sc->const_kind[cv1] : 0u);
    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);

    /* Zero-constant fusion to BZ forms (branch when cmp true is replaced by
       the inverse BZ skipping the 0/1 materialization). */
    bool zero_form = false;
    uint16_t var_v = 0u;
    uint8_t zsel = 0u;
    if ((op == 0xC0u || op == 0xC1u) && (ck1 == 1u || ck0 == 1u)) {
        var_v = (ck1 == 1u) ? cv0 : cv1;
        zsel = (op == 0xC0u) ? XT_BZ_BEQZ_SEL : XT_BZ_BNEZ_SEL;
        zero_form = true;
    } else if (op == 0xC2u && ck1 == 1u) {
        var_v = cv0;
        zsel = XT_BZ_BLTZ_SEL;
        zero_form = true;
    } else if (op == 0xC5u && ck1 == 1u) {
        var_v = cv0;
        zsel = XT_BZ_BGEZ_SEL;
        zero_form = true;
    }

    if (zero_form) {
        uint8_t pv = ssa_read_lo(ctx, sc, var_v, XT_A9);
        if (pv == pd) {
            /* the movi below would clobber the source before the branch */
            xt_mov(ctx, XT_A8, pv);
            pv = XT_A8;
        }
        /* pd = T when the BZ condition holds, else F: with T=1 the branch
           must test the compare itself (zsel); with T=0 it must test its
           inverse. */
        const bool truth = (op == 0xC0u || op == 0xC5u);
        uint8_t isel = zsel;
        if (!truth) {
            if (zsel == XT_BZ_BEQZ_SEL) isel = XT_BZ_BNEZ_SEL;
            else if (zsel == XT_BZ_BNEZ_SEL) isel = XT_BZ_BEQZ_SEL;
            else if (zsel == XT_BZ_BLTZ_SEL) isel = XT_BZ_BGEZ_SEL;
            else isel = XT_BZ_BLTZ_SEL;
        }
        emit_movi_n(ctx, pd, truth ? 1 : 0);
        const uint32_t pos = emit_bz_s(ctx, isel, pv);
        emit_movi_n(ctx, pd, truth ? 0 : 1);
        if (!patch_bcc_signed_at(ctx, pos, (int32_t)ctx->offset)) *ok = false;
        ssa_commit_lo(ctx, sc, in->result, pd);
        return;
    }

    if (((op == 0xC0u || op == 0xC1u) && (ck1 >= 2u || ck0 >= 2u)) ||
        ((op == 0xC2u || op == 0xC5u) && ck1 >= 2u)) {
        const bool rhs_c = (ck1 >= 2u);
        const uint8_t b4_idx = (uint8_t)((rhs_c ? ck1 : ck0) - 2u);
        const uint8_t bi_op = (op == 0xC0u) ? 0x26u :
                              (op == 0xC1u) ? 0x66u :
                              (op == 0xC2u) ? 0xA6u : 0xE6u;
        uint8_t pv = ssa_read_lo(ctx, sc, rhs_c ? cv0 : cv1, XT_A9);
        if (pv == pd) { xt_mov(ctx, XT_A8, pv); pv = XT_A8; }
        emit_movi_n(ctx, pd, 1);
        const uint32_t pos = emit_bi_s(ctx, bi_op, pv, b4_idx);
        emit_movi_n(ctx, pd, 0);
        if (!patch_bcc_signed_at(ctx, pos, (int32_t)ctx->offset)) *ok = false;
        ssa_commit_lo(ctx, sc, in->result, pd);
        return;
    }

    if (cv0 == cv1) {
        /* comparing a value with itself */
        uint8_t truth;
        switch (op) {
            case 0xC0u: case 0xC4u: case 0xC5u:
            case 0xC8u: case 0xC9u: truth = 1u; break;
            default: truth = 0u; break;
        }
        emit_movi_n(ctx, pd, (int8_t)truth);
        ssa_commit_lo(ctx, sc, in->result, pd);
        return;
    }

    uint8_t cond = 0u;
    bool swap = false;
    if (!xtensa_cmp_cond(op, &cond, &swap)) { *ok = false; return; }

    /* Pick non-pool scratch temps that never collide with the destination. */
    uint8_t t1 = XT_A9, t2 = XT_A13;
    if (pd == t1) t1 = XT_A8;
    if (t2 == pd || t2 == t1) t2 = XT_A8;
    if (t1 == t2) t1 = (t2 == XT_A9) ? XT_A13 : XT_A9;

    uint8_t p1 = ssa_read_lo(ctx, sc, cv0, t1);
    if (p1 == pd) { xt_mov(ctx, t1, p1); p1 = t1; }
    uint8_t p2 = ssa_read_lo(ctx, sc, cv1, t2);
    if (p2 == pd) { xt_mov(ctx, t2, p2); p2 = t2; }
    const uint8_t lhs = swap ? p2 : p1;
    const uint8_t rhs = swap ? p1 : p2;

    /* The branch skips the second movi, so pd = first movi iff the Bcc
       condition holds: materialize 1, branch on the compare itself over
       the 0. (Branching on the inverse condition would invert the result.) */
    emit_movi_n(ctx, pd, 1);
    const uint32_t pos = emit_bcc_s(ctx, cond, lhs, rhs);
    emit_movi_n(ctx, pd, 0);
    if (!patch_bcc_signed_at(ctx, pos, (int32_t)ctx->offset)) *ok = false;
    ssa_commit_lo(ctx, sc, in->result, pd);
}

/*
 * Xtensa SSA native compiler pass.
 * Shared frontend (decode -> CFG -> pruned SSA -> liveness-extended
 * intervals -> linear-scan physical allocation) + Xtensa lowering below.
 */

#define ESPB_SSA_MAX_INSNS XTENSA_SSA_MAX_INSNS
#define ESPB_SSA_MAX_BLOCKS XTENSA_SSA_MAX_BLOCKS
#define ESPB_SSA_MAX_REGS XTENSA_SSA_MAX_REGS
#define ESPB_SSA_MAX_VALUES XTENSA_SSA_MAX_VALUES
#define ESPB_SSA_MAX_PHIS XTENSA_SSA_MAX_PHIS
#define ESPB_SSA_MAX_PHI_INPUTS XTENSA_SSA_MAX_PHI_INPUTS
#define ESPB_SSA_MAX_FRONTIER XTENSA_SSA_MAX_FRONTIER
#define ESPB_SSA_REJECT do { xtensa_ssa_scratch_free(sc); XTENSA_SSA_REJECT(); } while (0)
#define ESPB_SSA_LOGD XTENSA_JIT_LOGD
#define ESPB_SSA_MAY_CALL_FN xtensa_ssa_opcode_may_call
#define ESPB_SSA_ALLOCATE_FN espb_xtensa_ssa_allocate_native_cfg
#define ESPB_JIT_SSA_OUT_VALUE_CAPACITY(sc) (XTENSA_SSA_MAX_BLOCKS * XTENSA_SSA_MAX_REGS)
#include "../espb_jit_ssa_pipeline.h"

/* Pick a fourth i64 scratch register from the physical pool that neither
   collides with the destinations nor hosts any value live at instruction idx.
   Liveness is evaluated in the allocator's sub-slot position space (uses at
   2*pos, defs at 2*pos+1): staging must never clobber a canonical home whose
   value is still needed later, e.g. by loop-edge phi moves. Returns 0 when
   no safe register exists. */
static uint8_t xt_pick_i64_temp(const XtensaSsaCompileScratch *sc,
                                const EspbJitIR *ir, uint16_t idx,
                                uint16_t blk_index, uint16_t blk_first_insn,
                                uint8_t pd_lo, uint8_t pd_hi) {
    static const uint8_t cands[10] = { 10u, 11u, 12u, 14u, 2u, 3u, 4u, 5u, 6u, 7u };
    const uint32_t use_pos =
        (sc->block_positions[blk_index] + 1u + (uint32_t)(idx - blk_first_insn)) * 2u;
    for (int k = 0; k < 10; ++k) {
        const uint8_t r = cands[k];
        if (r == pd_lo || r == pd_hi) continue;
        bool busy = false;
        for (uint16_t v = 0; v < ir->value_count && !busy; ++v) {
            if (sc->physical_lo[v] == ESPB_JIT_SSA_NO_PHYS) continue;
            if (sc->intervals[v].first > use_pos + 1u ||
                sc->intervals[v].last < use_pos) continue;
            if (sc->physical_lo[v] == r || sc->physical_hi[v] == r) busy = true;
        }
        if (!busy) return r;
    }
    return 0u;
}

/* "Branch when TRUE" Bcc form for a CMP opcode with concrete registers. */
static bool xtensa_cmp_branch_params(uint8_t cmp_op, uint8_t p1, uint8_t p2,
                                     uint8_t *cond, uint8_t *lhs, uint8_t *rhs) {
    bool swap = false;
    if (!xtensa_cmp_cond(cmp_op, cond, &swap)) return false;
    *lhs = swap ? p2 : p1;
    *rhs = swap ? p1 : p2;
    return true;
}

/* BZ inverse pairs: (BEQZ,BNEZ) and (BLTZ,BGEZ). */
static uint8_t xtensa_bz_invert(uint8_t sel) {
    if (sel == XT_BZ_BEQZ_SEL) return XT_BZ_BNEZ_SEL;
    if (sel == XT_BZ_BNEZ_SEL) return XT_BZ_BEQZ_SEL;
    if (sel == XT_BZ_BLTZ_SEL) return XT_BZ_BGEZ_SEL;
    return XT_BZ_BLTZ_SEL;
}

/* Stage the function result for an exit: value into this window's a2 (a3 for
   the high half), 0-extended for 32-bit results. With call8 the caller's
   a10/a11 are this window's a2/a3, so direct internal-ABI callers read the
   result from their a10/a11; the shared epilogue stores a2/a3 into
   v_regs[0] for public entries. */
static void xt_stage_exit(XtensaJitContext *ctx, XtensaSsaCompileScratch *sc,
                          const EspbJitIRInsn *in, uint8_t operand_index) {
    const uint16_t ev = in->operand[operand_index];
    if (ev == ESPB_JIT_IR_NO_VALUE) {
        emit_movi_n(ctx, XT_A2, 0);
        emit_movi_n(ctx, XT_A3, 0);
        return;
    }
    const uint8_t rlo = ssa_read_lo(ctx, sc, ev, XT_A9);
    if (sc->intervals[ev].width == 64u) {
        const uint8_t rhi = ssa_read_hi(ctx, sc, ev, XT_A13);
        if (rhi == XT_A2) {
            xt_mov(ctx, XT_A8, rlo);
            xt_mov(ctx, XT_A3, XT_A2);
            xt_mov(ctx, XT_A2, XT_A8);
        } else {
            xt_mov(ctx, XT_A2, rlo);
            xt_mov(ctx, XT_A3, rhi);
        }
    } else {
        xt_mov(ctx, XT_A2, rlo);
        emit_movi_n(ctx, XT_A3, 0);
    }
}

static bool jit_xtensa_try_compile_ssa_native(
    EspbInstance *instance, uint32_t func_idx, const EspbFunctionBody *body,
    XtensaJitContext *ctx, uint8_t *exec_buffer, size_t capacity,
    uint8_t num_args, uint8_t num_returns) {
    (void)num_returns;
    if (!instance || !body || !body->code || !ctx || !exec_buffer) XTENSA_SSA_REJECT();
    if (body->code_size == 0u || body->code_size > 2048u) XTENSA_SSA_REJECT();
    if (body->header.frame_size != 0u || body->header.max_reg_used >= XTENSA_SSA_MAX_REGS ||
        num_args > XTENSA_SSA_MAX_REGS) XTENSA_SSA_REJECT();

    uint8_t reg_count = (uint8_t)(body->header.max_reg_used + 1u);
    if (num_args > reg_count) reg_count = num_args;
    if (reg_count == 0u || reg_count > XTENSA_SSA_MAX_REGS) XTENSA_SSA_REJECT();
    uint8_t max_reg_used = (uint8_t)(reg_count - 1u);

    XtensaSsaCompileScratch *sc = (XtensaSsaCompileScratch *)heap_caps_calloc(
        1u, sizeof(*sc), MALLOC_CAP_8BIT);
    if (!sc) {
        printf("[SSA-SCRATCH-FAIL] func=%u size=%u free8=%u largest8=%u free_exec=%u largest_exec=%u\n",
               (unsigned)func_idx, (unsigned)sizeof(*sc),
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_EXEC),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_EXEC));
        XTENSA_SSA_REJECT();
    }
    sc->insns = (EspbJitAnalysisInsn *)heap_caps_calloc(
        XTENSA_SSA_MAX_INSNS, sizeof(*sc->insns), MALLOC_CAP_8BIT);
    sc->out_values = (uint16_t *)heap_caps_calloc(
        XTENSA_SSA_MAX_BLOCKS * XTENSA_SSA_MAX_REGS, sizeof(*sc->out_values), MALLOC_CAP_8BIT);
    sc->patches = heap_caps_calloc(
        XTENSA_SSA_MAX_PATCHES, sizeof(*sc->patches), MALLOC_CAP_8BIT);
    if (!sc->insns || !sc->out_values || !sc->patches) {
        printf("[SSA-SCRATCH-PARTIAL-FAIL] func=%u base=%u insns=%u out=%u patches=%u free8=%u largest8=%u\n",
               (unsigned)func_idx, (unsigned)sizeof(*sc),
               (unsigned)(XTENSA_SSA_MAX_INSNS * sizeof(*sc->insns)),
               (unsigned)(XTENSA_SSA_MAX_BLOCKS * XTENSA_SSA_MAX_REGS * sizeof(*sc->out_values)),
               (unsigned)(XTENSA_SSA_MAX_PATCHES * sizeof(*sc->patches)),
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        xtensa_ssa_scratch_free(sc);
        XTENSA_SSA_REJECT();
    }

    /*
     * 1-3. Shared SSA frontend: decode, analysis, pruned SSA build,
     * liveness-extended intervals, call crossings and linear-scan physical
     * allocation. See espb_jit_ssa_pipeline.h.
     */
    uint16_t insn_count = 0u, block_count = 0u, value_count = 0u;
    uint16_t spill_count = 0u;
    uint32_t used_callee_saved = 0u;
    uint64_t entry_mask = 0u, zero_mask = 0u, agg_i64_mask = 0u;
    EspbJitIR ir = {0};
    ESPB_JIT_SSA_FRONTEND(sc, body, instance, func_idx, num_args, num_returns,
        reg_count, max_reg_used, insn_count, block_count, value_count,
        entry_mask, zero_mask, spill_count, used_callee_saved, agg_i64_mask, ir);
    (void)used_callee_saved;

    /* Narrow entry/zero SSA values from 64-bit to 32-bit when the slot is only
       widened by an unrelated 64-bit reuse later and no use of this SSA value
       actually reads the high word. */
    const uint16_t narrowed = xt_narrow_i32_entries(sc, &ir, insn_count, value_count);

    bool body_touches_vregs = false;
    for (uint16_t ii = 0; ii < insn_count; ++ii) {
        const uint8_t dop = sc->insns[ii].decoded.opcode;
        if (dop == 0x09u || dop == 0x0Bu || dop == 0x0Du ||
            dop == 0x8Eu || dop == 0x8Fu || dop == 0x1Du) {
            body_touches_vregs = true;
            break;
        }
    }

    /* Rematerialize 32-bit integer constants (0x16/0x18/0x1C) when the
       function has spills: pre-emitted L32R (3B) / MOVI.N (2B) is cheaper
       than holding a pool register or spill slot across hot loops. Also
       unlock a15 as an 11th GPR for pure leaf functions without v_regs. */
    if (spill_count > 0u || narrowed > 0u) {
        const bool can_use_a15 = (spill_count > 0u && !body_touches_vregs && !sc->has_call && num_args <= 4u);
        uint16_t remat_found = 0u;
        for (uint16_t idx = 0; idx < insn_count; ++idx) {
            if (sc->insn_to_block[idx] == ESPB_JIT_IR_NO_BLOCK) continue;
            const uint8_t dop = sc->insns[idx].decoded.opcode;
            if (spill_count == 0u || (dop != 0x16u && dop != 0x18u && dop != 0x1Cu)) continue;
            const uint16_t v = ir.insns[idx].result;
            if (v >= value_count || sc->intervals[v].width != 32u) continue;
            const uint8_t *ob = body->code + sc->insns[idx].offset;
            int32_t imm = 0;
            if (dop == 0x16u) {
                if (sc->insns[idx].offset + 4u > body->code_size) continue;
                int16_t imm16;
                memcpy(&imm16, ob + 2u, sizeof(imm16));
                imm = (int32_t)imm16;
            } else {
                if (sc->insns[idx].offset + 6u > body->code_size) continue;
                memcpy(&imm, ob + 2u, sizeof(imm));
            }
            sc->is_remat[v] = 1u;
            sc->remat_val[v] = imm;
            ++remat_found;
        }
        if (remat_found > 0u || can_use_a15 || narrowed > 0u) {
            uint16_t new_spills = 0u;
            uint32_t new_used = 0u;
            if (!xtensa_ssa_alloc_core(
                    &ir, sc->intervals, value_count, sc->crosses_call, sc->is_remat,
                    sc->use_counts, can_use_a15,
                    sc->order, XTENSA_SSA_MAX_VALUES,
                    sc->active, XTENSA_SSA_MAX_VALUES,
                    sc->physical_lo, sc->physical_hi, XTENSA_SSA_MAX_VALUES,
                    sc->spill_slots, XTENSA_SSA_MAX_VALUES,
                    &new_spills, &new_used)) {
                xtensa_ssa_scratch_free(sc);
                XTENSA_SSA_REJECT();
            }
            spill_count = new_spills;
            if (can_use_a15) sc->use_a15 = 1u;
            (void)new_used;
        }
    }

    if (spill_count > 1u && spill_count <= 117u) {
        spill_count = xtensa_pack_spill_slots(sc, value_count, spill_count);
    }

    /* Frame: spill slots, saved v_regs base, saved instance, cmpxchg scratch.
       Offsets must stay within the direct L32I/S32I range (1020 bytes) so no
       emitter ever needs its a7 scratch address path. */
    const uint16_t spill_bytes = (uint16_t)(spill_count * 8u);
    if (spill_count > 117u) { xtensa_ssa_scratch_free(sc); XTENSA_SSA_REJECT(); }
    bool body_has_var_import = false;
    for (uint32_t p = 0; p + 4u < body->code_size; ++p) {
        if (body->code[p] == 0x09u && body->code[p + 3u] == 0xAAu) {
            body_has_var_import = true;
            break;
        }
    }
    /* Hardware window-overflow save areas, both ends of the frame:
       - BOTTOM 32 bytes [a1, a1+32): this function's caller's a0-a3 are
         saved/restored here when the caller's window overflows (the callee
         of the overflowing window must reserve them).
       - TOP 32 bytes [a1+frame-32, a1+frame): this function's own a4-a7
         are saved/restored here when its own window overflows (the frame
         of the overflowing window must reserve its top 32 bytes).
       Data lives strictly between the two areas. */
    const uint16_t save_area = 32u;
    const uint16_t vregs_off = (uint16_t)(save_area + spill_bytes);
    const uint16_t inst_off = (uint16_t)(save_area + spill_bytes + 4u);
    const uint16_t types_off = (uint16_t)(save_area + spill_bytes + 20u);
    const uint16_t frame_data = (uint16_t)(save_area + spill_bytes +
                                           (body_has_var_import ? 36u : 20u));
    uint16_t frame = (uint16_t)(((frame_data + save_area) + 15u) & ~15u);
    if (frame < 96u) frame = 96u;
    if (frame > 1024u) { xtensa_ssa_scratch_free(sc); XTENSA_SSA_REJECT(); }

    /* Recover initial SSA value IDs per entry register. */
    uint16_t entry_vals[XTENSA_SSA_MAX_REGS];
    for (uint8_t r = 0; r < XTENSA_SSA_MAX_REGS; ++r) entry_vals[r] = ESPB_JIT_IR_NO_VALUE;
    {
        uint16_t av = 0u;
        for (uint8_t r = 0; r < reg_count; ++r) {
            if (!(entry_mask & (UINT64_C(1) << r))) continue;
            while (av < value_count && !(ir.values[av].flags & ESPB_JIT_IR_VALUE_ARGUMENT)) ++av;
            if (av >= value_count) { xtensa_ssa_scratch_free(sc); XTENSA_SSA_REJECT(); }
            entry_vals[r] = av++;
        }
    }

    EspbFunctionBody *jit_body = (EspbFunctionBody *)body;
    bool internal_abi = (num_args <= 4u && num_returns <= 1u && !body_touches_vregs);
    /* A function containing local CALLs can still use the internal register ABI,
       but only when every callee is already compiled for that ABI. Otherwise its
       helper bridge requires a real v_regs frame, which an internal entry lacks. */
    bool internal_needs_instance = false;
    if (internal_abi) {
        const EspbModule *call_mod = instance->module;
        for (uint16_t ii = 0; ii < insn_count && internal_abi; ++ii) {
            const EspbJitIRInsn *in = &ir.insns[ii];
            const uint8_t opcode = sc->insns[ii].decoded.opcode;
            if (opcode != 0x0Au) {
                if (opcode == 0x1Eu || opcode == 0x1Fu) {
                    internal_needs_instance = true; /* global load/store */
                } else if (opcode == 0xFCu &&
                           (uint32_t)sc->insns[ii].offset + 1u < body->code_size) {
                    const uint8_t sub = body->code[sc->insns[ii].offset + 1u];
                    /* Instance-consuming subops: 00,01,04,06-09,0B,16-19.
                       COPY/FILL and ELEM.DROP do not need the saved instance. */
                    if (sub <= 25u &&
                        ((UINT32_C(0x03C00BD3) >> sub) & 1u) != 0u)
                        internal_needs_instance = true;
                }
                continue;
            }
            uint16_t target_local = 0u;
            memcpy(&target_local, body->code + sc->insns[ii].offset + 1u, sizeof(target_local));
            if (!call_mod || target_local >= call_mod->num_functions) {
                internal_abi = false;
                break;
            }
            const EspbFunctionBody *callee = &call_mod->function_bodies[target_local];
            const uint16_t sig_idx = call_mod->function_signature_indices[target_local];
            if (sig_idx >= call_mod->num_signatures) {
                internal_abi = false;
                break;
            }
            const EspbFuncSignature *sig = &call_mod->signatures[sig_idx];
            if (!callee->is_jit_compiled || !callee->jit_internal_abi ||
                !callee->jit_code_internal || in->operand_count != callee->jit_num_args ||
                in->operand_count > 4u || sig->num_returns > 1u) {
                internal_abi = false;
                break;
            }
            if (callee->jit_call_zero_mask != 0u)
                internal_needs_instance = true;
        }
    }
    uint8_t in_arg_lo[4] = {0u, 0u, 0u, 0u};
    uint8_t in_arg_hi[4] = {0u, 0u, 0u, 0u};
    bool need_internal_shuffle = false;
    if (internal_abi) {
        uint8_t used_mask = 0u, arg_words = 0u;
        for (uint8_t a = 0; a < num_args; ++a) {
            const uint16_t ev = entry_vals[a];
            if (ev == ESPB_JIT_IR_NO_VALUE) { internal_abi = false; break; }
            const bool is64 = (sc->intervals[ev].width == 64u);
            if ((arg_words = (uint8_t)(arg_words + (is64 ? 2u : 1u))) > 4u) {
                internal_abi = false; break;
            }
            const uint8_t plo = sc->physical_lo[ev];
            const uint8_t phi = is64 ? sc->physical_hi[ev] : 0u;
            if (plo != ESPB_JIT_SSA_NO_PHYS && xtensa_ssa_direct_arg_reg(plo) &&
                !(used_mask & (1u << plo)) &&
                (!is64 || (phi != ESPB_JIT_SSA_NO_PHYS && xtensa_ssa_direct_arg_reg(phi) &&
                           phi != plo && !(used_mask & (1u << phi))))) {
                in_arg_lo[a] = plo;
                used_mask |= (uint8_t)(1u << plo);
                if (is64) { in_arg_hi[a] = phi; used_mask |= (uint8_t)(1u << phi); }
            } else {
                need_internal_shuffle = true;
            }
        }
        if (internal_abi && need_internal_shuffle) {
            uint8_t next_reg = 4u;
            for (uint8_t a = 0; a < num_args; ++a) {
                in_arg_lo[a] = next_reg++;
                in_arg_hi[a] = (sc->intervals[entry_vals[a]].width == 64u) ? next_reg++ : 0u;
            }
        }
    }

    /* 4. Emit Xtensa machine code directly from SSA IR. */
    memset(ctx, 0, sizeof(*ctx));
    ctx->buffer = exec_buffer;
    ctx->capacity = capacity;
    XtensaLiteralPool pool;
    memset(&pool, 0, sizeof(pool));
    sc->pool = &pool;

    /* Pre-collect 32-bit constants so internal_abi can place the literal pool
       inside the cold public branch (zero extra jumps on direct calls). */
    for (uint16_t idx = 0; idx < insn_count && pool.count < 48u; ++idx) {
        if (sc->insn_to_block[idx] == ESPB_JIT_IR_NO_BLOCK) continue;
        const uint8_t dop = sc->insns[idx].decoded.opcode;
        const uint8_t *ob = body->code + sc->insns[idx].offset;
        if ((dop == 0x18u || dop == 0x1Cu || dop == 0x1Au) &&
            sc->insns[idx].offset + 6u <= body->code_size) {
            uint32_t w;
            memcpy(&w, ob + 2u, 4u);
            if (((int32_t)w < -2048 || (int32_t)w > 2047) && lit_find(&pool, w) < 0)
                lit_add(&pool, w);
        } else if ((dop == 0x19u || dop == 0x1Bu) &&
                   sc->insns[idx].offset + 10u <= body->code_size) {
            uint32_t lo, hi;
            memcpy(&lo, ob + 2u, 4u);
            memcpy(&hi, ob + 6u, 4u);
            if (((int32_t)lo < -2048 || (int32_t)lo > 2047) && lit_find(&pool, lo) < 0)
                lit_add(&pool, lo);
            if (pool.count < 48u && ((int32_t)hi < -2048 || (int32_t)hi > 2047) && lit_find(&pool, hi) < 0)
                lit_add(&pool, hi);
        }
    }

    uint32_t internal_entry_off = UINT32_MAX;
    uint32_t a3_skip_off = UINT32_MAX;
    emit_entry(ctx, 1u, frame);
    emit_s32i(ctx, XT_A3, XT_A1, vregs_off);  /* public v_regs base */
    if (internal_abi && sc->has_call == 0u) {
        a3_skip_off = (uint32_t)ctx->offset;
        emit_bz_s(ctx, XT_BZ_BEQZ_SEL, XT_A3);
    }
    emit_s32i(ctx, XT_A2, XT_A1, inst_off);   /* instance at entry (public) */
    xt_mov(ctx, XT_A15, XT_A3);
    bool a15_dirty = false;
    for (uint8_t a = 0; a < num_args; ++a) {
        const uint16_t ev = entry_vals[a];
        if (ev == ESPB_JIT_IR_NO_VALUE) continue;
        if (a15_dirty) { emit_l32i(ctx, XT_A15, XT_A1, vregs_off); a15_dirty = false; }
        if (sc->physical_lo[ev] != ESPB_JIT_SSA_NO_PHYS) {
            const bool is64 = (sc->intervals[ev].width == 64u);
            if (is64 && sc->physical_lo[ev] == XT_A15) {
                emit_l32i(ctx, sc->physical_hi[ev], XT_A15, (uint16_t)(a * 8u + 4u));
                emit_l32i(ctx, XT_A15, XT_A15, (uint16_t)(a * 8u));
                a15_dirty = true;
            } else {
                emit_l32i(ctx, sc->physical_lo[ev], XT_A15, (uint16_t)(a * 8u));
                if (is64) emit_l32i(ctx, sc->physical_hi[ev], XT_A15, (uint16_t)(a * 8u + 4u));
                if (sc->physical_lo[ev] == XT_A15 || (is64 && sc->physical_hi[ev] == XT_A15))
                    a15_dirty = true;
            }
        } else {
            emit_l32i(ctx, XT_A9, XT_A15, (uint16_t)(a * 8u));
            emit_s32i(ctx, XT_A9, XT_A1, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[ev] * 8u));
            if (sc->intervals[ev].width == 64u) {
                emit_l32i(ctx, XT_A9, XT_A15, (uint16_t)(a * 8u + 4u));
                emit_s32i(ctx, XT_A9, XT_A1, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[ev] * 8u + 4u));
            }
        }
    }
    if (internal_abi) {
        const bool separate_internal_entry = (sc->has_call != 0u);
        const uint32_t j_after = separate_internal_entry
            ? (uint32_t)ctx->offset
            : ((need_internal_shuffle || pool.count > 0u) ? (uint32_t)ctx->offset : UINT32_MAX);
        if (j_after != UINT32_MAX) emit_j_placeholder(ctx);
        if (pool.count > 0u) {
            emit_align4_with_nops(ctx);
            for (uint32_t li = 0; li < pool.count; ++li) {
                pool.entries[li].offset = (uint32_t)ctx->offset;
                const uint32_t w = pool.entries[li].value;
                emit_u8(ctx, (uint8_t)(w & 0xFFu));
                emit_u8(ctx, (uint8_t)((w >> 8) & 0xFFu));
                emit_u8(ctx, (uint8_t)((w >> 16) & 0xFFu));
                emit_u8(ctx, (uint8_t)((w >> 24) & 0xFFu));
            }
            pool.has_pool = true;
        }
        if (separate_internal_entry) {
            /* Call-taking functions use a second ENTRY to bypass the mode test. */
            emit_align4_with_nops(ctx);
            internal_entry_off = (uint32_t)ctx->offset;
            emit_entry(ctx, 1u, frame);
            emit_s32i(ctx, XT_A3, XT_A1, vregs_off);  /* zero internal v_regs marker */
            if (internal_needs_instance)
                emit_s32i(ctx, XT_A2, XT_A1, inst_off);
        } else if (!patch_bcc_signed_at(ctx, a3_skip_off, (int32_t)ctx->offset)) {
            xtensa_ssa_scratch_free(sc);
            XTENSA_SSA_REJECT();
        }
        if (need_internal_shuffle) {
            XtensaSsaMove entry_moves[8];
            uint16_t entry_mc = 0u;
            for (uint8_t a = 0; a < num_args; ++a) {
                const uint16_t ev = entry_vals[a];
                const XtensaSsaLoc src_lo = {0u, in_arg_lo[a], 0u};
                const XtensaSsaLoc dst_lo = ssa_val_loc(sc, ev, false);
                if (!xt_ssa_loc_eq(dst_lo, src_lo))
                    entry_moves[entry_mc++] = (XtensaSsaMove){dst_lo, src_lo};
                if (sc->intervals[ev].width == 64u) {
                    const XtensaSsaLoc src_hi = {0u, in_arg_hi[a], 0u};
                    const XtensaSsaLoc dst_hi = ssa_val_loc(sc, ev, true);
                    if (!xt_ssa_loc_eq(dst_hi, src_hi))
                        entry_moves[entry_mc++] = (XtensaSsaMove){dst_hi, src_hi};
                }
            }
            ssa_emit_parallel_moves(ctx, sc, entry_moves, entry_mc);
        }
        if (j_after != UINT32_MAX)
            patch_j_at(ctx, j_after, (int32_t)(ctx->offset - j_after - 3u));
    } else if (pool.count > 0u) {
        flush_literal_pool(ctx, &pool);
    }
    for (uint8_t r = num_args; r < reg_count; ++r) {
        if (!(zero_mask & (UINT64_C(1) << r))) continue;
        const uint16_t ev = entry_vals[r];
        if (ev == ESPB_JIT_IR_NO_VALUE) continue;
        if (sc->physical_lo[ev] != ESPB_JIT_SSA_NO_PHYS) {
            emit_movi_n(ctx, sc->physical_lo[ev], 0);
            if (sc->intervals[ev].width == 64u)
                emit_movi_n(ctx, sc->physical_hi[ev], 0);
        } else {
            emit_movi_n(ctx, XT_A9, 0);
            emit_s32i(ctx, XT_A9, XT_A1, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[ev] * 8u));
            if (sc->intervals[ev].width == 64u)
                emit_s32i(ctx, XT_A9, XT_A1, (uint16_t)(XT_SAVE_AREA + sc->spill_slots[ev] * 8u + 4u));
        }
    }

    bool ok = true;
    XtensaSsaMove moves[XTENSA_SSA_MAX_MOVES];

    /* Track LDC.I32 constants 0/-1 and mark single-use CMPs that fuse with
       the following BR_IF (Xtensa materializes constants at use sites, so no
       LDC elimination pass is needed). */
    for (uint16_t idx = 0; idx < insn_count; ++idx) {
        const uint8_t dop = sc->insns[idx].decoded.opcode;
        if (dop != 0x16u && dop != 0x18u) continue;
        int32_t imm;
        if (dop == 0x16u) {
            int16_t imm16;
            memcpy(&imm16, body->code + sc->insns[idx].offset + 2u, sizeof(imm16));
            imm = imm16;
        } else {
            memcpy(&imm, body->code + sc->insns[idx].offset + 2u, sizeof(imm));
        }
        const uint16_t v = ir.insns[idx].result;
        if (v < value_count) {
            if (imm == 0) sc->const_kind[v] = 1u;
            else {
                const int8_t bi = xtensa_b4const_idx(imm);
                if (bi >= 0) sc->const_kind[v] = (uint8_t)(bi + 2);
            }
        }
    }
    for (uint16_t idx = 0; idx < insn_count; ++idx) {
        const uint8_t op = sc->insns[idx].decoded.opcode;
        if (op < 0xC0u || op > 0xC9u) continue;
        const uint16_t blk_id = sc->insn_to_block[idx];
        if (blk_id == ESPB_JIT_IR_NO_BLOCK || blk_id >= block_count) continue;
        const EspbJitIRBlock *blk = &ir.blocks[blk_id];
        if (idx + 1u != (uint16_t)(blk->first_insn + blk->insn_count - 1u)) continue;
        const EspbJitIRInsn *in = &ir.insns[idx];
        if (in->result >= value_count || sc->use_counts[in->result] != 1u) continue;
        if (ir.insns[blk->first_insn + blk->insn_count - 1u].opcode != 0x03u ||
            ir.insns[blk->first_insn + blk->insn_count - 1u].operand[0] != in->result) continue;
        sc->insn_fused_cmp[idx] = 1u;
    }

    for (uint16_t emit_index = 0; emit_index < block_count && ok; ++emit_index) {
        uint16_t b = ESPB_JIT_IR_NO_BLOCK;
        uint16_t next_emitted_block = ESPB_JIT_IR_NO_BLOCK;
        for (uint16_t candidate = 0; candidate < block_count; ++candidate) {
            if (sc->rpo_index[candidate] == emit_index) b = candidate;
            if (emit_index + 1u < block_count &&
                sc->rpo_index[candidate] == emit_index + 1u)
                next_emitted_block = candidate;
        }
        if (b == ESPB_JIT_IR_NO_BLOCK ||
            (emit_index + 1u < block_count &&
             next_emitted_block == ESPB_JIT_IR_NO_BLOCK)) {
            ok = false;
            break;
        }
        if (ctx->offset + 256u > ctx->capacity) { ok = false; break; }
        sc->block_native_off[b] = (uint32_t)ctx->offset;
        const EspbJitIRBlock *blk = &ir.blocks[b];
        const uint16_t first = blk->first_insn;
        const uint16_t last = (uint16_t)(first + blk->insn_count - 1u);

        XtConstTab ctab = {0};
        uint16_t bypass_val = ESPB_JIT_IR_NO_VALUE;
        for (uint16_t idx = first; idx <= last && ok; ++idx) {
            uint16_t next_bypass = ESPB_JIT_IR_NO_VALUE;
            if (ctx->offset + 192u > ctx->capacity) { ok = false; break; }
            const EspbJitAnalysisInsn *an = &sc->insns[idx];
            const EspbJitIRInsn *in = &ir.insns[idx];
            const uint8_t op = an->decoded.opcode;
            /* A dead LDC.I32 has no runtime effect. In particular, translators
               may leave the source constant beside MUL.I32.IMM8 even though
               the immediate is encoded in the multiply itself. */
            if (op == 0x18u && in->result < value_count &&
                sc->use_counts[in->result] == 0u)
                continue;
            const uint8_t *opc_bytes = body->code + an->offset;

            /* Single-use CMP + BR_IF fusion within the same basic block. */
            if (idx + 1u == last && op >= 0xC0u && op <= 0xC9u &&
                in->result < value_count && sc->use_counts[in->result] == 1u &&
                ir.insns[last].opcode == 0x03u && ir.insns[last].operand[0] == in->result) {
                const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                const uint8_t k0 = (v0 < value_count) ? sc->const_kind[v0] : 0u;
                const uint8_t k1 = (v1 == v0) ? k0 : ((v1 < value_count) ? sc->const_kind[v1] : 0u);
                uint8_t cond = 0u, lhs = 0u, rhs = 0u, var_side = 0u;
                uint8_t zsel = 0u, bi_op = 0u, b4_idx = 0u;
                bool zero_form = false, imm_form = false;
                uint8_t bz_reg = 0u;
                if ((op == 0xC0u || op == 0xC1u) && (k1 == 1u || k0 == 1u)) {
                    var_side = (k1 == 1u) ? 0u : 1u;
                    zsel = (op == 0xC0u) ? XT_BZ_BEQZ_SEL : XT_BZ_BNEZ_SEL;
                    zero_form = true;
                } else if (op == 0xC2u && k1 == 1u) {
                    var_side = 0u;
                    zsel = XT_BZ_BLTZ_SEL;
                    zero_form = true;
                } else if (op == 0xC5u && k1 == 1u) {
                    var_side = 0u;
                    zsel = XT_BZ_BGEZ_SEL;
                    zero_form = true;
                } else if (op == 0xC3u && k1 == 2u) {
                    var_side = 0u;
                    zsel = XT_BZ_BGEZ_SEL;
                    zero_form = true;
                } else if (op == 0xC4u && k1 == 2u) {
                    var_side = 0u;
                    zsel = XT_BZ_BLTZ_SEL;
                    zero_form = true;
                } else if ((op == 0xC0u || op == 0xC1u) && (k1 >= 2u || k0 >= 2u)) {
                    var_side = (k1 >= 2u) ? 0u : 1u;
                    b4_idx = (uint8_t)((var_side ? k0 : k1) - 2u);
                    bi_op = (op == 0xC0u) ? 0x26u : 0x66u;
                    imm_form = true;
                } else if (op == 0xC2u && k1 >= 2u) {
                    var_side = 0u;
                    b4_idx = (uint8_t)(k1 - 2u);
                    bi_op = 0xA6u;
                    imm_form = true;
                } else if (op == 0xC5u && k1 >= 2u) {
                    var_side = 0u;
                    b4_idx = (uint8_t)(k1 - 2u);
                    bi_op = 0xE6u;
                    imm_form = true;
                }
                if (zero_form || imm_form) {
                    /* Materialize (and reload, if spilled) before br_off is
                       captured below: ssa_read_lo can emit a load. */
                    bz_reg = ssa_read_lo(ctx, sc, (var_side ? v1 : v0), XT_A9);
                } else {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, v0, XT_A9);
                    const uint8_t p2 = (v1 == v0) ? p1 : ssa_read_lo(ctx, sc, v1, XT_A13);
                    if (!xtensa_cmp_branch_params(op, p1, p2, &cond, &lhs, &rhs)) { ok = false; break; }
                }
                const EspbJitAnalysisInsn *br_an = &sc->insns[last];
                const EspbJitIRInsn *br_in = &ir.insns[last];
                const bool taken_is_exit = (br_an->target_offset == body->code_size);
                const uint16_t taken_blk = taken_is_exit ? UINT16_MAX : blk->succ0;
                const uint16_t fall_blk = (last + 1u < insn_count && sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                    ? sc->insn_to_block[last + 1u] : UINT16_MAX;
                const uint16_t taken_moves = (!taken_is_exit)
                    ? ssa_collect_edge_moves(sc, &ir, b, taken_blk, moves) : 0u;
                const bool direct_taken = (!taken_is_exit && taken_moves == 0u);
                const uint32_t br_off = (uint32_t)ctx->offset;
                /* A directly-patched compare branch only spans imm8 (imm12 for
                   the BZ form). Use the inverted-branch-over-J trampoline when
                   the taken target is far: backward edges are measurable now,
                   forward ones are unknown unless they fall through. */
                bool cond_trampoline = false;
                if (direct_taken && taken_blk != next_emitted_block) {
                    if (sc->rpo_index[taken_blk] < emit_index) {
                        const int32_t disp = (int32_t)sc->block_native_off[taken_blk] -
                                             (int32_t)(br_off + 4u);
                        const int32_t lim = zero_form ? 2047 : 127;
                        cond_trampoline = (disp < -lim - 1 || disp > lim);
                    } else if (zero_form && !sc->has_call &&
                               (uint32_t)(insn_count - last) <= 120u) {
                        cond_trampoline = false;
                    } else if (!sc->has_call && fall_blk == next_emitted_block &&
                               taken_blk != UINT16_MAX &&
                               sc->rpo_index[taken_blk] == (uint16_t)(emit_index + 2u) &&
                               ir.blocks[fall_blk].insn_count == 1u &&
                               sc->insns[ir.blocks[fall_blk].first_insn].decoded.opcode == 0x02u &&
                               ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves) <= 4u &&
                               (ir.blocks[fall_blk].succ0 == UINT16_MAX ||
                                ssa_collect_edge_moves(sc, &ir, fall_blk, ir.blocks[fall_blk].succ0, moves) <= 4u)) {
                        cond_trampoline = false;
                    } else {
                        cond_trampoline = true;
                    }
                }
                if (zero_form) {
                    /* Direct branch to the taken block: branch when the
                       compare itself holds. With a taken body emitted inline
                       the branch is inverted and skips it to the fall side. */
                    emit_bz_s(ctx, (direct_taken && !cond_trampoline) ? zsel : xtensa_bz_invert(zsel),
                              bz_reg);
                } else if (imm_form) {
                    emit_bi_s(ctx, (direct_taken && !cond_trampoline) ? bi_op : (uint8_t)(bi_op ^ 0x40u),
                              bz_reg, b4_idx);
                } else {
                    emit_bcc_s(ctx, (direct_taken && !cond_trampoline) ? cond : (uint8_t)(cond ^ 8u), lhs, rhs);
                }
                if (direct_taken && !cond_trampoline) {
                    if (!ssa_add_patch(sc, br_off, taken_blk, 1u)) { ok = false; break; }
                } else if (direct_taken) {
                    const uint32_t j_off = (uint32_t)ctx->offset;
                    emit_j_placeholder(ctx);
                    if (!ssa_add_patch(sc, j_off, taken_blk, 0u)) { ok = false; break; }
                    if (!patch_bcc_signed_at(ctx, br_off, (int32_t)ctx->offset)) {
                        ok = false;
                        break;
                    }
                } else {
                    if (taken_is_exit) {
                        xt_stage_exit(ctx, sc, br_in, 1u);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u)) { ok = false; break; }
                    } else {
                        ssa_emit_parallel_moves(ctx, sc, moves, taken_moves);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, taken_blk, 0u)) { ok = false; break; }
                    }
                    if (!patch_bcc_signed_at(ctx, br_off, (int32_t)ctx->offset)) {
                        ok = false;
                        break;
                    }
                }

                if (fall_blk == UINT16_MAX) {
                    emit_movi_n(ctx, XT_A2, 0);
                    emit_movi_n(ctx, XT_A3, 0);
                    const uint32_t j_off = (uint32_t)ctx->offset;
                    emit_j_placeholder(ctx);
                    if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u)) { ok = false; break; }
                } else {
                    const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                    ssa_emit_parallel_moves(ctx, sc, moves, fall_moves);
                    if (fall_blk != next_emitted_block) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, fall_blk, 0u)) { ok = false; break; }
                    }
                }
                break; /* consumed both CMP and BR_IF */
            }

            switch (op) {
                case 0x00:
                case 0x01:
                    break;
                case 0x05: /* UNREACHABLE: trap */
                    emit_u8(ctx, 0x00); emit_u8(ctx, 0x00); emit_u8(ctx, 0x00); /* ILL */
                    break;
                case 0x0F: { /* RETURN */
                    xt_stage_exit(ctx, sc, in, 0u);
                    if (emit_index + 1u != block_count) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u)) ok = false;
                    }
                    break;
                }
                case 0x02: { /* BR */
                    if (an->target_offset == body->code_size) {
                        xt_stage_exit(ctx, sc, in, 0u);
                        if (emit_index + 1u != block_count) {
                            const uint32_t j_off = (uint32_t)ctx->offset;
                            emit_j_placeholder(ctx);
                            if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u)) ok = false;
                        }
                    } else {
                        const uint16_t succ = blk->succ0;
                        const uint16_t mc = ssa_collect_edge_moves(sc, &ir, b, succ, moves);
                        ssa_emit_parallel_moves(ctx, sc, moves, mc);
                        if (succ != next_emitted_block) {
                            const uint32_t j_off = (uint32_t)ctx->offset;
                            emit_j_placeholder(ctx);
                            if (!ssa_add_patch(sc, j_off, succ, 0u)) ok = false;
                        }
                    }
                    break;
                }
                case 0x03: { /* BR_IF */
                    const uint8_t cond_r = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const bool taken_is_exit = (an->target_offset == body->code_size);
                    const uint16_t taken_blk = taken_is_exit ? UINT16_MAX : blk->succ0;
                    const uint16_t fall_blk = (last + 1u < insn_count && sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                        ? sc->insn_to_block[last + 1u] : UINT16_MAX;
                    const uint16_t taken_moves = (!taken_is_exit)
                        ? ssa_collect_edge_moves(sc, &ir, b, taken_blk, moves) : 0u;
                    /* Universal pair: BEQZ skips the taken path, the taken path
                       ends in j; the short-skip patch always fits imm8. */
                    const uint32_t beqz_off = (uint32_t)ctx->offset;
                    emit_bz_s(ctx, XT_BZ_BEQZ_SEL, cond_r);
                    if (taken_is_exit) {
                        xt_stage_exit(ctx, sc, in, 1u);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u)) { ok = false; break; }
                    } else {
                        ssa_emit_parallel_moves(ctx, sc, moves, taken_moves);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, taken_blk, 0u)) { ok = false; break; }
                    }
                    if (!patch_bcc_signed_at(ctx, beqz_off, (int32_t)ctx->offset)) {
                        ok = false;
                        break;
                    }
                    if (fall_blk == UINT16_MAX) {
                        emit_movi_n(ctx, XT_A2, 0);
                        emit_movi_n(ctx, XT_A3, 0);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u)) { ok = false; break; }
                    } else {
                        const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                        ssa_emit_parallel_moves(ctx, sc, moves, fall_moves);
                        if (fall_blk != next_emitted_block) {
                            const uint32_t j_off = (uint32_t)ctx->offset;
                            emit_j_placeholder(ctx);
                            if (!ssa_add_patch(sc, j_off, fall_blk, 0u)) ok = false;
                        }
                    }
                    break;
                }
                case 0x04: { /* BR_TABLE */
                    const uint8_t idx_r = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint16_t case_count = an->decoded.branch_target_count;
                    for (uint16_t k = 0; k < case_count && ok; ++k) {
                        uint32_t cmp_off;
                        if (k == 0u) {
                            cmp_off = (uint32_t)ctx->offset;
                            emit_bz_s(ctx, XT_BZ_BNEZ_SEL, idx_r);
                        } else {
                            const int8_t bi = xtensa_b4const_idx((int32_t)k);
                            if (bi >= 0) {
                                cmp_off = (uint32_t)ctx->offset;
                                emit_bi_s(ctx, 0x66u, idx_r, (uint8_t)bi);
                            } else {
                                emit_movi_n(ctx, XT_A13, (int16_t)k);
                                cmp_off = (uint32_t)ctx->offset;
                                emit_bcc_s(ctx, XT_CC_BNE, idx_r, XT_A13);
                            }
                        }
                        const uint16_t case_blk = blk->extra_succ[k];
                        const uint16_t case_moves = ssa_collect_edge_moves(sc, &ir, b, case_blk, moves);
                        ssa_emit_parallel_moves(ctx, sc, moves, case_moves);
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, case_blk, 0u)) { ok = false; break; }
                        if (!patch_bcc_signed_at(ctx, cmp_off, (int32_t)ctx->offset)) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) break;
                    const uint16_t dflt_blk = blk->succ0;
                    const uint16_t dflt_moves = ssa_collect_edge_moves(sc, &ir, b, dflt_blk, moves);
                    ssa_emit_parallel_moves(ctx, sc, moves, dflt_moves);
                    if (dflt_blk != next_emitted_block) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, dflt_blk, 0u)) ok = false;
                    }
                    break;
                }
                case 0x10: case 0x11: case 0x12: case 0xBC: case 0xBD: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    xt_mov(ctx, pd, p1);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x13: { /* MOV.I64 */
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, in->operand[0], XT_A13);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    if (pd_lo == p1_hi && pd_hi == p1_lo) {
                        xt_mov(ctx, XT_A8, p1_lo);
                        xt_mov(ctx, pd_hi, p1_hi);
                        xt_mov(ctx, pd_lo, XT_A8);
                    } else if (pd_lo == p1_hi) {
                        xt_mov(ctx, pd_hi, p1_hi);
                        xt_mov(ctx, pd_lo, p1_lo);
                    } else {
                        xt_mov(ctx, pd_lo, p1_lo);
                        xt_mov(ctx, pd_hi, p1_hi);
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x16: {
                    if (sc->is_remat[in->result]) break;
                    int16_t imm16;
                    memcpy(&imm16, opc_bytes + 2, sizeof(imm16));
                    if (xt_record_const(sc, &ir, &ctab, idx, last, in->result, value_count, (int32_t)imm16)) break;
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    ssa_emit_li32(ctx, &pool, pd, (int32_t)imm16);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x18:
                case 0x1C: {
                    if (sc->is_remat[in->result]) break;
                    int32_t imm32;
                    memcpy(&imm32, opc_bytes + 2, sizeof(imm32));
                    if (xt_record_const(sc, &ir, &ctab, idx, last, in->result, value_count, imm32)) break;
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    ssa_emit_li32(ctx, &pool, pd, imm32);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x19: {
                    uint64_t imm64;
                    memcpy(&imm64, opc_bytes + 2, sizeof(imm64));
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    ssa_emit_li32(ctx, &pool, pd_lo, (int32_t)(uint32_t)imm64);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    ssa_emit_li32(ctx, &pool, pd_hi, (int32_t)(uint32_t)(imm64 >> 32));
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x1A: {
                    uint32_t f32_bits;
                    memcpy(&f32_bits, opc_bytes + 2, sizeof(f32_bits));
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    ssa_emit_li32(ctx, &pool, pd, (int32_t)f32_bits);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x1B: {
                    uint32_t lo_word, hi_word;
                    memcpy(&lo_word, opc_bytes + 2, sizeof(lo_word));
                    memcpy(&hi_word, opc_bytes + 6, sizeof(hi_word));
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    ssa_emit_li32(ctx, &pool, pd_lo, (int32_t)lo_word);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    ssa_emit_li32(ctx, &pool, pd_hi, (int32_t)hi_word);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x1D: case 0x1E: { /* LD_GLOBAL_ADDR / LD_GLOBAL via helpers */
                    const uint8_t rd_byte = an->decoded.result_reg[0];
                    uint16_t g_idx;
                    memcpy(&g_idx, opc_bytes + 2, sizeof(g_idx));
                    const uint16_t gx_off = (uint16_t)(save_area + spill_bytes + 8u);
                    emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                    ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)g_idx);
                    xt_mov(ctx, XT_A12, XT_A1);
                    emit_addi_large(ctx, XT_A12, (int32_t)gx_off);
                    emit_movi_n(ctx, XT_A13, 1);
                    emit_movi_n(ctx, XT_A14, 0);
                    (void)rd_byte;
                    emit_call_helper(ctx, &pool, (op == 0x1Du)
                        ? (void *)&espb_jit_ld_global_addr : (void *)&espb_jit_ld_global);
                    if (!internal_abi) ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A13);
                        emit_l32i(ctx, pd_lo, XT_A1, gx_off);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        if (sc->intervals[in->result].width == 64u) {
                            const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A9);
                            emit_l32i(ctx, pd_hi, XT_A1, (uint16_t)(gx_off + 4u));
                            ssa_commit_hi(ctx, sc, in->result, pd_hi);
                        }
                    }
                    break;
                }
                case 0x1F: { /* ST_GLOBAL: inline aligned 64-bit module globals, helper fallback */
                    uint16_t g_idx;
                    memcpy(&g_idx, opc_bytes + 1, sizeof(g_idx));
                    const uint16_t sv = in->operand[0];
                    if (sv == ESPB_JIT_IR_NO_VALUE) { ok = false; break; }

                    const EspbModule *st_module = instance ? instance->module : NULL;
                    const EspbGlobalDesc *st_global =
                        (st_module && g_idx < st_module->num_globals)
                            ? &st_module->globals[g_idx] : NULL;
                    const bool inline_u64_type =
                        st_global && st_global->mutability &&
                        (st_global->type == ESPB_TYPE_I64 ||
                         st_global->type == ESPB_TYPE_U64 ||
                         st_global->type == ESPB_TYPE_F64);
                    const bool inline_data_global =
                        inline_u64_type &&
                        st_global->init_kind == ESPB_INIT_KIND_DATA_OFFSET &&
                        instance->memory_data &&
                        instance->memory_size_bytes >= 8u &&
                        st_global->initializer.data_section_offset <= instance->memory_size_bytes - 8u &&
                        st_global->initializer.data_section_offset <= INT32_MAX &&
                        (((uintptr_t)instance->memory_data & 3u) == 0u) &&
                        ((st_global->initializer.data_section_offset & 3u) == 0u);
                    const bool inline_globals_global =
                        inline_u64_type &&
                        st_global->init_kind != ESPB_INIT_KIND_DATA_OFFSET &&
                        g_idx <= 255u && instance->globals_data &&
                        instance->global_offsets &&
                        instance->globals_data_size >= 8u &&
                        instance->global_offsets[g_idx] <= instance->globals_data_size - 8u &&
                        (((uintptr_t)instance->globals_data & 3u) == 0u) &&
                        ((instance->global_offsets[g_idx] & 3u) == 0u);
                    const bool inline_u64_global = inline_data_global || inline_globals_global;

                    if (inline_u64_global && sc->intervals[sv].width == 64u) {
                        /* The module descriptor and global layout are immutable.
                           Load the per-instance base/offset, but avoid the generic
                           helper call and its Value/v_regs marshaling. a8/a13 are
                           reserved emitter scratch, outside the SSA allocation pool. */
                        const uint8_t s_lo = ssa_read_lo(ctx, sc, sv, XT_A9);
                        const uint8_t s_hi = ssa_read_hi(ctx, sc, sv, XT_A13);
                        xt_mov(ctx, XT_A8, s_lo);
                        xt_mov(ctx, XT_A13, s_hi);
                        emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                        if (inline_data_global) {
                            emit_l32i(ctx, XT_A11, XT_A10, (uint16_t)offsetof(EspbInstance, memory_data));
                            emit_addi_large(ctx, XT_A11,
                                (int32_t)st_global->initializer.data_section_offset);
                        } else {
                            emit_l32i(ctx, XT_A11, XT_A10, (uint16_t)offsetof(EspbInstance, globals_data));
                            emit_l32i(ctx, XT_A12, XT_A10, (uint16_t)offsetof(EspbInstance, global_offsets));
                            emit_l32i(ctx, XT_A12, XT_A12, (uint16_t)(g_idx * 4u));
                            emit_add3(ctx, XT_A11, XT_A11, XT_A12);
                        }
                        emit_s32i(ctx, XT_A8, XT_A11, 0u);
                        emit_s32i(ctx, XT_A13, XT_A11, 4u);
                        break;
                    }

                    const uint16_t gx_off = (uint16_t)(save_area + spill_bytes + 8u);
                    const uint8_t s_lo = ssa_read_lo(ctx, sc, sv, XT_A9);
                    emit_s32i(ctx, s_lo, XT_A1, gx_off);
                    if (sc->intervals[sv].width == 64u) {
                        const uint8_t s_hi = ssa_read_hi(ctx, sc, sv, XT_A13);
                        emit_s32i(ctx, s_hi, XT_A1, (uint16_t)(gx_off + 4u));
                    } else {
                        emit_movi_n(ctx, XT_A9, 0);
                        emit_s32i(ctx, XT_A9, XT_A1, (uint16_t)(gx_off + 4u));
                    }
                    emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                    ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)g_idx);
                    xt_mov(ctx, XT_A12, XT_A1);
                    emit_addi_large(ctx, XT_A12, (int32_t)gx_off);
                    emit_movi_n(ctx, XT_A13, 1);
                    emit_movi_n(ctx, XT_A14, 0);
                    emit_call_helper(ctx, &pool, (void *)&espb_jit_st_global);
                    if (!internal_abi) ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    break;
                }
                case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
                case 0x26: case 0x27: case 0x28: case 0x29: case 0x2A:
                case 0x2B: case 0x2C: case 0x2D: {
                    int32_t c0 = 0, c1 = 0;
                    const bool k0 = xt_cget(sc, &ctab, in->operand[0], &c0);
                    const bool k1 = xt_cget(sc, &ctab, in->operand[1], &c1);
                    if (xt_try_fold_alu32(ctx, sc, &pool, &ir, &ctab, in, op, idx, last, value_count, k0, c0, k1, c1))
                        break;
                    const bool can_bypass_alu = (op == 0x20u || op == 0x21u || op == 0x22u ||
                                                 op == 0x28u || op == 0x29u || op == 0x2Au);
                    const uint8_t p1 = (can_bypass_alu && in->operand[0] == bypass_val)
                        ? XT_A8 : ((k0 && xt_cskipped(&ctab, in->operand[0]))
                                      ? (ssa_emit_li32(ctx, &pool, XT_A9, c0), XT_A9)
                                      : ssa_read_lo(ctx, sc, in->operand[0], XT_A9));
                    const uint8_t p2 = (in->operand[1] == in->operand[0])
                        ? p1 : ((can_bypass_alu && in->operand[1] == bypass_val)
                            ? XT_A8 : ((k1 && xt_cskipped(&ctab, in->operand[1]))
                                          ? (ssa_emit_li32(ctx, &pool, XT_A13, c1), XT_A13)
                                          : ssa_read_lo(ctx, sc, in->operand[1], XT_A13)));
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A8);
                    switch (op) {
                        case 0x20: emit_add3(ctx, pd, p1, p2); break;
                        case 0x21: emit_sub3(ctx, pd, p1, p2); break;
                        case 0x22: emit_mull3(ctx, pd, p1, p2); break;
                        case 0x23: emit_quos3(ctx, pd, p1, p2); break;
                        case 0x24: emit_rems3(ctx, pd, p1, p2); break;
                        case 0x26: emit_quou3(ctx, pd, p1, p2); break;
                        case 0x27: emit_remu3(ctx, pd, p1, p2); break;
                        case 0x28: emit_and3(ctx, pd, p1, p2); break;
                        case 0x29: emit_or3(ctx, pd, p1, p2); break;
                        case 0x2A: emit_xor3(ctx, pd, p1, p2); break;
                        case 0x2B: ssa_emit_shl_reg(ctx, pd, p1, p2); break;
                        case 0x2C: ssa_emit_sar_reg(ctx, pd, p1, p2); break;
                        case 0x2D: ssa_emit_shr_reg(ctx, pd, p1, p2); break;
                        default: ok = false; break;
                    }
                    if (!ok) break;
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x2E: { /* NOT.I32: XOR with -1 */
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    emit_movi_n(ctx, XT_A8, -1);
                    emit_xor3(ctx, pd, p1, XT_A8);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x30: { /* ADD.I64 */
                    const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                    const bool dbl = (v0 == v1);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    if (dbl) {
                        const uint8_t p_lo = xt_read_n(ctx, sc, v0, false, XT_A8);
                        const uint8_t p_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                        emit_srli(ctx, XT_A9, p_lo, 31u);
                        xt_mov(ctx, pd_lo, p_lo);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        xt_mov(ctx, pd_hi, p_hi);
                        emit_add3(ctx, pd_hi, pd_hi, pd_hi);
                        emit_add3(ctx, pd_hi, pd_hi, XT_A9);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    } else {
                        const uint8_t t4 = xt_pick_i64_temp(sc, &ir, idx, b, blk->first_insn, pd_lo, pd_hi);
                        if (t4 == 0u) { ok = false; break; }
                        const uint8_t p1_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                        const uint8_t p2_hi = xt_read_n(ctx, sc, v1, true, t4);
                        const uint8_t p1_lo = xt_read_n(ctx, sc, v0, false, XT_A9);
                        const uint8_t p2_lo = xt_read_n(ctx, sc, v1, false, XT_A8);
                        emit_add3(ctx, pd_lo, p1_lo, p2_lo);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        xt_mov(ctx, pd_hi, p1_hi);
                        emit_add3(ctx, pd_hi, pd_hi, p2_hi);
                        const uint32_t pos = emit_bcc_s(ctx, XT_CC_BGEU, pd_lo, p2_lo);
                        emit_addi(ctx, pd_hi, pd_hi, 1);
                        if (!patch_bcc_signed_at(ctx, pos, (int32_t)ctx->offset)) { ok = false; break; }
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0x31: { /* SUB.I64 */
                    const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    const uint8_t t4 = xt_pick_i64_temp(sc, &ir, idx, b, blk->first_insn, pd_lo, pd_hi);
                    if (t4 == 0u) { ok = false; break; }
                    const uint8_t p1_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                    const uint8_t p2_hi = xt_read_n(ctx, sc, v1, true, t4);
                    const uint8_t p1_lo = xt_read_n(ctx, sc, v0, false, XT_A9);
                    const uint8_t p2_lo = xt_read_n(ctx, sc, v1, false, XT_A8);
                    emit_sub3(ctx, pd_lo, p1_lo, p2_lo);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    xt_mov(ctx, pd_hi, p1_hi);
                    emit_sub3(ctx, pd_hi, pd_hi, p2_hi);
                    const uint32_t bpos = emit_bcc_s(ctx, XT_CC_BGEU, p1_lo, p2_lo);
                    emit_addi(ctx, pd_hi, pd_hi, -1);
                    if (!patch_bcc_signed_at(ctx, bpos, (int32_t)ctx->offset)) { ok = false; break; }
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x32: { /* MUL.I64 inline (MULL + MULUH) */
                    const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                    uint8_t t4 = xt_pick_i64_temp(sc, &ir, idx, b, blk->first_insn, XT_A8, XT_A13);
                    if (t4 == 0u) { if (sc->use_a15) { ok = false; break; } t4 = XT_A15; }
                    xt_emit_mul64_vals(ctx, sc, v0, v1, in->result, t4, vregs_off, false, 0);
                    break;
                }
                case 0x33: case 0x34: case 0x36: case 0x37: {
                    /* DIV/REM.I64 via helpers */
                    XtensaSsaMove tm[4];
                    uint16_t tn = 0u;
                    const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                    const bool w0 = (sc->intervals[v0].width == 64u);
                    const bool w1 = (sc->intervals[v1].width == 64u);
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, v0, false)};
                    if (w0) tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, v0, true)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, v1, false)};
                    if (w1) tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, v1, true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    if (!w0) emit_movi_n(ctx, XT_A11, 0);
                    if (!w1) emit_movi_n(ctx, XT_A13, 0);
                    switch (op) {
                        case 0x33: emit_call_helper(ctx, &pool, (void *)&jit_helper_divs64); break;
                        case 0x34: emit_call_helper(ctx, &pool, (void *)&jit_helper_rems64); break;
                        case 0x36: emit_call_helper(ctx, &pool, (void *)&jit_helper_divu64); break;
                        default: emit_call_helper(ctx, &pool, (void *)&jit_helper_remu64); break;
                    }
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    xt_commit_pair_a10_a11(ctx, sc, in->result);
                    break;
                }
                case 0x38: case 0x39: case 0x3A: { /* AND/OR/XOR.I64 */
                    const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A8);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    /* Lo halves first (a13 is the only temp left for p2_lo);
                       hi halves are read and lo is committed only afterwards,
                       so the commit cannot clobber the re-read sources. */
                    const uint8_t p1_lo = xt_read_n(ctx, sc, v0, false, XT_A8);
                    const uint8_t p2_lo = (v0 == v1) ? p1_lo : xt_read_n(ctx, sc, v1, false, XT_A13);
                    switch (op) {
                        case 0x38: emit_and3(ctx, pd_lo, p1_lo, p2_lo); break;
                        case 0x39: emit_or3(ctx, pd_lo, p1_lo, p2_lo); break;
                        default: emit_xor3(ctx, pd_lo, p1_lo, p2_lo); break;
                    }
                    const uint8_t p1_hi = xt_read_n(ctx, sc, v0, true, XT_A9);
                    const uint8_t p2_hi = (v0 == v1) ? p1_hi : xt_read_n(ctx, sc, v1, true, XT_A13);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    switch (op) {
                        case 0x38: emit_and3(ctx, pd_hi, p1_hi, p2_hi); break;
                        case 0x39: emit_or3(ctx, pd_hi, p1_hi, p2_hi); break;
                        default: emit_xor3(ctx, pd_hi, p1_hi, p2_hi); break;
                    }
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x3B: case 0x3C: case 0x3D: {
                    /* SHL/SHR/USHR.I64 inline (SSL/SSR + SRC + SLL/SRL/SRA) */
                    xt_emit_shift64_inline(ctx, sc, op, in->operand[0], in->operand[1],
                                           in->result, &ok);
                    break;
                }
                case 0x3E: { /* NOT.I64: XOR both halves with -1 */
                    const uint16_t v0 = in->operand[0];
                    const uint8_t p1_lo = xt_read_n(ctx, sc, v0, false, XT_A9);
                    const uint8_t p1_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    emit_movi_n(ctx, XT_A8, -1);
                    emit_xor3(ctx, pd_lo, p1_lo, XT_A8);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    emit_xor3(ctx, pd_hi, p1_hi, XT_A8);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x40: case 0x41: case 0x42: case 0x43: case 0x44:
                case 0x45: case 0x46: case 0x47: case 0x48: case 0x49:
                case 0x4A: case 0x4B: {
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    bool do_bypass = false;
                    if ((op == 0x40u || op == 0x41u || op == 0x47u || op == 0x48u) &&
                        idx < last &&
                        in->result < value_count &&
                        sc->use_counts[in->result] == 1u &&
                        sc->intervals[in->result].width == 32u &&
                        sc->physical_lo[in->result] == ESPB_JIT_SSA_NO_PHYS &&
                        !sc->is_remat[in->result] &&
                        !sc->vregs_resident[in->result]) {
                        const uint8_t nop = sc->insns[idx + 1u].decoded.opcode;
                        const EspbJitIRInsn *nin = &ir.insns[idx + 1u];
                        if ((nop == 0x20u || nop == 0x21u || nop == 0x22u ||
                             nop == 0x28u || nop == 0x29u || nop == 0x2Au) &&
                            nin->operand_count >= 2u &&
                            ((nin->operand[0] == in->result) ^ (nin->operand[1] == in->result))) {
                            do_bypass = true;
                        }
                    }
                    const uint8_t pd = do_bypass ? XT_A8 : ssa_dest_lo(sc, in->result, XT_A13);
                    const int8_t simm = (int8_t)opc_bytes[3];
                    const uint8_t uimm = opc_bytes[3];
                    switch (op) {
                        case 0x40:
                            if (simm == 0) xt_mov(ctx, pd, p1);
                            else emit_addi(ctx, pd, p1, simm);
                            break;
                        case 0x41:
                            if (simm != -128) emit_addi(ctx, pd, p1, (int8_t)(-(int32_t)simm));
                            else { xt_mov(ctx, pd, p1); emit_addi_large(ctx, pd, 128); }
                            break;
                        case 0x42:
                            if (simm == 0) {
                                emit_movi_n(ctx, pd, 0);
                            } else if (simm == 3) {
                                emit_addx2(ctx, pd, p1, p1);
                            } else if (simm == 5) {
                                emit_addx4(ctx, pd, p1, p1);
                            } else if (simm == 9) {
                                emit_addx8(ctx, pd, p1, p1);
                            } else if (simm == 17 || simm == 33 || simm == 65) {
                                const uint8_t sh = (simm == 17) ? 4u : (simm == 33) ? 5u : 6u;
                                const uint8_t t = (p1 == XT_A9) ? XT_A8 : XT_A9;
                                emit_slli(ctx, t, p1, sh);
                                emit_add3(ctx, pd, p1, t);
                            } else if (simm > 1 && (((uint8_t)simm & ((uint8_t)simm - 1u)) == 0u)) {
                                uint8_t shift = 0u;
                                uint8_t factor = (uint8_t)simm;
                                while (factor > 1u) { factor >>= 1; ++shift; }
                                emit_slli(ctx, pd, p1, shift);
                            } else if (simm == 1) {
                                xt_mov(ctx, pd, p1);
                            } else {
                                const uint8_t p1_safe = (p1 == XT_A9) ? (xt_mov(ctx, XT_A8, p1), XT_A8) : p1;
                                emit_movi_n(ctx, XT_A9, simm);
                                emit_mull3(ctx, pd, p1_safe, XT_A9);
                            }
                            break;
                        case 0x43: case 0x44:
                            if (uimm == 0u) emit_movi_n(ctx, pd, 0);
                            else if (op == 0x44u && uimm == 1u) xt_mov(ctx, pd, p1);
                            else if (op == 0x44u && (uimm & (uimm - 1u)) == 0u) {
                                uint8_t sh = 0u, m = uimm;
                                while (m >>= 1u) ++sh;
                                emit_srli(ctx, pd, p1, sh);
                            } else {
                                const uint8_t p1_safe = (p1 == XT_A9) ? (xt_mov(ctx, XT_A8, p1), XT_A8) : p1;
                                emit_movi_n(ctx, XT_A9, (int16_t)uimm);
                                if (op == 0x43u) emit_quos3(ctx, pd, p1_safe, XT_A9);
                                else emit_quou3(ctx, pd, p1_safe, XT_A9);
                            }
                            break;
                        case 0x45: case 0x46:
                            if (uimm == 0u) emit_movi_n(ctx, pd, 0);
                            else if (op == 0x46u && uimm == 1u) emit_movi_n(ctx, pd, 0);
                            else if (op == 0x46u && (uimm & (uimm - 1u)) == 0u) {
                                uint8_t w = 0u, m = uimm;
                                while (m >>= 1u) ++w;
                                emit_extui(ctx, pd, p1, 0u, w);
                            } else {
                                const uint8_t p1_safe = (p1 == XT_A9) ? (xt_mov(ctx, XT_A8, p1), XT_A8) : p1;
                                emit_movi_n(ctx, XT_A9, (int16_t)uimm);
                                if (op == 0x45u) emit_rems3(ctx, pd, p1_safe, XT_A9);
                                else emit_remu3(ctx, pd, p1_safe, XT_A9);
                            }
                            break;
                        case 0x47:
                            emit_srai(ctx, pd, p1, (uint8_t)(uimm & 0x1Fu));
                            break;
                        case 0x48:
                            emit_srli(ctx, pd, p1, (uint8_t)(uimm & 0x1Fu));
                            break;
                        case 0x49: ssa_emit_and_i32(ctx, &pool, pd, p1, simm); break;
                        case 0x4A: ssa_emit_or_i32(ctx, &pool, pd, p1, simm); break;
                        default: ssa_emit_xor_i32(ctx, &pool, pd, p1, simm); break;
                    }
                    if (!ok) break;
                    if (do_bypass) next_bypass = in->result;
                    else ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x50: case 0x51: case 0x52: case 0x53: case 0x54:
                case 0x55: case 0x56: {
                    /* I64 ops with a signed 8-bit immediate. */
                    const uint16_t v0 = in->operand[0];
                    const int8_t simm = (int8_t)opc_bytes[3];
                    if ((op == 0x53u || op == 0x54u || op == 0x55u || op == 0x56u) && simm == 0) {
                        ok = false;
                        break;
                    }
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    if (op == 0x52u) {
                        uint8_t t4 = xt_pick_i64_temp(sc, &ir, idx, b, blk->first_insn, XT_A8, XT_A13);
                        if (t4 == 0u) { if (sc->use_a15) { ok = false; break; } t4 = XT_A15; }
                        xt_emit_mul64_vals(ctx, sc, v0, ESPB_JIT_IR_NO_VALUE, in->result,
                                           t4, vregs_off, true, simm);
                        break;
                    }
                    if (op == 0x53u || op == 0x54u || op == 0x55u || op == 0x56u) {
                        /* helper-based: (a10,a11) = value, a12/a13 = immediate */
                        const bool w0 = (sc->intervals[v0].width == 64u);
                        XtensaSsaMove tm[2];
                        uint16_t tn = 0u;
                        tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, v0, false)};
                        if (w0) tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, v0, true)};
                        ssa_emit_parallel_moves(ctx, sc, tm, tn);
                        if (!w0) emit_movi_n(ctx, XT_A11, 0);
                        if (op == 0x53u || op == 0x55u) {
                            emit_movi_n(ctx, XT_A12, simm);
                            emit_movi_n(ctx, XT_A13, simm < 0 ? -1 : 0);
                        } else {
                            emit_movi_n(ctx, XT_A12, (int16_t)(uint8_t)simm);
                            emit_movi_n(ctx, XT_A13, 0);
                        }
                        switch (op) {
                            case 0x53: emit_call_helper(ctx, &pool, (void *)&jit_helper_divs64); break;
                            case 0x54: emit_call_helper(ctx, &pool, (void *)&jit_helper_divu64); break;
                            case 0x55: emit_call_helper(ctx, &pool, (void *)&jit_helper_rems64); break;
                            default: emit_call_helper(ctx, &pool, (void *)&jit_helper_remu64); break;
                        }
                        ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                        xt_commit_pair_a10_a11(ctx, sc, in->result);
                        break;
                    }
                    /* ADD/SUB.I64.IMM8: the carry/borrow is a branch-adjust of
                       the high half (no carry register needed). */
                    const int32_t eff = (op == 0x50u) ? (int32_t)simm : -(int32_t)simm;
                    const uint8_t p1_lo = xt_read_n(ctx, sc, v0, false, XT_A9);
                    const uint8_t p1_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                    xt_mov(ctx, pd_lo, p1_lo);
                    if (eff != 0) emit_addi_large(ctx, pd_lo, eff);
                    xt_mov(ctx, pd_hi, p1_hi);
                    if (eff > 0) {
                        const uint32_t pos = emit_bcc_s(ctx, XT_CC_BGEU, pd_lo, p1_lo);
                        emit_addi(ctx, pd_hi, pd_hi, 1);
                        if (!patch_bcc_signed_at(ctx, pos, (int32_t)ctx->offset)) { ok = false; break; }
                    } else if (eff < 0) {
                        const uint32_t pos = emit_bcc_s(ctx, XT_CC_BGEU, p1_lo, pd_lo);
                        emit_addi(ctx, pd_hi, pd_hi, -1);
                        if (!patch_bcc_signed_at(ctx, pos, (int32_t)ctx->offset)) { ok = false; break; }
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x58: { /* SHRU.I64.IMM8 */
                    const uint8_t sh = (uint8_t)(opc_bytes[3] & 63u);
                    const uint16_t v0 = in->operand[0];
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    if (sh == 0u) {
                        const uint8_t p_lo = xt_read_n(ctx, sc, v0, false, XT_A8);
                        const uint8_t p_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                        if (pd_lo == p_hi) {
                            xt_mov(ctx, XT_A8, p_lo);
                            xt_mov(ctx, pd_hi, p_hi);
                            xt_mov(ctx, pd_lo, XT_A8);
                        } else {
                            xt_mov(ctx, pd_lo, p_lo);
                            xt_mov(ctx, pd_hi, p_hi);
                        }
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    } else if (sh < 32u) {
                        const uint8_t p_lo = xt_read_n(ctx, sc, v0, false, XT_A8);
                        const uint8_t p_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                        emit_ssai(ctx, sh);
                        if (pd_lo == p_hi) {
                            emit_src(ctx, XT_A8, p_hi, p_lo);
                            emit_srli(ctx, pd_hi, p_hi, sh);
                            xt_mov(ctx, pd_lo, XT_A8);
                        } else {
                            emit_src(ctx, pd_lo, p_hi, p_lo);
                            emit_srli(ctx, pd_hi, p_hi, sh);
                        }
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    } else if (sh == 32u) {
                        const uint8_t p_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                        xt_mov(ctx, pd_lo, p_hi);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        emit_movi_n(ctx, pd_hi, 0);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    } else {
                        const uint8_t p_hi = xt_read_n(ctx, sc, v0, true, XT_A13);
                        emit_srli(ctx, pd_lo, p_hi, (uint8_t)(sh - 32u));
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        emit_movi_n(ctx, pd_hi, 0);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x7B: {
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base = ssa_read_lo(ctx, sc, in->operand[1], XT_A9);
                    uint8_t val = xt_read_n(ctx, sc, in->operand[0], false, XT_A8);
                    if (op == 0x7Bu) {
                        /* STORE.BOOL: normalize to 0/1 (MOVNEZ val, 1, val) */
                        emit_movi_n(ctx, XT_A13, 1);
                        emit_movz(ctx, val, XT_A13, val, 9u);
                    }
                    switch (op) {
                        case 0x70: case 0x71: ssa_emit_mem_store8(ctx, &pool, val, base, off); break;
                        case 0x72: case 0x73: ssa_emit_mem_store16(ctx, &pool, val, base, off); break;
                        default: ssa_emit_mem_store32(ctx, &pool, val, base, off); break;
                    }
                    break;
                }
                case 0x76: { /* STORE.I64 */
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base = ssa_read_lo(ctx, sc, in->operand[1], XT_A9);
                    if (off >= 0 && off + 4 <= 1020 && (off & 3u) == 0u) {
                        const uint8_t v_lo = xt_read_n(ctx, sc, in->operand[0], false, XT_A8);
                        const uint8_t v_hi = xt_read_n(ctx, sc, in->operand[0], true, XT_A13);
                        emit_s32i(ctx, v_lo, base, (uint16_t)off);
                        emit_s32i(ctx, v_hi, base, (uint16_t)(off + 4u));
                    } else {
                        xt_mem_addr(ctx, &pool, base, off);
                        const uint8_t v_lo = xt_read_n(ctx, sc, in->operand[0], false, XT_A8);
                        const uint8_t v_hi = xt_read_n(ctx, sc, in->operand[0], true, XT_A9);
                        emit_s32i(ctx, v_lo, XT_A13, 0u);
                        emit_s32i(ctx, v_hi, XT_A13, 4u);
                    }
                    break;
                }
                case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: {
                    /* F32 binary ops via soft-float helpers (bit patterns) */
                    XtensaSsaMove tm[2];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    switch (op) {
                        case 0x60: emit_call_helper(ctx, &pool, (void *)&jit_helper_fadd_f32_bits); break;
                        case 0x61: emit_call_helper(ctx, &pool, (void *)&jit_helper_fsub_f32_bits); break;
                        case 0x62: emit_call_helper(ctx, &pool, (void *)&jit_helper_fmul_f32_bits); break;
                        case 0x63: emit_call_helper(ctx, &pool, (void *)&jit_helper_fdiv_f32_bits); break;
                        case 0x64: emit_call_helper(ctx, &pool, (void *)&jit_helper_fmin_f32_bits); break;
                        default: emit_call_helper(ctx, &pool, (void *)&jit_helper_fmax_f32_bits); break;
                    }
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                    xt_mov(ctx, pd, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x66: { /* ABS.F32: clear the sign bit inline */
                    const uint8_t ps = xt_read_n(ctx, sc, in->operand[0], false, XT_A8);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                    ssa_emit_and_i32(ctx, &pool, pd, ps, 0x7fffffff);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x67: { /* SQRT.F32 via helper */
                    XtensaSsaMove tm[1];
                    tm[0] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    ssa_emit_parallel_moves(ctx, sc, tm, 1u);
                    emit_call_helper(ctx, &pool, (void *)&jit_helper_fsqrt_f32_bits);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                    xt_mov(ctx, pd, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: {
                    /* F64 binary ops via soft-float helpers (bit pairs) */
                    XtensaSsaMove tm[4];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], true)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[1], true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    switch (op) {
                        case 0x68: emit_call_helper(ctx, &pool, (void *)&jit_helper_fadd_f64_bits); break;
                        case 0x69: emit_call_helper(ctx, &pool, (void *)&jit_helper_fsub_f64_bits); break;
                        case 0x6A: emit_call_helper(ctx, &pool, (void *)&jit_helper_fmul_f64_bits); break;
                        case 0x6B: emit_call_helper(ctx, &pool, (void *)&jit_helper_fdiv_f64_bits); break;
                        case 0x6C: emit_call_helper(ctx, &pool, (void *)&jit_helper_fmin_f64_bits); break;
                        default: emit_call_helper(ctx, &pool, (void *)&jit_helper_fmax_f64_bits); break;
                    }
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    xt_commit_pair_a10_a11(ctx, sc, in->result);
                    break;
                }
                case 0x6E: { /* ABS.F64: copy lo, clear the hi sign bit inline */
                    const uint8_t ps_lo = xt_read_n(ctx, sc, in->operand[0], false, XT_A8);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    xt_mov(ctx, pd_lo, ps_lo);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t ps_hi = xt_read_n(ctx, sc, in->operand[0], true, XT_A8);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A9);
                    ssa_emit_and_i32(ctx, &pool, pd_hi, ps_hi, 0x7fffffff);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x6F: { /* SQRT.F64 via helper */
                    XtensaSsaMove tm[2];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    emit_call_helper(ctx, &pool, (void *)&jit_helper_fsqrt_f64_bits);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    xt_commit_pair_a10_a11(ctx, sc, in->result);
                    break;
                }
                case 0x78: case 0x7A: { /* STORE.F32/PTR: single word */
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base = ssa_read_lo(ctx, sc, in->operand[1], XT_A9);
                    const uint8_t val = xt_read_n(ctx, sc, in->operand[0], false, XT_A8);
                    if (off >= 0 && off + 4 <= 1020 && (off & 3u) == 0u) {
                        emit_s32i(ctx, val, base, (uint16_t)off);
                    } else {
                        xt_mem_addr(ctx, &pool, base, off);
                        emit_s32i(ctx, val, XT_A13, 0u);
                    }
                    break;
                }
                case 0x79: { /* STORE.F64: two words */
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base = ssa_read_lo(ctx, sc, in->operand[1], XT_A9);
                    const uint8_t v_lo = xt_read_n(ctx, sc, in->operand[0], false, XT_A8);
                    const uint8_t v_hi = xt_read_n(ctx, sc, in->operand[0], true, XT_A13);
                    if (off >= 0 && off + 8 <= 1020 && (off & 3u) == 0u) {
                        emit_s32i(ctx, v_lo, base, (uint16_t)off);
                        emit_s32i(ctx, v_hi, base, (uint16_t)(off + 4u));
                    } else {
                        xt_mem_addr(ctx, &pool, base, off);
                        emit_s32i(ctx, v_lo, XT_A13, 0u);
                        emit_s32i(ctx, v_hi, XT_A13, 4u);
                    }
                    break;
                }
                case 0x80: case 0x81: case 0x82: case 0x83:
                case 0x84: case 0x88: case 0x89: {
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    switch (op) {
                        case 0x80: ssa_emit_mem_load8(ctx, &pool, pd, base, off, true); break;
                        case 0x81: ssa_emit_mem_load8(ctx, &pool, pd, base, off, false); break;
                        case 0x82: ssa_emit_mem_load16(ctx, &pool, pd, base, off, true); break;
                        case 0x83: ssa_emit_mem_load16(ctx, &pool, pd, base, off, false); break;
                        case 0x89: ssa_emit_mem_load8(ctx, &pool, pd, base, off, false); break;
                        default: ssa_emit_mem_load32(ctx, &pool, pd, base, off); break;
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x85: { /* LOAD.I64 */
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const uint8_t base_raw = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A8);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    const uint8_t base = (base_raw == pd_lo || base_raw == pd_hi)
                        ? (xt_mov(ctx, XT_A9, base_raw), XT_A9)
                        : base_raw;
                    if (off >= 0 && off + 4 <= 1020 && (off & 3u) == 0u) {
                        emit_l32i(ctx, pd_lo, base, (uint16_t)off);
                        emit_l32i(ctx, pd_hi, base, (uint16_t)(off + 4u));
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    } else {
                        xt_mem_addr(ctx, &pool, base, off);
                        emit_l32i(ctx, pd_lo, XT_A13, 0u);
                        emit_l32i(ctx, pd_hi, XT_A13, 4u);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0x86: case 0x87: { /* LOAD.F32/F64 */
                    int16_t off;
                    memcpy(&off, opc_bytes + 3, sizeof(off));
                    const bool pair = (op == 0x87u);
                    const bool direct = (off >= 0 && off + 8 <= 1020 && (off & 3u) == 0u);
                    const uint8_t base_raw = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A8);
                    const uint8_t pd_hi = pair ? ssa_dest_hi(sc, in->result, XT_A13) : pd_lo;
                    uint8_t base = base_raw;
                    if (!direct && base == XT_A9) {
                        /* xt_mem_addr consumes A9 for the offset: move the base
                           out first or the address doubles. */
                        xt_mov(ctx, XT_A13, base);
                        base = XT_A13;
                    }
                    if (pair && base == pd_lo && pd_hi != base) {
                        /* lo load would clobber the address register: load hi first */
                        if (direct) {
                            emit_l32i(ctx, pd_hi, base, (uint16_t)(off + 4u));
                            ssa_commit_hi(ctx, sc, in->result, pd_hi);
                            emit_l32i(ctx, pd_lo, base, (uint16_t)off);
                            ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        } else {
                            xt_mem_addr(ctx, &pool, base, off);
                            if (pd_hi == XT_A13) {
                                emit_l32i(ctx, XT_A9, XT_A13, 4u);
                                emit_l32i(ctx, pd_lo, XT_A13, 0u);
                                xt_mov(ctx, pd_hi, XT_A9);
                            } else {
                                emit_l32i(ctx, pd_hi, XT_A13, 4u);
                                emit_l32i(ctx, pd_lo, XT_A13, 0u);
                            }
                            ssa_commit_hi(ctx, sc, in->result, pd_hi);
                            ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        }
                        break;
                    }
                    if (direct) {
                        emit_l32i(ctx, pd_lo, base, (uint16_t)off);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        if (pair) {
                            emit_l32i(ctx, pd_hi, base, (uint16_t)(off + 4u));
                            ssa_commit_hi(ctx, sc, in->result, pd_hi);
                        }
                    } else {
                        xt_mem_addr(ctx, &pool, base, off);
                        emit_l32i(ctx, pd_lo, XT_A13, 0u);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        if (pair) {
                            if (pd_hi == XT_A13) {
                                emit_l32i(ctx, XT_A9, XT_A13, 4u);
                                xt_mov(ctx, pd_hi, XT_A9);
                            } else {
                                emit_l32i(ctx, pd_hi, XT_A13, 4u);
                            }
                            ssa_commit_hi(ctx, sc, in->result, pd_hi);
                        }
                    }
                    break;
                }
                case 0x90: { /* TRUNC.I64.I32 */
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    xt_mov(ctx, pd, p1_lo);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x92: case 0x94: case 0x95: case 0x9C: case 0x9D: {
                    /* SEXT8 */
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    emit_sext8(ctx, pd, p1);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x93: case 0x9F: {
                    /* SEXT16 */
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    emit_sext16(ctx, pd, p1);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x96: case 0x97: case 0x99: {
                    /* ZEXT8 / ZEXT16 */
                    const uint8_t p1 = ssa_read_lo(ctx, sc, in->operand[0], XT_A9);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    if (op == 0x99u) emit_extui(ctx, pd, p1, 0u, 16u);
                    else emit_extui(ctx, pd, p1, 0u, 8u);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0x98: case 0x9E: case 0xA0: case 0xA1: case 0x9B: {
                    /* Widen to I64: (0x98 zext8, 0x9E sext8, 0xA0 sext16,
                       0xA1 sext32, 0x9B zext32) */
                    const uint16_t v0 = in->operand[0];
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                    const uint8_t p1 = xt_read_n(ctx, sc, v0, false, XT_A8);
                    switch (op) {
                        case 0x98: emit_extui(ctx, pd_lo, p1, 0u, 8u); break;
                        case 0x9B: xt_mov(ctx, pd_lo, p1); break;
                        case 0x9E: emit_sext8(ctx, pd_lo, p1); break;
                        case 0xA0: emit_sext16(ctx, pd_lo, p1); break;
                        default: xt_mov(ctx, pd_lo, p1); break;
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    if (op == 0x9Eu || op == 0xA0u || op == 0xA1u) {
                        emit_srai(ctx, pd_hi, pd_lo, 31u);
                    } else {
                        emit_movi_n(ctx, pd_hi, 0);
                    }
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    break;
                }
                case 0x8E: { /* ADDR_OF: sync the source slot, return &v_regs[rs] */
                    const uint8_t rs_byte = an->decoded.operand_reg[0];
                    const uint16_t sv = in->operand[0];
                    if (sv == ESPB_JIT_IR_NO_VALUE) { ok = false; break; }
                    if ((uint32_t)rs_byte * 8u + 4u > 1020u) { ok = false; break; }
                    const uint8_t ps_lo = ssa_read_lo(ctx, sc, sv, XT_A9);
                    emit_s32i(ctx, ps_lo, XT_A15, (uint16_t)(rs_byte * 8u));
                    if (sc->intervals[sv].width == 64u) {
                        const uint8_t ps_hi = ssa_read_hi(ctx, sc, sv, XT_A13);
                        emit_s32i(ctx, ps_hi, XT_A15, (uint16_t)(rs_byte * 8u + 4u));
                    } else {
                        emit_movi_n(ctx, XT_A9, 0);
                        emit_s32i(ctx, XT_A9, XT_A15, (uint16_t)(rs_byte * 8u + 4u));
                    }
                    sc->vregs_resident[sv] = (uint8_t)(rs_byte + 1u);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                        if (rs_byte * 8u <= 120u) {
                            emit_addi(ctx, pd, XT_A15, (int8_t)(rs_byte * 8u));
                        } else {
                            emit_movi(ctx, XT_A13, (int16_t)(rs_byte * 8u));
                            emit_add3(ctx, pd, XT_A15, XT_A13);
                        }
                        ssa_commit_lo(ctx, sc, in->result, pd);
                    }
                    break;
                }
                case 0x8F: { /* ALLOCA via helper */
                    const uint8_t rd_byte = an->decoded.result_reg[0];
                    const uint8_t rs_byte = an->decoded.operand_reg[0];
                    const uint16_t size_val = in->operand[0];
                    if (size_val == ESPB_JIT_IR_NO_VALUE) { ok = false; break; }
                    if (sc->vregs_resident[size_val] == 0u) {
                        xt_publish_to_vregs(ctx, sc, size_val, rs_byte);
                    }
                    uint16_t num_regs_allocated = body->header.num_virtual_regs;
                    if (num_regs_allocated == 0u || num_regs_allocated > 256u) num_regs_allocated = 256u;
                    if ((uint16_t)(max_reg_used + 1u) > num_regs_allocated)
                        num_regs_allocated = (uint16_t)(max_reg_used + 1u);
                    if (num_regs_allocated < 24u) num_regs_allocated = 24u;
                    emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                    xt_mov(ctx, XT_A11, XT_A15);
                    ssa_emit_li32(ctx, &pool, XT_A12, (int32_t)num_regs_allocated);
                    emit_movi_n(ctx, XT_A13, (int16_t)rd_byte);
                    emit_movi_n(ctx, XT_A14, (int16_t)rs_byte);
                    emit_movi_n(ctx, XT_A15, (int16_t)body->code[an->offset + 3u]);
                    emit_call_helper(ctx, &pool, (void *)&espb_jit_alloca_ex);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A13);
                        emit_l32i(ctx, pd_lo, XT_A15, (uint16_t)(rd_byte * 8u));
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        if (sc->intervals[in->result].width == 64u) {
                            const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A9);
                            emit_l32i(ctx, pd_hi, XT_A15, (uint16_t)(rd_byte * 8u + 4u));
                            ssa_commit_hi(ctx, sc, in->result, pd_hi);
                        }
                    }
                    break;
                }
                case 0x09: { /* CALL_IMPORT via helper */
                    uint16_t ci_import_idx;
                    memcpy(&ci_import_idx, opc_bytes + 1, sizeof(ci_import_idx));
                    const bool ci_variadic = (an->offset + 3u < body->code_size &&
                                              body->code[an->offset + 3u] == 0xAAu);
                    const uint8_t ci_args = an->decoded.operand_count;
                    for (uint8_t ai = 0; ai < ci_args; ++ai) {
                        const uint16_t av = in->operand[ai];
                        if (av == ESPB_JIT_IR_NO_VALUE) { ok = false; break; }
                        if (sc->vregs_resident[av] == 0u && sc->physical_lo[av] != ESPB_JIT_SSA_NO_PHYS) {
                            xt_publish_to_vregs(ctx, sc, av, (uint8_t)ai);
                        } else {
                            const uint8_t s_lo = ssa_read_lo(ctx, sc, av, XT_A9);
                            emit_s32i(ctx, s_lo, XT_A15, (uint16_t)(ai * 8u));
                            if (sc->intervals[av].width == 64u) {
                                const uint8_t s_hi = ssa_read_hi(ctx, sc, av, XT_A13);
                                emit_s32i(ctx, s_hi, XT_A15, (uint16_t)(ai * 8u + 4u));
                            } else {
                                emit_movi_n(ctx, XT_A9, 0);
                                emit_s32i(ctx, XT_A9, XT_A15, (uint16_t)(ai * 8u + 4u));
                            }
                        }
                    }
                    if (!ok) break;
                    uint16_t ci_num_regs = body->header.num_virtual_regs;
                    if (ci_num_regs == 0u || ci_num_regs > 256u) ci_num_regs = 256u;
                    if ((uint16_t)(max_reg_used + 1u) > ci_num_regs)
                        ci_num_regs = (uint16_t)(max_reg_used + 1u);
                    if (ci_num_regs < 24u) ci_num_regs = 24u;
                    emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                    ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)ci_import_idx);
                    xt_mov(ctx, XT_A12, XT_A15);
                    ssa_emit_li32(ctx, &pool, XT_A13, (int32_t)ci_num_regs);
                    if (ci_variadic) {
                        /* Pack the 0xAA per-call type bytes into the frame
                           scratch area and pass its address (6-arg ABI). */
                        const uint8_t tail_args = body->code[an->offset + 4u];
                        for (uint8_t w = 0; w < 4u; ++w) {
                            uint32_t packed = 0u;
                            for (uint8_t b = 0; b < 4u; ++b) {
                                const uint8_t ti = (uint8_t)(w * 4u + b);
                                if (ti < tail_args && ti < 16u) {
                                    packed |= (uint32_t)body->code[an->offset + 5u + ti] << (8u * b);
                                }
                            }
                            ssa_emit_li32(ctx, &pool, XT_A9, (int32_t)packed);
                            emit_s32i(ctx, XT_A9, XT_A1, (uint16_t)(types_off + w * 4u));
                        }
                        emit_movi(ctx, XT_A14, (int16_t)((uint16_t)ci_args | 0x80u));
                        xt_mov(ctx, XT_A15, XT_A1);
                        emit_addi_large(ctx, XT_A15, (int32_t)types_off);
                    } else {
                        emit_movi_n(ctx, XT_A14, (int16_t)ci_args);
                        emit_movi_n(ctx, XT_A15, 0);
                    }
                    emit_call_helper(ctx, &pool, (void *)&espb_jit_call_import_xt);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A13);
                        emit_l32i(ctx, pd_lo, XT_A15, 0u);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A9);
                        emit_l32i(ctx, pd_hi, XT_A15, 4u);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0x0A: { /* CALL local_func_idx(u16) */
                    uint16_t callee_local;
                    memcpy(&callee_local, opc_bytes + 1, sizeof(callee_local));
                    const uint8_t call_arg_count = in->operand_count;
                    bool emitted_direct_ssa_call = false;
                    const EspbModule *call_module = instance->module;
                    if (call_module && callee_local < call_module->num_functions) {
                        EspbFunctionBody *callee =
                            &((EspbModule *)call_module)->function_bodies[callee_local];
                        const uint16_t call_sig_idx =
                            call_module->function_signature_indices[callee_local];
                        const EspbFuncSignature *call_sig =
                            &call_module->signatures[call_sig_idx];
                        if (callee->is_jit_compiled && callee->jit_internal_abi &&
                            callee->jit_code_internal &&
                            call_arg_count == callee->jit_num_args &&
                            call_arg_count <= 4u && call_sig->num_returns <= 1u) {
                            bool arg_regs_ok = true;
                            for (uint8_t ai = 0; ai < call_arg_count; ++ai) {
                                if (!xtensa_ssa_direct_arg_reg(callee->jit_vreg_phys_lo[ai]) ||
                                    (callee->jit_vreg_phys_hi[ai] != 0u &&
                                     !xtensa_ssa_direct_arg_reg(callee->jit_vreg_phys_hi[ai]))) {
                                    arg_regs_ok = false;
                                    break;
                                }
                            }
                            if (arg_regs_ok) {
                                XtensaSsaMove call_moves[8];
                                uint16_t call_move_count = 0u;
                                /* Stage each argument into the callee's own
                                   entry physical register, shifted +8 into the
                                   caller's window (callee a_r = caller a_r+8
                                   under call8). */
                                for (uint8_t ai = 0; ai < call_arg_count; ++ai) {
                                    const uint16_t av = in->operand[ai];
                                    call_moves[call_move_count++] = (XtensaSsaMove){
                                        (XtensaSsaLoc){0u, (uint8_t)(callee->jit_vreg_phys_lo[ai] + 8u), 0u},
                                        ssa_val_loc(sc, av, false)};
                                    if (sc->intervals[av].width == 64u &&
                                        callee->jit_vreg_phys_hi[ai] != 0u) {
                                        call_moves[call_move_count++] = (XtensaSsaMove){
                                            (XtensaSsaLoc){0u, (uint8_t)(callee->jit_vreg_phys_hi[ai] + 8u), 0u},
                                            ssa_val_loc(sc, av, true)};
                                    }
                                }
                                ssa_emit_parallel_moves(ctx, sc, call_moves, call_move_count);
                                if (callee->jit_call_zero_mask != 0u)
                                    emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                                emit_movi_n(ctx, XT_A11, 0);
                                emit_call_direct_entry(ctx, &pool, callee->jit_code_internal);
                                if (!internal_abi)
                                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                                if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                    if (sc->intervals[in->result].width == 64u) {
                                        xt_commit_pair_a10_a11(ctx, sc, in->result);
                                    } else {
                                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                                        xt_mov(ctx, pd_lo, XT_A10);
                                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                                    }
                                }
                                emitted_direct_ssa_call = true;
                                ++sc->direct_call_sites;
                            }
                        }
                    }
                    if (emitted_direct_ssa_call) break;

                    for (uint8_t ai = 0; ai < call_arg_count; ++ai) {
                        const uint16_t av = in->operand[ai];
                        if (av == ESPB_JIT_IR_NO_VALUE) { ok = false; break; }
                        if (sc->vregs_resident[av] == 0u && sc->physical_lo[av] != ESPB_JIT_SSA_NO_PHYS) {
                            xt_publish_to_vregs(ctx, sc, av, (uint8_t)ai);
                        } else {
                            const uint8_t s_lo = ssa_read_lo(ctx, sc, av, XT_A9);
                            emit_s32i(ctx, s_lo, XT_A15, (uint16_t)(ai * 8u));
                            if (sc->intervals[av].width == 64u) {
                                const uint8_t s_hi = ssa_read_hi(ctx, sc, av, XT_A13);
                                emit_s32i(ctx, s_hi, XT_A15, (uint16_t)(ai * 8u + 4u));
                            } else {
                                emit_movi_n(ctx, XT_A9, 0);
                                emit_s32i(ctx, XT_A9, XT_A15, (uint16_t)(ai * 8u + 4u));
                            }
                        }
                    }
                    if (!ok) break;
                    emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                    ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)callee_local);
                    xt_mov(ctx, XT_A12, XT_A15);
                    emit_call_helper(ctx, &pool, (void *)&jit_call_espb_function_xtensa);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A13);
                        emit_l32i(ctx, pd_lo, XT_A15, 0u);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A9);
                        emit_l32i(ctx, pd_hi, XT_A15, 4u);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0x0B: case 0x0D: { /* CALL_INDIRECT[_PTR] via helper */
                    uint16_t cib_type_idx;
                    memcpy(&cib_type_idx, opc_bytes + 2, sizeof(cib_type_idx));
                    const uint8_t cib_func_reg = an->decoded.operand_reg[0];
                    const uint8_t cib_args = (uint8_t)(an->decoded.operand_count - 1u);
                    for (uint8_t ai = 0; ai < cib_args; ++ai) {
                        const uint16_t av = in->operand[ai + 1u];
                        if (av == ESPB_JIT_IR_NO_VALUE) { ok = false; break; }
                        /* Publish each argument into the v_regs slot the helper
                         * reads: arg i lives at slot i with slot == func_reg
                         * skipped (same skip as the helper's src_reg walk). */
                        const uint8_t cib_slot = an->decoded.operand_reg[ai + 1u];
                        if (sc->vregs_resident[av] == 0u && sc->physical_lo[av] != ESPB_JIT_SSA_NO_PHYS) {
                            xt_publish_to_vregs(ctx, sc, av, cib_slot);
                        } else {
                            const uint8_t s_lo = ssa_read_lo(ctx, sc, av, XT_A9);
                            emit_s32i(ctx, s_lo, XT_A15, (uint16_t)(cib_slot * 8u));
                            if (sc->intervals[av].width == 64u) {
                                const uint8_t s_hi = ssa_read_hi(ctx, sc, av, XT_A13);
                                emit_s32i(ctx, s_hi, XT_A15, (uint16_t)(cib_slot * 8u + 4u));
                            } else {
                                emit_movi_n(ctx, XT_A9, 0);
                                emit_s32i(ctx, XT_A9, XT_A15, (uint16_t)(cib_slot * 8u + 4u));
                            }
                        }
                    }
                    if (!ok) break;
                    const uint16_t fv = in->operand[0];
                    if (fv == ESPB_JIT_IR_NO_VALUE) { ok = false; break; }
                    uint16_t cib_num_regs = body->header.num_virtual_regs;
                    if (cib_num_regs == 0u || cib_num_regs > 256u) cib_num_regs = 256u;
                    if ((uint16_t)(max_reg_used + 1u) > cib_num_regs)
                        cib_num_regs = (uint16_t)(max_reg_used + 1u);
                    if (cib_num_regs < 24u) cib_num_regs = 24u;
                    /* Read the indirect target before assigning A10: the physical
                     * allocator may keep fv in A10, which carries instance to helper. */
                    if (sc->vregs_resident[fv] == 0u && sc->physical_lo[fv] != ESPB_JIT_SSA_NO_PHYS) {
                        const uint8_t f_lo = ssa_read_lo(ctx, sc, fv, XT_A9);
                        xt_mov(ctx, XT_A11, f_lo);
                    } else {
                        emit_l32i(ctx, XT_A11, XT_A15, (uint16_t)(cib_func_reg * 8u));
                    }
                    emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                    ssa_emit_li32(ctx, &pool, XT_A12, (int32_t)cib_type_idx);
                    xt_mov(ctx, XT_A13, XT_A15);
                    ssa_emit_li32(ctx, &pool, XT_A14, (int32_t)cib_num_regs);
                    emit_movi_n(ctx, XT_A15, (int16_t)cib_func_reg);
                    emit_call_helper(ctx, &pool, (op == 0x0Bu)
                        ? (void *)&espb_jit_call_indirect : (void *)&espb_jit_call_indirect_ptr);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    if (in->result != ESPB_JIT_IR_NO_VALUE) {
                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A13);
                        emit_l32i(ctx, pd_lo, XT_A15, 0u);
                        ssa_commit_lo(ctx, sc, in->result, pd_lo);
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A9);
                        emit_l32i(ctx, pd_hi, XT_A15, 4u);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4:
                case 0xC5: case 0xC6: case 0xC7: case 0xC8: case 0xC9: {
                    if (xt_try_fold_cmp32(ctx, sc, &ir, &ctab, in, op, idx, last, value_count))
                        break;
                    xtensa_emit_cmp(ctx, sc, &pool, in, op, value_count, &ok);
                    break;
                }
                case 0xCA: case 0xCB: { /* CMP.I64 EQ / NE */
                    const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                    const uint8_t p1_lo = ssa_read_lo(ctx, sc, v0, XT_A9);
                    const uint8_t p2_lo = (v0 == v1) ? p1_lo : ssa_read_lo(ctx, sc, v1, XT_A13);
                    emit_xor3(ctx, XT_A8, p1_lo, p2_lo);
                    const uint8_t p1_hi = ssa_read_hi(ctx, sc, v0, XT_A9);
                    const uint8_t p2_hi = (v0 == v1) ? p1_hi : ssa_read_hi(ctx, sc, v1, XT_A13);
                    emit_xor3(ctx, XT_A13, p1_hi, p2_hi);
                    emit_or3(ctx, XT_A8, XT_A8, XT_A13);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    if (op == 0xCAu) {
                        emit_movi_n(ctx, pd, 1);
                        const uint32_t pos = emit_bz_s(ctx, XT_BZ_BEQZ_SEL, XT_A8);
                        emit_movi_n(ctx, pd, 0);
                        if (!patch_bcc_signed_at(ctx, pos, (int32_t)ctx->offset)) { ok = false; break; }
                    } else {
                        emit_movi_n(ctx, pd, 1);
                        const uint32_t pos = emit_bz_s(ctx, XT_BZ_BNEZ_SEL, XT_A8);
                        emit_movi_n(ctx, pd, 0);
                        if (!patch_bcc_signed_at(ctx, pos, (int32_t)ctx->offset)) { ok = false; break; }
                    }
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xA4: case 0xA5: case 0xA6: case 0xAA: case 0xAC: case 0xAE:
                case 0xB2: { /* float/int conversions via soft-float helpers */
                    const bool cvt_src64 = (op == 0xA4u || op == 0xACu);
                    XtensaSsaMove tm[2];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    if (cvt_src64)
                        tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    switch (op) {
                        case 0xA4: emit_call_helper(ctx, &pool, (void *)&jit_helper_fpround_f64_to_f32_bits); break;
                        case 0xA5: emit_call_helper(ctx, &pool, (void *)&jit_helper_fpromote_f32_to_f64_bits); break;
                        case 0xA6: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_f32_u32_bits); break;
                        case 0xAA: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_f32_i32_bits); break;
                        case 0xAC: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_f64_i32_bits); break;
                        case 0xAE: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_u32_f32_bits); break;
                        default: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_i32_f32_bits); break;
                    }
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    xt_mov(ctx, pd_lo, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    if (op == 0xA5u) {
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A8);
                        xt_mov(ctx, pd_hi, XT_A11);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0xA7: case 0xA8: case 0xA9: case 0xAB: case 0xAD: case 0xAF:
                case 0xB0: case 0xB1: case 0xB3: case 0xB4: case 0xB5: {
                    /* remaining float/int conversions via soft-float helpers */
                    const bool cvt_src64 =
                        (op == 0xA8u || op == 0xA9u || op == 0xADu ||
                         op == 0xB0u || op == 0xB1u || op == 0xB4u || op == 0xB5u);
                    const bool cvt_dst64 =
                        (op == 0xA7u || op == 0xA9u || op == 0xABu ||
                         op == 0xADu || op == 0xAFu || op == 0xB1u || op == 0xB3u ||
                         op == 0xB5u);
                    XtensaSsaMove tm[2];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    if (cvt_src64)
                        tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    switch (op) {
                        case 0xA7: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_f32_u64_bits); break;
                        case 0xA8: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_f64_u32); break;
                        case 0xA9: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_f64_u64); break;
                        case 0xAB: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_f32_i64_bits); break;
                        case 0xAD: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_f64_i64); break;
                        case 0xAF: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_u32_f64_bits); break;
                        case 0xB0: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_u64_f32_bits); break;
                        case 0xB1: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_i64_f64_bits); break;
                        case 0xB3: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_i32_f64_bits); break;
                        case 0xB4: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_i64_f32_bits); break;
                        default: emit_call_helper(ctx, &pool, (void *)&jit_helper_cvt_i64_f64_bits); break;
                    }
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                    xt_mov(ctx, pd_lo, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    if (cvt_dst64) {
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A8);
                        xt_mov(ctx, pd_hi, XT_A11);
                        ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    }
                    break;
                }
                case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5:
                case 0xE6: case 0xE7: case 0xE8: case 0xE9: case 0xEA: case 0xEB: {
                    /* F32/F64 comparisons via helpers, result 0/1 */
                    const bool cmp64 = (op >= 0xE6u);
                    XtensaSsaMove tm[4];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    if (!cmp64) {
                        tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    } else {
                        tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], true)};
                        tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                        tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[1], true)};
                    }
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    switch (op) {
                        case 0xE0: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_eq_f32); break;
                        case 0xE1: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_ne_f32); break;
                        case 0xE2: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_lt_f32); break;
                        case 0xE3: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_gt_f32); break;
                        case 0xE4: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_le_f32); break;
                        case 0xE5: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_ge_f32); break;
                        case 0xE6: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_eq_f64); break;
                        case 0xE7: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_ne_f64); break;
                        case 0xE8: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_lt_f64); break;
                        case 0xE9: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_gt_f64); break;
                        case 0xEA: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_le_f64); break;
                        default: emit_call_helper(ctx, &pool, (void *)&jit_helper_cmp_ge_f64); break;
                    }
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    xt_mov(ctx, pd, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xFC: { /* PREFIX: extended ops via helpers */
                    const uint8_t fc_sub = body->code[an->offset + 1u];
                    switch (fc_sub) {
                        case 0x00: { /* MEMORY.INIT data_seg, Rd, Rs, Rn */
                            uint32_t fc_dseg;
                            memcpy(&fc_dseg, opc_bytes + 2, sizeof(fc_dseg));
                            XtensaSsaMove tm[3];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A14, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)fc_dseg);
                            emit_call_helper(ctx, &pool, (void *)&jit_helper_memory_init);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        case 0x01: { /* DATA.DROP data_seg(u32) */
                            uint32_t fc_dseg;
                            memcpy(&fc_dseg, opc_bytes + 2, sizeof(fc_dseg));
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)fc_dseg);
                            emit_call_helper(ctx, &pool, (void *)&jit_helper_data_drop);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        case 0x05: /* ELEM.DROP: no-op, matches interpreter */
                            break;
                        case 0x02: { /* MEMORY.COPY -> memcpy(dst, src, n) */
                            XtensaSsaMove tm[3];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_call_helper(ctx, &pool, (void *)&memcpy);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        case 0x03: { /* MEMORY.FILL -> memset(dst, val, n) */
                            XtensaSsaMove tm[3];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_call_helper(ctx, &pool, (void *)&memset);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        case 0x04: { /* TABLE.INIT table_idx, elem_seg, Rd, Rs, Rn */
                            uint32_t fc_eseg;
                            memcpy(&fc_eseg, opc_bytes + 3, sizeof(fc_eseg));
                            XtensaSsaMove tm[3];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A14, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A15, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)body->code[an->offset + 2u]);
                            ssa_emit_li32(ctx, &pool, XT_A12, (int32_t)fc_eseg);
                            emit_call_helper(ctx, &pool, (void *)&jit_helper_table_init);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        case 0x06: { /* HEAP_REALLOC Rd, Rptr, Rsize */
                            XtensaSsaMove tm[2];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            emit_call_helper(ctx, &pool, (void *)&espb_heap_realloc);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                                xt_mov(ctx, pd, XT_A10);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x07: { /* HEAP_FREE Rp */
                            XtensaSsaMove tm[1];
                            tm[0] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, 1u);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            emit_call_helper(ctx, &pool, (void *)&espb_heap_free);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        case 0x08: { /* TABLE.SIZE Rd, table_idx */
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            emit_call_helper(ctx, &pool, (void *)&jit_helper_table_size);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                                xt_mov(ctx, pd, XT_A10);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x09: { /* HEAP_CALLOC Rd, Rcount, Rsize */
                            XtensaSsaMove tm[2];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            emit_call_helper(ctx, &pool, (void *)&espb_jit_heap_calloc);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                                xt_mov(ctx, pd, XT_A10);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x0B: { /* HEAP_MALLOC Rd, Rs */
                            XtensaSsaMove tm[1];
                            tm[0] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, 1u);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            emit_call_helper(ctx, &pool, (void *)&espb_heap_malloc);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                                xt_mov(ctx, pd, XT_A10);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x16: { /* TABLE.COPY tD, tS, Rd, Rs, Rn */
                            XtensaSsaMove tm[3];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A14, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A15, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)body->code[an->offset + 2u]);
                            ssa_emit_li32(ctx, &pool, XT_A12, (int32_t)body->code[an->offset + 3u]);
                            emit_call_helper(ctx, &pool, (void *)&jit_helper_table_copy);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        case 0x17: { /* TABLE.FILL t, Rd, Rval, Rn */
                            XtensaSsaMove tm[3];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A14, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)body->code[an->offset + 2u]);
                            emit_call_helper(ctx, &pool, (void *)&jit_helper_table_fill);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        case 0x18: { /* TABLE.GET Rd, t, Rs */
                            XtensaSsaMove tm[1];
                            tm[0] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, 1u);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)body->code[an->offset + 3u]);
                            emit_call_helper(ctx, &pool, (void *)&jit_helper_table_get);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            if (in->result != ESPB_JIT_IR_NO_VALUE) {
                                const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                                xt_mov(ctx, pd, XT_A10);
                                ssa_commit_lo(ctx, sc, in->result, pd);
                            }
                            break;
                        }
                        case 0x19: { /* TABLE.SET t, Rd, Rval */
                            XtensaSsaMove tm[2];
                            uint16_t tn = 0u;
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                            tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                            ssa_emit_parallel_moves(ctx, sc, tm, tn);
                            emit_l32i(ctx, XT_A10, XT_A1, inst_off);
                            ssa_emit_li32(ctx, &pool, XT_A11, (int32_t)body->code[an->offset + 2u]);
                            emit_call_helper(ctx, &pool, (void *)&jit_helper_table_set);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            break;
                        }
                        default:
                            ok = false;
                            break;
                    }
                    break;
                }
                case 0xCC: case 0xCD: case 0xCE: case 0xCF:
                case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
                    /* CMP.I64 ordered via helper with a predicate code. */
                    uint32_t pred;
                    switch (op) {
                        case 0xCC: pred = 0u; break; /* lts */
                        case 0xCD: pred = 1u; break; /* gts */
                        case 0xCE: pred = 2u; break; /* les */
                        case 0xCF: pred = 3u; break; /* ges */
                        case 0xD0: pred = 4u; break; /* ltu */
                        case 0xD1: pred = 5u; break; /* gtu */
                        case 0xD2: pred = 6u; break; /* leu */
                        default:   pred = 7u; break; /* geu */
                    }
                    XtensaSsaMove tm[5];
                    uint16_t tn = 0u;
                    const uint16_t v0 = in->operand[0], v1 = in->operand[1];
                    const bool w0 = (sc->intervals[v0].width == 64u);
                    const bool w1 = (sc->intervals[v1].width == 64u);
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, v0, false)};
                    if (w0) tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, v0, true)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, v1, false)};
                    if (w1) tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, v1, true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    if (!w0) emit_movi_n(ctx, XT_A11, 0);
                    if (!w1) emit_movi_n(ctx, XT_A13, 0);
                    emit_movi_n(ctx, XT_A14, (int8_t)pred);
                    emit_call_helper(ctx, &pool, (void *)&jit_xtensa_cmp_i64_ordered);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    xt_mov(ctx, pd, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xBE: case 0xD4: case 0xD6: case 0xBF: case 0xD5: {
                    /* Branchless SELECT via MOVNEZ (sel=9): dst = cond ? t : f. */
                    const bool sel64 = (op == 0xBFu || op == 0xD5u);
                    int32_t cc = 0;
                    if (!sel64 && xt_cget(sc, &ctab, in->operand[0], &cc)) {
                        const uint16_t chosen = cc ? in->operand[1] : in->operand[2];
                        const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                        const uint8_t ps = ssa_read_lo(ctx, sc, chosen, pd);
                        xt_mov(ctx, pd, ps);
                        ssa_commit_lo(ctx, sc, in->result, pd);
                        break;
                    }
                    const uint8_t pc = xt_read_n(ctx, sc, in->operand[0], false, XT_A8);
                    if (sel64) {
                        const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A9);
                        const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A13);
                        uint8_t t4 = xt_pick_i64_temp(sc, &ir, idx, b, blk->first_insn, pd_lo, pd_hi);
                        if (t4 == 0u) { if (sc->use_a15) { ok = false; break; } t4 = XT_A15; }
                        const uint8_t ptl = xt_read_n(ctx, sc, in->operand[1], false, XT_A9);
                        const uint8_t pfl = xt_read_n(ctx, sc, in->operand[2], false, XT_A13);
                        xt_mov(ctx, XT_A13, pfl);
                        emit_movz(ctx, XT_A13, ptl, pc, 9u);
                        const uint8_t pth = xt_read_n(ctx, sc, in->operand[1], true, XT_A9);
                        const uint8_t pfh = xt_read_n(ctx, sc, in->operand[2], true, t4);
                        xt_mov(ctx, t4, pfh);
                        emit_movz(ctx, t4, pth, pc, 9u);
                        if (t4 == XT_A15 && sc->vregs_resident[in->result] != 0u) {
                            ssa_commit_lo(ctx, sc, in->result, XT_A13);
                            xt_mov(ctx, XT_A9, XT_A15);
                            ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                            ssa_commit_hi(ctx, sc, in->result, XT_A9);
                        } else {
                            ssa_commit_lo(ctx, sc, in->result, XT_A13);
                            ssa_commit_hi(ctx, sc, in->result, t4);
                            if (t4 == XT_A15) ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                        }
                    } else {
                        const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A9);
                        const uint8_t pf = ssa_read_lo(ctx, sc, in->operand[2], XT_A9);
                        const uint8_t pt = ssa_read_lo(ctx, sc, in->operand[1], XT_A13);
                        const bool direct = (sc->vregs_resident[in->result] == 0u &&
                                             sc->physical_lo[in->result] != ESPB_JIT_SSA_NO_PHYS);
                        if (direct && pd != pc && pd != pt) {
                            xt_mov(ctx, pd, pf);
                            emit_movz(ctx, pd, pt, pc, 9u);
                        } else {
                            const uint8_t pf_n = (pf == XT_A9) ? pf : (xt_mov(ctx, XT_A9, pf), XT_A9);
                            const uint8_t pt_n = (pt == XT_A9) ? (xt_mov(ctx, XT_A13, pt), XT_A13) : pt;
                            emit_movz(ctx, pf_n, pt_n, pc, 9u);
                            ssa_commit_lo(ctx, sc, in->result, pf_n);
                        }
                    }
                    break;
                }
                case 0xEE: { /* ATOMIC.FENCE */
                    emit_memw(ctx);
                    break;
                }
                case 0xD7: case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: {
                    /* ATOMIC.RMW.*.I32: helper(ptr, val) -> old in a10 */
                    XtensaSsaMove tm[2];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    switch (op) {
                        case 0xD7: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_add_4); break;
                        case 0xD8: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_sub_4); break;
                        case 0xD9: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_and_4); break;
                        case 0xDA: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_or_4); break;
                        case 0xDB: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_xor_4); break;
                        default: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_exchange_4); break;
                    }
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    xt_mov(ctx, pd, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xDE: { /* ATOMIC.LOAD.I32: helper(ptr) -> value in a10 */
                    const uint8_t pa = xt_read_n(ctx, sc, in->operand[0], false, XT_A9);
                    xt_mov(ctx, XT_A10, pa);
                    emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_load_4);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    xt_mov(ctx, pd, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    break;
                }
                case 0xDF: { /* ATOMIC.STORE.I32: helper(ptr, val) */
                    XtensaSsaMove tm[2];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_store_4);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    break;
                }
                case 0xEC: { /* ATOMIC.LOAD.I64: helper(ptr) -> value in a10:a11 */
                    const uint8_t pa = xt_read_n(ctx, sc, in->operand[0], false, XT_A9);
                    xt_mov(ctx, XT_A10, pa);
                    emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_load_8);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    xt_commit_pair_a10_a11(ctx, sc, in->result);
                    break;
                }
                case 0xED: { /* ATOMIC.STORE.I64: helper(ptr, val_lo, val_hi) */
                    XtensaSsaMove tm[3];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[1], true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_store_8);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    break;
                }
                case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: {
                    /* ATOMIC.RMW.*.I64: helper(ptr, val_lo, val_hi) -> old in a10:a11
                       (64-bit arg sits at a4:a5 under the windowed ABI) */
                    XtensaSsaMove tm[3];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[1], true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    switch (op) {
                        case 0xF0: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_add_8); break;
                        case 0xF1: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_sub_8); break;
                        case 0xF2: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_and_8); break;
                        case 0xF3: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_or_8); break;
                        case 0xF4: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_fetch_xor_8); break;
                        default: emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_exchange_8); break;
                    }
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    xt_commit_pair_a10_a11(ctx, sc, in->result);
                    break;
                }
                case 0xDD: { /* ATOMIC.RMW.CMPXCHG.I32: helper(ptr, exp, des) -> old in a10 */
                    XtensaSsaMove tm[3];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A11, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_cmpxchg_4_val);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd = ssa_dest_lo(sc, in->result, XT_A13);
                    xt_mov(ctx, pd, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd);
                    /* expected := (old == expected) */
                    const uint8_t pe = xt_read_n(ctx, sc, in->operand[1], false, XT_A13);
                    emit_xor3(ctx, XT_A9, XT_A10, pe);
                    const uint8_t px = ssa_dest_lo(sc, in->operand[1], XT_A13);
                    emit_movi_n(ctx, px, 1);
                    const uint32_t br = emit_bz_s(ctx, 1u, XT_A9);
                    emit_movi_n(ctx, px, 0);
                    patch_bcc_signed_at(ctx, br, (int32_t)ctx->offset);
                    ssa_commit_lo(ctx, sc, in->operand[1], px);
                    break;
                }
                case 0xF6: { /* ATOMIC.RMW.CMPXCHG.I64: helper(ptr, e_lo, e_hi, d_lo, d_hi)
                                (64-bit args at a4:a5 and a6:a7 under the windowed ABI) */
                    XtensaSsaMove tm[5];
                    uint16_t tn = 0u;
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A10, 0u}, ssa_val_loc(sc, in->operand[0], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A12, 0u}, ssa_val_loc(sc, in->operand[1], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A13, 0u}, ssa_val_loc(sc, in->operand[1], true)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A14, 0u}, ssa_val_loc(sc, in->operand[2], false)};
                    tm[tn++] = (XtensaSsaMove){(XtensaSsaLoc){0u, XT_A15, 0u}, ssa_val_loc(sc, in->operand[2], true)};
                    ssa_emit_parallel_moves(ctx, sc, tm, tn);
                    emit_call_helper(ctx, &pool, (void *)&jit_xtensa_atomic_cmpxchg_8_val);
                    ssa_reload_vregs_base(ctx, (int16_t)vregs_off);
                    const uint8_t pd_lo = ssa_dest_lo(sc, in->result, XT_A13);
                    xt_mov(ctx, pd_lo, XT_A10);
                    ssa_commit_lo(ctx, sc, in->result, pd_lo);
                    const uint8_t pd_hi = ssa_dest_hi(sc, in->result, XT_A9);
                    xt_mov(ctx, pd_hi, XT_A11);
                    ssa_commit_hi(ctx, sc, in->result, pd_hi);
                    /* expected := (old == expected), both halves */
                    const uint8_t pe_lo = xt_read_n(ctx, sc, in->operand[1], false, XT_A13);
                    emit_xor3(ctx, XT_A9, XT_A10, pe_lo);
                    const uint8_t pe_hi = xt_read_n(ctx, sc, in->operand[1], true, XT_A13);
                    emit_xor3(ctx, XT_A13, XT_A11, pe_hi);
                    emit_or3(ctx, XT_A9, XT_A9, XT_A13);
                    const uint8_t px = ssa_dest_lo(sc, in->operand[1], XT_A13);
                    const uint8_t px_hi = ssa_dest_hi(sc, in->operand[1], XT_A8);
                    emit_movi_n(ctx, px, 1);
                    const uint32_t br = emit_bz_s(ctx, 1u, XT_A9);
                    emit_movi_n(ctx, px, 0);
                    patch_bcc_signed_at(ctx, br, (int32_t)ctx->offset);
                    ssa_commit_lo(ctx, sc, in->operand[1], px);
                    emit_movi_n(ctx, px_hi, 0);
                    ssa_commit_hi(ctx, sc, in->operand[1], px_hi);
                    break;
                }
                default:
                    printf("[XT-OP-REJECT] func=%u op=0x%02x off=%u\n",
                           (unsigned)func_idx, (unsigned)op, (unsigned)an->offset);
                    ok = false;
                    break;
            }
            bypass_val = next_bypass;
            if (!ok) {
                printf("[XT-INSN-REJECT] func=%u op=0x%02x off=%u\n",
                       (unsigned)func_idx, (unsigned)op, (unsigned)an->offset);
            }

            /* Non-branch block end: resolve edge moves and fallthrough/jump. */
            if (ok && idx == last && an->decoded.branch_kind == 0u) {
                const uint16_t fall_blk = (last + 1u < insn_count && sc->insn_to_block[last + 1u] != ESPB_JIT_IR_NO_BLOCK)
                    ? sc->insn_to_block[last + 1u] : UINT16_MAX;
                if (fall_blk == UINT16_MAX) {
                    emit_movi_n(ctx, XT_A2, 0);
                    emit_movi_n(ctx, XT_A3, 0);
                    if (emit_index + 1u != block_count) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, UINT16_MAX, 0u)) ok = false;
                    }
                } else {
                    const uint16_t fall_moves = ssa_collect_edge_moves(sc, &ir, b, fall_blk, moves);
                    ssa_emit_parallel_moves(ctx, sc, moves, fall_moves);
                    if (fall_blk != next_emitted_block) {
                        const uint32_t j_off = (uint32_t)ctx->offset;
                        emit_j_placeholder(ctx);
                        if (!ssa_add_patch(sc, j_off, fall_blk, 0u)) ok = false;
                    }
                }
            }
        }
    }

    if (!ok || ctx->error || ctx->offset + 64u > ctx->capacity) {
        printf("[XT-GEN-REJECT] func=%u ok=%d err=%d off=%u cap=%u\n",
               (unsigned)func_idx, (int)ok, (int)ctx->error,
               (unsigned)ctx->offset, (unsigned)ctx->capacity);
        xtensa_ssa_scratch_free(sc);
        XTENSA_SSA_REJECT();
    }

    /* 5. Shared epilogue + branch patching. */
    const uint32_t epilogue_off = (uint32_t)ctx->offset;
    emit_l32i(ctx, XT_A15, XT_A1, vregs_off);
    const uint32_t skip_wb_off = (uint32_t)ctx->offset;
    emit_bz_s(ctx, XT_BZ_BEQZ_SEL, XT_A15);
    emit_s32i(ctx, XT_A2, XT_A15, 0u);
    emit_s32i(ctx, XT_A3, XT_A15, 4u);
    if (!patch_bcc_signed_at(ctx, skip_wb_off, (int32_t)ctx->offset)) {
        xtensa_ssa_scratch_free(sc);
        XTENSA_SSA_REJECT();
    }
    emit_retw(ctx);

    for (uint16_t p = 0; p < sc->patch_count; ++p) {
        const uint32_t target = (sc->patches[p].target_block == UINT16_MAX)
            ? epilogue_off : sc->block_native_off[sc->patches[p].target_block];
        if (sc->patches[p].is_cond) {
            if (!patch_bcc_signed_at(ctx, sc->patches[p].patch_off, (int32_t)target)) {
                xtensa_ssa_scratch_free(sc);
                XTENSA_SSA_REJECT();
            }
        } else {
            const int32_t delta = (int32_t)target - (int32_t)(sc->patches[p].patch_off + 3u);
            if (delta < -131071 || delta > 131071) {
                xtensa_ssa_scratch_free(sc);
                XTENSA_SSA_REJECT();
            }
            patch_j_at(ctx, sc->patches[p].patch_off, delta);
        }
    }

    flush_literal_pool(ctx, &pool);
    if (ctx->error) {
        xtensa_ssa_scratch_free(sc);
        XTENSA_SSA_REJECT();
    }

    const bool all_i32 = (agg_i64_mask == 0u);
    const bool fn_has_call = (sc->has_call != 0u);
    for (uint8_t v = 0; v < 16u; ++v) {
        if (internal_abi && v < num_args) {
            jit_body->jit_vreg_phys_lo[v] = in_arg_lo[v];
            jit_body->jit_vreg_phys_hi[v] = in_arg_hi[v];
        } else if (v < num_args && entry_vals[v] != ESPB_JIT_IR_NO_VALUE &&
                   sc->physical_lo[entry_vals[v]] != ESPB_JIT_SSA_NO_PHYS) {
            jit_body->jit_vreg_phys_lo[v] = sc->physical_lo[entry_vals[v]];
            jit_body->jit_vreg_phys_hi[v] = (sc->intervals[entry_vals[v]].width == 64u)
                ? sc->physical_hi[entry_vals[v]] : 0u;
        } else {
            jit_body->jit_vreg_phys_lo[v] = 0u;
            jit_body->jit_vreg_phys_hi[v] = 0u;
        }
    }
    jit_body->jit_code_internal = (internal_abi)
        ? (internal_entry_off != UINT32_MAX ? (void *)(exec_buffer + internal_entry_off)
                                         : (void *)exec_buffer)
        : NULL;
    jit_body->jit_internal_abi = internal_abi ? 1u : 0u;
    jit_body->jit_num_args = num_args;
    jit_body->jit_max_reg_used = max_reg_used;
    jit_body->jit_internal_i32_abi = all_i32 ? 1u : 0u;
    jit_body->jit_compact_call_frame = true;
    jit_body->jit_call_zero_mask = fn_has_call ? 0xFFu : 0u;
    jit_body->jit_i32_high_clear_mask = 0u;
    jit_body->jit_ssa_frame_regs = (uint16_t)(max_reg_used + 1u);

    xtensa_sync_code(exec_buffer, ctx->offset);
#if ESPB_JIT_SSA_HEXDEBUG
    {
        printf("[XT-HEX] func=%u addr=%p bytes=%u\n", (unsigned)func_idx,
               (void *)exec_buffer, (unsigned)ctx->offset);
        for (uint32_t o = 0; o < ctx->offset; o += 32u) {
            printf("[XT-HEX] %04x:", o);
            const uint32_t n = (ctx->offset - o < 32u) ? (ctx->offset - o) : 32u;
            for (uint32_t k = 0; k < n; ++k) printf(" %02x", load_u8_exec(exec_buffer, o + k));
            printf("\n");
        }
    }
#endif
    printf("[XTENSA-SSA-USE] func=%u path=ssa_native phis=%u spills=%u call=%u direct=%u bytes=%u\n",
           (unsigned)func_idx, (unsigned)ir.phi_count, (unsigned)spill_count,
           (unsigned)sc->has_call, (unsigned)sc->direct_call_sites, (unsigned)ctx->offset);
    xtensa_ssa_scratch_free(sc);
    return true;
}
#undef XTENSA_SSA_REJECT

EspbResult espb_jit_compile_function_xtensa(EspbInstance* instance, uint32_t func_idx, const EspbFunctionBody *body, void **out_code, size_t *out_size) {
    if (!instance || !body || !out_code || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }

    if (body->is_jit_compiled) {
        *out_code = body->jit_code;
        *out_size = body->jit_code_size;
        return ESPB_OK;
    }

    if (body->jit_compile_failed) {
        *out_code = NULL;
        *out_size = 0;
        return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
    }

    ((EspbFunctionBody*)body)->jit_compact_call_frame = false;
    ((EspbFunctionBody*)body)->jit_call_zero_mask = 0xFF;
    ((EspbFunctionBody*)body)->jit_i32_high_clear_mask = 0xFF;
    /* Observed Xtensa SSA expansion stays below 6.1x bytecode size. Keep
       headroom, but avoid retaining oversized executable buffers per function. */
    size_t jit_buffer_size = body->code_size * 8u;
    if (jit_buffer_size < 768) jit_buffer_size = 768;
    const size_t MAX_JIT_BUFFER = 16 * 1024;
    if (jit_buffer_size > MAX_JIT_BUFFER) jit_buffer_size = MAX_JIT_BUFFER;
    if (jit_buffer_size == 0) {
        *out_code = NULL;
        *out_size = 0;
        return ESPB_OK;
    }

    uint8_t* exec_buffer = (uint8_t*)espb_exec_alloc(jit_buffer_size);
    if (!exec_buffer) {
        printf("JIT ERROR: Failed to allocate %zu bytes of executable memory\n", jit_buffer_size);
        return ESPB_ERR_MEMORY_ALLOC;
    }

    /* espb_exec_alloc() already requests MALLOC_CAP_EXEC. Do not re-check
     * the returned address with esp_ptr_in_iram(): that helper can reject
     * executable heap regions on remapped/QEMU targets. */

    if (((uintptr_t)exec_buffer & 0x3) != 0) {
        printf("JIT WARNING: exec_buffer not 4-byte aligned: %p\n", exec_buffer);
    }

    XtensaJitContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    uint8_t sig_num_args = 0;
    uint8_t sig_num_returns = 0;
    if (instance && instance->module && instance->module->function_signature_indices &&
        func_idx >= instance->module->num_imported_funcs) {
        const uint32_t local_func_idx = func_idx - instance->module->num_imported_funcs;
        if (local_func_idx < instance->module->num_functions) {
            const uint16_t sig_idx = instance->module->function_signature_indices[local_func_idx];
            if (sig_idx < instance->module->num_signatures) {
                sig_num_args = instance->module->signatures[sig_idx].num_params;
                sig_num_returns = instance->module->signatures[sig_idx].num_returns;
            }
        }
    }
    if (jit_xtensa_try_compile_ssa_native(instance, func_idx, body, &ctx, exec_buffer,
                                          jit_buffer_size, sig_num_args, sig_num_returns)) {
        if (ctx.offset >= 4) {
            uint32_t first_instr;
            first_instr = *(const volatile uint32_t*)(const void*)exec_buffer;
            if (first_instr == 0 || first_instr == 0xFFFFFFFF) {
                heap_caps_free(exec_buffer);
                *out_code = NULL;
                *out_size = 0;
                return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
            }
        }
        /* Release unused executable capacity before the next HOT function.
           This keeps the heap contiguous for the large SSA scratch allocation. */
        if (ctx.offset >= 4u && ctx.offset < jit_buffer_size) {
            /* jit_code_internal is an interior pointer into exec_buffer.
             * Preserve its offset before shrinking and rebase it if realloc
             * moves the block; avoid espb_exec_realloc()'s alloc+memcpy+free
             * fallback because Xtensa emits PC-relative CALL8 instructions. */
            EspbFunctionBody *mutable_body = (EspbFunctionBody *)body;
            const uintptr_t old_base = (uintptr_t)exec_buffer;
            const uintptr_t internal_addr = (uintptr_t)mutable_body->jit_code_internal;
            uintptr_t internal_offset = UINTPTR_MAX;
            if (mutable_body->jit_code_internal &&
                internal_addr >= old_base &&
                internal_addr < old_base + ctx.offset) {
                internal_offset = internal_addr - old_base;
            }
            void *compact = heap_caps_realloc(exec_buffer, ctx.offset, MALLOC_CAP_EXEC);
            if (compact) {
                const bool moved = ((uint8_t *)compact != exec_buffer);
                exec_buffer = (uint8_t *)compact;
                if (internal_offset != UINTPTR_MAX) {
                    mutable_body->jit_code_internal = exec_buffer + internal_offset;
                }
                if (moved) {
                    printf("[XTENSA-JIT-BUFFER] func=%u WARNING: shrink realloc moved %p -> %p\n",
                           (unsigned)func_idx, (void *)old_base, (void *)exec_buffer);
                }
                xtensa_sync_code(exec_buffer, ctx.offset);
                printf("[XTENSA-JIT-BUFFER] func=%u capacity=%u final=%u\n",
                       (unsigned)func_idx, (unsigned)jit_buffer_size, (unsigned)ctx.offset);
            } else {
                printf("[XTENSA-JIT-BUFFER] func=%u compact_failed capacity=%u final=%u\n",
                       (unsigned)func_idx, (unsigned)jit_buffer_size, (unsigned)ctx.offset);
            }
        }
        *out_code = exec_buffer;
        *out_size = ctx.offset;
        return ESPB_OK;
    }
    ((EspbFunctionBody*)body)->jit_compile_failed = true;
    printf("[XTENSA-SSA] func=%u rejected by SSA pipeline, using interpreter\n", (unsigned)func_idx);
    heap_caps_free(exec_buffer);
    *out_code = NULL;
    *out_size = 0;
    return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
}

#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
EspbResult espb_jit_compile_into_buf(EspbInstance *instance,
                                     uint32_t func_idx,
                                     const EspbFunctionBody *body,
                                     uint8_t *buf,
                                     size_t cap,
                                     size_t *out_size) {
    if (!instance || !body || !buf || cap < 64u || !out_size) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    *out_size = 0u;
    XtensaJitContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    uint8_t sig_num_args = 0u;
    uint8_t sig_num_returns = 0u;
    if (instance->module && instance->module->function_signature_indices &&
        func_idx >= instance->module->num_imported_funcs) {
        const uint32_t local_func_idx = func_idx - instance->module->num_imported_funcs;
        if (local_func_idx < instance->module->num_functions) {
            const uint16_t sig_idx = instance->module->function_signature_indices[local_func_idx];
            if (sig_idx < instance->module->num_signatures) {
                sig_num_args = instance->module->signatures[sig_idx].num_params;
                sig_num_returns = instance->module->signatures[sig_idx].num_returns;
            }
        }
    }
    if (!jit_xtensa_try_compile_ssa_native(instance, func_idx, body, &ctx, buf, cap,
                                           sig_num_args, sig_num_returns) ||
        ctx.error || ctx.offset == 0u || ctx.offset > cap) {
        return ESPB_ERR_JIT_UNSUPPORTED_OPCODE;
    }
    *out_size = ctx.offset;
    return ESPB_OK;
}
#endif /* ESPB_ENABLE_AOT_GOT */
