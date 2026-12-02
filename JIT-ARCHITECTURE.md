# ESPB Runtime JIT: Register-Resident Execution Architecture

Status: accepted implementation direction for `ESPB_WORK`.

## Goal

Make generated code fast for ordinary workloads, not only hand-picked arithmetic cases, while keeping both runtime RAM use and generated code size bounded on ESP32-class MCUs. Xtensa and RISC-V must share the analysis model and differ only where the machine ABI and instruction set require it.

## Current architecture (audit)

- The LLVM-to-ESPB translator already performs LLVM IR liveness analysis and graph coloring. That assigns compact **ESPB virtual registers**; it does not assign physical MCU registers for the runtime JIT.
- Runtime JIT code still treats `Value v_regs[]` as the canonical storage for most virtual registers.
- Xtensa has a conservative four-register I32 cache (a12-a15) across selected branch-free ALU sequences. Most other bytecodes are coherence barriers.
- RISC-V has a two-register I32 peephole cache (x5/x6), typed F32/F64 cache slots, and a restricted NO_SPILL path for verified small leaf functions. The rest of the backend flushes cached values around branches, calls, and helpers.
- Both backends therefore pay repeated loads/stores to `v_regs` even when a value remains live in generated code.
- The RISC-V NO_SPILL analysis is embedded in the backend and only recognizes a small bytecode subset. It is not a reusable whole-function allocator.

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
- Do not trade execution speed for unconditional prologue saves of large register sets. Save only the callee-saved registers actually used by the allocation plan.
- Preserve the current ESP-IDF compiler flags and target configuration.

## Implementation sequence

1. **Stabilize the baseline.** Keep the experimental Xtensa direct-destination fastpath reverted. Fix the current RISC-V QEMU FreeRTOS-task hang without disabling that test.
2. **Shared bytecode model.** Add a single authoritative decoder that validates instruction lengths, extracts register uses/defs and widths, and builds basic blocks/successors. Backends may retain private decoders temporarily, but the optimized path must not duplicate opcode-length tables.
3. **Liveness and verification.** Add bounded forward reachability/definite-initialization and backward liveness across all CFG edges, including loops and branch-table successors. Add host tests for decoder and dataflow edge cases.
4. **First register-resident backend slice.** Add a whole-function allocator for a verified I32 subset, first behind an opt-in internal switch. Keep stable mappings across CFG edges; spill only on pressure/call clobbers. Implement equivalent support on Xtensa and RISC-V before enabling it by default.
5. **Expand coverage.** Add I64/F32/F64, memory, comparisons/selects, calls/imports/callbacks, atomics, and FreeRTOS-related boundaries in measured increments.
6. **Benchmark and gate.** Use paired Interpreter/JIT tests on both targets. Compare repeated samples/medians, generated code size, compile scratch peak, heap delta, stack peak, and spill counts. QEMU timings are directional only; hardware measurements are required before claiming cycle-level wins.

## Acceptance criteria

- No semantic regression in the paired Interpreter/JIT corpus on Xtensa or RISC-V.
- No disabled or weakened tests to obtain a green workflow.
- Stable performance improvement across multiple workload classes, not just Fibonacci or immediate arithmetic.
- No unexplained increase in generated code size, peak heap, stack use, or compile-time scratch.
- If the optimized path cannot satisfy its budget or correctness checks, fallback is selected safely.
