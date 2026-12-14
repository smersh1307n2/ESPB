# Xtensa JIT debug state — 2026-12-14 (post 92b67c2)

## CI state (run 49215062664, validate-qemu / QEMU / esp32)
- PASS: integer32, float, control_flow, select_convert, memory, calls_callbacks,
  atomics, freertos_task, fibonacci, esp32c3.
- FAIL: integer64 (`[ESPB_I64_CHECKS] arith=0`, result xor-delta 0x80),
  freertos_timer (timer callback reads timer_id=0).

## Confirmed this session
1. Commit 92b67c2 root-fixed stale CALL/CALL_IMPORT args: resident (non-spilled)
   call operands are now staged into Value[] by
   `xtensa_ssa_barrier_stage_call_args` (was spilled-only). After it, ALL 15
   single-term arith checks AND all 15 group-bisect checks (incl. the full
   15-term XOR, g14) return 0 in the JIT phase — the arith body is correct in
   `espb_arith_chk`/`espb_arith_grp`, but the original `spill_arith_probe`
   still returns delta 0x80 (bit 7 of byte 0; earlier layouts: 0x3C, 0x24).
   The bug is codegen-layout dependent; the probes pass because their extra
   `sel` parameter shifts allocation.
2. Timer import args after the fix (idx=2, n=5): a0=name ptr, a1=POINTER
   (period slot!), a2=1, a3=0x5a5a, a4=0x486e (=0x1234^0x5a5a). Args carry the
   right magic values in wrong slots — same class as arith: alloca-computed
   values read back through wrong/stale locations.
3. SLLI complemented encoding (db570ce) stays; other groups are green.

## Arith probe artifacts (regenerate from any fresh CI log)
- SSA dump of the probe: grep `SSA-DUMP` f=9 of jit__02 JIT phase
  (insns=121 regs=36 spills=21 args=0x1f i64=0x1f).
- Native code: JIT-ASM4 f=10 (OFF-BY-ONE vs SSA dump f=9: bytes=5774 regs=36
  spills=21 calls=2). Log words are printed as %08x — reverse each 4-byte word
  ("de-swizzle") to get emitter-order bytes. Disassembler: /tmp/xtdis.py
  (recreate if lost; encodings from emitter comments).
- Bytecode map: probe body = 5 i64 args (op 0x13 copies), 15 const pairs
  (op 0x18 + 0x8F → alloca addresses), stores (0x76) to allocas, loads (0x85),
  ADD/SUB/XOR/AND/OR, NOT (const -1 + XOR), MUL.I64.IMM8 (0x52, helper call),
  SHRU.I64.IMM8 (0x58), CMP (0xD3/0xD0) + zext (0x97/0x9B), dispatcher CALL for
  v8=helper(v0), final 15-term XOR chain (bc 425–552).
- Native facts verified by disassembly:
  * All callx8 targets are flash literals (C helpers/dispatcher). NO direct
    JIT→JIT call; the single "call4" in the dump is a misdecoded literal.
  * r17 (v0's alloca address const) is resident in a7 for the whole function;
    it is barrier-saved/reloaded via v_regs[17] around the call and reloaded
    (`l32i a7, a6, 136`) ~20× before uses; chain start `mov.n a8, a7` follows a
    reload. Dispatcher call preserves a0–a7 (C call8).
  * Frame 304 = Value-ctx 64 + 21 spills [64..232) + vararg 32 + win-save 32.
    Slot offsets: slot N ↔ a1+64+8N; slot12=v1addr ... slot20=ge-addr,
    slots 7..11 = b,c,d,e,a addrs. No overlap found.
  * Chain end publishes v_regs[0] correctly; epilogue restores a12–a15.

## Ruled out
- a7 clobber across calls; spill-slot/window-save/vararg overlap; slot reuse
  (static); wrong result publication; entry/exit ABI mismatch for the chain.

## Next steps (ordered)
1. Emulate the probe's native code end-to-end (image + interpreter for
   l32i/s32i/mov/movi/xor/br + functional models of the C helpers: dispatcher
   call = helper(v0), 0x401136e8 = alloca-ish const helper called 15×,
   mul/ushr/cmp helpers). Track every alloca addr+content; find which chain
   term reads wrong and why. Artifacts above are enough to do this offline.
2. If emulation is inconclusive, bisect the ORIGINAL probe shape: exact 5-arg
   copy of spill_arith_probe (no sel) to confirm repro, then delete terms one
   at a time (each = 1 CI cycle, prefer emulation first).
3. Timer: same alloca-class investigation on jit__10 (its import args are
   staged correctly by 92b67c2; values are computed wrongly before staging).
4. After both green: prune ALL temp diagnostics (ESPB_ARITH-CHK/GRP,
   ESPB_TIMER-DIAG, SSA-DUMP, JIT-ASM/JIT-MAP, XTENSA-CALL-IMPORT-*,
   XTENSA-SSA-*, JIT-ENTRY/EXIT), then continue TZ blocks B–F.
