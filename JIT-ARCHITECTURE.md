# ESPB Runtime JIT: Register-Resident Execution Architecture

Status: accepted implementation direction for `ESPB_WORK`.

## Goal

Make generated code fast for ordinary workloads, not only hand-picked arithmetic cases, while keeping both runtime RAM use and generated code size bounded on ESP32-class MCUs. Xtensa and RISC-V must share the analysis model and differ only where the machine ABI and instruction set require it.

## Current architecture (audit)

- The LLVM-to-ESPB translator already performs LLVM IR liveness analysis and graph coloring. That assigns compact **ESPB virtual registers**; it does not assign physical MCU registers for the runtime JIT.
- Runtime JIT code still treats `Value v_regs[]` as the canonical storage for most virtual registers.
- Xtensa has a separate whole-function NO_SPILL analyzer/allocator with CFG reachability, low/high-word liveness, call/barrier preservation, and physical assignment. The decoder admits up to 256 decoded instructions / 2 KiB bytecode; the SSA primary allocator is gated to 256 instructions / 63 virtual registers and falls back to a graph-color path, then to the compatibility allocator, when its budgets do not hold. SSA lowering uses per-instruction physical maps plus an operand/result staging bridge; value round-trips through `Value[]` are restricted to explicit barriers (calls, helper fallbacks, SELECT, high-vreg edge cases) and SSA spills. Barrier save/reload/i64 masks are stored per barrier ordinal instead of per instruction. The prologue saves only the callee-saved registers the plan can clobber: functions with no CALL8, no barriers and no SSA spills keep live values in a8-a15 without saving a12/a13/a15 (the `call8_free_lowering` contract).
- RISC-V has a whole-function SSA emitter with CFG, PHI handling, edge moves and explicit spills, gated at 256 instructions / 64 virtual registers / 2 KiB bytecode. CALL is emitted through the generic `jit_call_espb_function` helper: every function whose plan contains a CALL reserves three frame words beyond the spill/saved area — the v_regs base (t6/x31, caller-saved and clobbered by the helper), the instance pointer (entry a0 is reused by the ABI for the return value) and the original `ra` (the helper stub only preserves the return address into the calling function, so the epilogue reloads `ra` from the frame before `jalr x0, ra`). Arguments and results cross the boundary through `v_regs[0..n]`; the call argument values are stored to `v_regs` right before the call.
- The two backends still duplicate bytecode decoding and dataflow logic and use different eligibility limits; the goal remains one shared analysis feeding both emitters.
- The current Xtensa analyzer's scratch allocation and fixed per-function limits are themselves optimization targets; simply expanding its arrays would increase compile-time RAM and is not an acceptable design.

## Target architecture

```
ESPB bytecode
   |
   v
shared decoder + verifier
   |  instruction records, operands, successors, defs/uses
   v
CFG + dataflow analysis
   |  block use/def, live-in/live-out, call clobbers, value widths
   v
register allocation plan
   |  physical register assignments + explicit spill/reload points
   v
Xtensa emitter                 RISC-V emitter
   |                                  |
   +---------- native code -----------+
```

### Core rules

1. **Registers are the normal execution storage.** A value stays in a physical register while live and resident. It is not written to `v_regs` after every bytecode.
2. **Spill only under pressure or at an ABI boundary.** Spills are explicit and limited to values live across a clobbering call, register pressure, externally visible state, or a fallback transition.
3. **No runtime allocator.** CFG construction, liveness, and register allocation happen during JIT compilation. The running function has no allocator, per-opcode cache lookup, or extra metadata table.
4. **Bound compiler scratch memory.** Use compact instruction/block records and bitsets sized from bytecode length and virtual-register count. Reject the optimized path cleanly when a configured compile-time memory/code-size budget is exceeded; keep the existing backend as fallback.
5. **Keep the bytecode contract unchanged.** The interpreter and module format continue to use `v_regs`. Optimized native code materializes values there only at entry/exit and defined interop points.
6. **Correct control flow first.** A physical assignment is valid across branches only when CFG liveness proves it. Branch targets, loops, switch tables, unreachable blocks, and function exits must be represented explicitly.
7. **Calls obey the real ABI.** Register classes distinguish caller-saved and callee-saved registers. Values live across calls are assigned to preserved registers or spilled around the call. Import/callback helpers receive a coherent `v_regs` view.
8. **Widths and types are explicit.** I32/F32 use one 32-bit register; I64/F64 use a pair or a supported native register class. Partial writes must preserve/clear high halves exactly as the bytecode semantics require.
9. **One analysis, two backends.** Shared code owns decoding, CFG, dataflow, and target-independent allocation requests. Xtensa and RISC-V own physical register classes, ABI save/restore, instruction selection, and final emission.
10. **Fallback remains available.** Unsupported opcodes, unsupported types, excessive pressure, or failed verification select the existing conservative JIT/interpreter path; never emit partially optimized code.

## Memory and code-size policy

- Compiler scratch is temporary and freed immediately after code generation.
- Prefer fixed-capacity or single-allocation scratch arenas over per-instruction heap allocations.
- Do not store full liveness sets per instruction. Keep block-level bitsets and perform bounded reverse scans to derive intervals/interference.
- Keep the allocator sparse/bitset-based; avoid an unbounded quadratic graph of heap objects.
- The optimized path must report compile-time scratch peak, spill count/bytes, generated code bytes, and fallback reason in debug builds.
- Do not trade execution speed for unconditional prologue saves of large register sets. Save only the callee-saved registers actually used by the allocation plan. On Xtensa this is enforced through the `call8_free_lowering` whitelist: opcodes are added only when every emitter lowering for them provably emits no CALL8 and never writes a12-a15 outside the allocation plan.
- Per-instruction diagnostics in the emitters must compile out unless `ESPB_JIT_DEBUG` is set. The JIT generator runs on the MCU; every ungated log line costs flash and compile latency. Function-level summary logs fire once per compiled function and may stay on Info.
- Preserve the current ESP-IDF compiler flags and target configuration.

## Implementation sequence

Progress is tracked against this list; landed items stay here with their commit references.

Landed on `ESPB_WORK`:

- `1d0324e4` RISC-V SSA bring-up logs gated behind `ESPB_JIT_DEBUG` (compiled out at Info level).
- `8208acc7` Xtensa per-insn SSA logs compiled out; leftover crash probes removed.
- `b6125453` Xtensa prologue/epilogue save only the callee-saved registers the plan can clobber (`call8_free_lowering` whitelist + reduced save mask).
- `98ac4c27` call8-free whitelist extended with AND/OR/XOR.I64 and NOT.I64 (their only lowerings are unconditional inline paths; ADD/SUB.I64 reg forms stay out because their fallbacks clobber a12/a13 outside the plan).
- `553bb837` remaining per-insn codegen logs (`SELECT-MAP`, `SSA-FC-BAR*`, `XTENSA-DIRECT/ABI-CALL`, `BC-TRACE`) compiled out.
- `95f01aea` call8-free whitelist extended with ZEXT.I8.I32 and CMP.EQ/NE.I64 (unconditional inline lowerings; 0x96 stays barrier-marked because of the I16 type tag).
- `08d1670a` + `16636c72` XOR.I64 barrier re-lift attempt and revert. Re-examined in `ff8703b`+CI: the recorded CI runs for `08d1670a` are green on both targets (esp32 QEMU smoke 3m27s, paired benchmark 2m27s, all 10 cases result=PASS); the suspected hang matches the quota-limited bitcode-build job (21m14s), not any QEMU run. The lift is restored with the paired-corpus guard.
- `e6599c4` Xtensa SSA barrier masks compacted: five inline per-instruction u64 arrays (~7.5 KiB of `XtensaNoSpillMap`) replaced by an instruction-to-ordinal byte map plus a growable per-ordinal mask block.
- `967f500` Xtensa SSA primary gate raised from 192 to 256 instructions with `ssa_insn_count` and reload indices widened to uint16_t; `XtensaSsaAnalysisScratch` stays within its asserted 24 KiB budget.
- `23f7d47` this document: SSA allocator/emitter contract, ABI barrier model and CI verification status recorded.
- `e9556df` RISC-V SSA CALL (opcode 0x0A): arguments stored to `v_regs`, `jit_call_espb_function` invoked via the helper stub, result reloaded from `v_regs[0]`; frame words for t6 and the instance pointer reserved when the plan contains a CALL.
- `c27a429` RISC-V SSA CALL frame gained the third word for the original `ra`. Without it the call-site `jalr` destroyed the return address into the dispatcher and the epilogue re-entered the middle of the body (`04_control_flow` on esp32c3 took a load access fault after the first post-call `Value[]` read). Verified by the QEMU smoke corpus and the paired JIT microbenchmarks on both targets.
- `e68f3e1` RISC-V SSA i64 spill path unblocked, spill gate removed. Three defects: (1) `emit_c_lw`/`emit_c_sw` swapped RVC offset bits 2 and 6, so every compressed access with offset >= 4 silently addressed 16x further and corrupted i64 hi-word spill/reload whenever the touched register landed in x8-x15; (2) `espb_jit_ir_mark_call_crossings_pred` used the old unscaled position formula while intervals come from the subslot builder, so values crossing a call stayed unmarked and were parked in caller-saved argument registers that the next helper clobbered; (3) the SSA ALLOCA (0x8F) lowering never loaded `v_regs` into `a1`, shifting every helper argument by one. `spill_pressure_probe`/`spill_pressure_call_probe`/`spill_phi_pressure_probe` from `02_integer64` now compile `ssa_native` (7/9/7 spill slots, ALLOCA + CALL) and were verified instruction-by-instruction in an RV32IMC emulator; the QEMU gate reports `spill_funcs=3` on esp32c3.
- RISC-V SSA i64 mul/shift/div coverage: MUL.I64 (0x32), SHL/SHR/USHR.I64 (0x3B/0x3C/0x3D register form) and MUL.I64.IMM8 (0x52) lowered inline (M-extension `mul`/`mulhu`, branchy shamt skeleton for 0/\<32/==32/\>32 with locally patched branch targets); DIVS/REMS/DIVU/REMU.I64 (0x33/0x34/0x36/0x37) and their IMM8 forms (0x53/0x54/0x55/0x56, imm==0 rejected so legacy keeps the divide-by-zero error) lowered through the `jit_helper_*64` division helpers, with decode setting `has_call` and `riscv_ssa_opcode_may_call` extended so values live across the helper stay callee-saved. A first defect — the shift skeleton patched all three branch targets to END — was caught by the RV32 emulator probe harness (`runprobes.py`), which now differential-checks every `02_integer64` function against Python 64-bit эталонами; `reg_shift_probe` was added to the bytecode group so the CI corpus covers the sh == 0/31/32/33/63 paths.

- RISC-V SSA direct register-ABI internal calls: when the CALL (0x0A) callee is already JIT-compiled with the internal entry (`jit_internal_abi`, `jit_code_internal`), the argument count matches `jit_num_args` (≤ 4) and there is at most one result, the emitter stages the arguments with `ssa_emit_parallel_moves` straight into the callee's entry physical registers (`jit_vreg_phys_lo/hi`, 64-bit args occupy lo+hi), saves/restores t6 (x31) around the call, and enters `jit_code_internal` with a direct `jal` when the delta fits ±1 MiB (even offset), else through the call helper with the absolute address. The result is taken from a0/a1 and committed through the normal SSA path; values live across the call are protected by the existing call-crossing mark. Verified on host: `call_chain` in `07_calls_callbacks` emits two direct jal sites into internal entries of `add_inner`/`multiply_inner` and was differential-checked in the RV32 emulator against C semantics (7 vectors); `02_integer64` gained stackless `direct_add2_u64`/`direct_add1_i32` helpers plus `direct_call_u64_probe`/`direct_call_i32_probe` so the CI corpus covers 64-bit argument staging and an i32-ABI callee returning a 64-bit result (the emitter sign-extends the i32 a0 into the 64-bit result pair). The generic `jit_call_espb_function` lowering remains the fallback for non-internal callees, argument-count mismatches and multi-return calls; it cannot be replaced by a plain `jit_code` entry call because the helper gives the callee its own compact frame while a direct entry call would clobber the caller's `Value[]` (ALLOCA results and barrier values live there). The per-function `[RISCV-SSA-USE]` summary now carries `direct=N` (emitted direct register-ABI call sites) and the QEMU native-SSA gate requires at least one function with `direct≥1` on esp32c3, so CI verifies the direct path actually runs, not just that it compiles.

- `39767e6` shared authoritative opcode operand-size table: `espb_jit_opcode_info.h` consumed by the Xtensa vreg-cache scan and the RISC-V block-map scanner; the RISC-V SSA decode loop cross-checks decoded offsets against it, and `test_opcode_table_parity.py` locks the C table to the Python reference (removed a latent drift where RISC-V treated primary 0x16 as decodable).
- `ba39985` the Xtensa no-spill decoder got the same offset cross-check (variable-length 0x09/0xFC skipped with re-basing, full-stream consumption required, unknown opcodes rejected); the QEMU corpus shows identical per-function path counts, so the cross-check rejects nothing on real bytecode.
- `f17e66f` register-resident Xtensa spills, first slice: spilled triadic I32 ALU instructions that the exact-operand bridge executes fully in registers (operands from spill slots or per-instruction physical registers, result published straight to its slot/destination) skip the Value[] result round-trip of the generic spill stage-out; `[XTENSA-SSA-USE]` now also reports `spill=N`. QEMU corpus: identical path assignment, func=2 native code shrank 4318→4198 bytes.
- `f054391` register-resident Xtensa spills, second slice: the same instructions also skip the pre-instruction Value[] operand publish (the bridge reads operands from their authoritative locations); the predicate requires every read to be an explicit operand so implicit-read instructions keep their publish, and the vcache flush stays. func=2 native code is now 4058 bytes (-260 vs the pre-stage-A baseline), all path assignments unchanged, QEMU corpus fully green.
- `0e47742` register-resident Xtensa spills, third slice: AND/OR/XOR.I32 gained the exact-operand bridge for spilled operands/results (a8/a9 are allocator-reserved scratch for these opcodes), and NOT.I32 (already native under spills) joined the predicate, which also removes a latent stale-Value[] overwrite by the generic stage-out; the predicate now covers unary and triadic forms. func=3 native code 878→694 bytes (-21%), func=6 666→634, corpus paths unchanged and fully green.
- `a10d046` register-resident Xtensa spills, fourth slice: SHL/SHRS/SHRU.I32 gained the exact-operand bridge (operands staged into a8/a9, reusing the legacy a8-based SSL/SSR+SLL/SRA/SRL encodings, result published straight to slot/destination); func=6 native code 634→574 bytes (666→574 cumulative, -14% on stage A so far), corpus paths unchanged and fully green.
- `e5b5401` register-resident Xtensa spills, fifth slice: ADD.I32.IMM8 joined the predicate with a resident-result requirement; its mixed-location lowering already reads the operand from its spill slot or physical register, so both Value[] staging sides are skipped. func=2 4058→4018 (4318→4018 cumulative, -7%), func=5 338→322, corpus paths unchanged and fully green.
- `d0a56fe` register-resident Xtensa spills, sixth slice: SUB.I32.IMM8 received the same mixed-location lowering (operand loaded into the resident result register, negated-immediate `addi` in place; `imm8 == -128` stays legacy because it cannot be negated into the ADDI range). func=3 ssa_nospill 694→622 bytes at that point, corpus paths unchanged, 103/103 PASS.
- `6f9c9c5` register-resident Xtensa spills, seventh slice: SHRS/SHRU/AND/OR/XOR.I32.IMM8 (0x47-0x4B) joined the predicate and got mixed-location lowerings; the bitwise forms materialize the immediate in the reserved scratch a9. The predicate now covers all seven single-operand IMM8 ALU opcodes with the resident-result requirement.
- `4f5bf79` register-resident Xtensa spills, eighth slice: MUL.I32.IMM8 (0x42) got the mixed-location lowering with the in-place zero/negation/power-of-two-shift/MULL sequence; no helper call is involved, so no callee window is touched. DIV/REM.I32.IMM8 keep the legacy helper path: their correctness already relies on the spill stage-in refreshing `Value[]`, and skipping the staging around a windowed helper call needs the call-clobber model.
- `f2fa451` register-resident Xtensa spills, ninth slice: the eight mixed-location IMM8 paths are gated on `ssa_current_spill`. Fully resident instructions had been intercepted before the plain fast path and paid a `Value[]` mirror nobody needs there; with the gate func=3 ssa_nospill 774→622 (below the pre-gate 694), func=4 233→225, func=5 282→270, func=9 3026→3014, func=10 1890→1882. The mirror is now emitted only where the spill stage-out was actually skipped.
- `b013d1f` register-resident Xtensa spills, tenth slice: AND/OR/XOR.I64 execute natively at spill instructions when both operand pairs and the result pair are resident (two RRR triplets in place, both staging sides skipped, result mirror kept). The predicate gained a 64-bit triadic class that requires the full resident result pair and rejects spilled operands (no register-only lowering without scratch). func=3 ssa_nospill 610→546 bytes (878→546 cumulative on that path, -38%), corpus paths unchanged, 103/103 PASS. Remaining stage-A items (ADD/SUB.I64 and NOT.I64 mixed forms, CMP non-fused, the DIV/REM/shift-I64 helper bridges) are all barrier- or call-classified opcodes and therefore belong to the stage-B unified barrier/call model rather than to per-opcode emitter patches.

Open parity gaps, in priority order:

1. Xtensa barrier coverage: SELECT and high-vreg edge cases still round-trip through `Value[]`; XOR.I64 native lowering is re-lifted (guarded by the paired QEMU corpus and the per-function `[XTENSA-SSA-USE]` barrier counts).
2. RISC-V direct register-ABI calls: implemented for internal-entry callees (see the entry above); still missing is a fallback for callees whose entry arguments did not all land in physical registers.
3. Shared decoder/dataflow across backends (steps 2-4 below). Step 2 is started: the primary-opcode operand-size contract now lives in one authoritative table, `components/espb/src/espb_jit_opcode_info.h` (`espb_jit_opcode_operand_size`), consumed by the Xtensa vreg-cache scan and the RISC-V block-map scanner; the RISC-V SSA decode loop additionally cross-checks every decoded instruction offset against that table (1 + operand bytes, full-stream consumption) and rejects on drift, and `tests/host_tools/test_opcode_table_parity.py` fails CI when the C table and the Python reference `OPCODE_OPERANDS` in `audit_espb_opcodes.py` diverge or a variable-length opcode (0x04 BR_TABLE, 0x09 CALL_IMPORT, 0xFC extended prefix) gains a fixed size. This also removed a latent drift: the RISC-V copy listed primary 0x16 as decodable (3 operand bytes) while the interpreter, the Xtensa table and the audit reference treat primary 0x16 as unknown (TABLE.COPY exists only as extended 0xFC.16). Still duplicated: register use/def extraction, width derivation and CFG construction per backend.

1. **Stabilize the baseline.** Keep the experimental Xtensa direct-destination fastpath reverted. Fix the current RISC-V QEMU FreeRTOS-task hang without disabling that test.
2. **Shared bytecode model.** Extract the common parts of the existing Xtensa and RISC-V decoders into one authoritative decoder that validates instruction lengths, extracts register uses/defs and widths, and builds basic blocks/successors. Keep target-specific semantics (ABI barriers, helper clobbers, special lowering) outside the shared decoder.
3. **Shared liveness and verification.** Consolidate bounded forward reachability/definite-initialization and backward liveness across all CFG edges, including loops and branch-table successors. Preserve the stronger Xtensa call/barrier analysis while removing duplicate implementations. Add host tests for decoder and dataflow edge cases.
4. **Generalize allocation without growing scratch linearly with instruction count.** Replace the Xtensa v0-v7-only masks and the RISC-V narrow NO_SPILL eligibility with a shared allocation plan supporting the full bytecode virtual-register range. Use block bitsets plus compact live intervals/interference data; cap compile scratch and fail closed to the existing backend when the budget is exceeded. Stable assignments cross CFG edges; spills are emitted only under pressure or at call clobbers.
5. **Bring both backends to parity.** First reproduce the existing Xtensa whole-function behavior on RISC-V, then extend both to the full supported type/opcode set. Keep the small I32/F64 caches only as fallback optimizations; do not stack another cache on top of the allocator.
6. **Benchmark and gate.** Use paired Interpreter/JIT tests on both targets. Compare repeated samples/medians, generated code size, compile scratch peak, heap delta, stack peak, and spill counts. QEMU timings are directional only; hardware measurements are required before claiming cycle-level wins.

## Acceptance criteria

- No semantic regression in the paired Interpreter/JIT corpus on Xtensa or RISC-V.
- No disabled or weakened tests to obtain a green workflow.
- Stable performance improvement across multiple workload classes, not just Fibonacci or immediate arithmetic.
- No unexplained increase in generated code size, peak heap, stack use, or compile-time scratch.
- If the optimized path cannot satisfy its budget or correctness checks, fallback is selected safely.
