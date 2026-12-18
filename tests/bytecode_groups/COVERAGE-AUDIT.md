# Opcode coverage audit

Coverage is measured from decoded ESPB Code sections, not inferred from C syntax. C source, optimized LLVM IR, translated ESPB and dynamic execution are separate evidence layers. Numbers below are pinned to one historical paired artifact and must not be presented as a live count for later corpora.

## Artifact basis

- Branch: `ESPB_WORK`
- Paired translation run: `44861542751` (success), producer commit `25e79ed04f086efc3b8150c1302deee2f636da42`
- Artifact: `espb-opcode-groups-paired`, 20 modules (10 JIT + 10 Interpreter)
- All 20 modules parse cleanly: 782 instructions, 77 distinct raw opcode values, plus 3 distinct `0xFC` extended subopcodes.
- Runtime interpreter dispatch implements 202 raw opcode values. This artifact covers 77/202 (38.1%); 125 implemented raw opcode values remain unobserved in this artifact.
- Extended coverage: `0xFC 0x03` MEMORY.FILL, `0xFC 0x07` HEAP_FREE, `0xFC 0x0B` HEAP_MALLOC. Only 3 of 15 implemented extended subopcodes are covered.
- Every observed raw opcode is present in the interpreter and in both Xtensa and RISC-V JIT dispatch implementations.
- Each JIT/Interpreter pair has identical function bytecode. The only difference is the HOT flag: all 38 functions are HOT in JIT variants and non-HOT in Interpreter variants.

## Pre-translation bitcode spot-check

A successful bitcode-only build is available without spending translator quota:

- Bitcode workflow run: `44869019337` (success), branch `ESPB_WORK`, source commit `24049ced8f2ab7a43f0c903abee6d24130a6d387`.
- Artifact: `espb-opcode-groups-bc`, artifact ID `14693600365`; ten non-empty .bc files.
- LLVM module target for the inspected groups: `riscv32-esp-unknown-elf`.
- Build environment: ESP-IDF v5.4.1 and Espressif Clang `esp-18.1.2_20240912`.
- Effective compile target for these groups: `--target=riscv32-esp-elf -march=rv32imc_zicsr_zifencei -mabi=ilp32 -Og`. This is `-Og`, not an unoptimized `-O0` build. The captured compile command contains no explicit `-ffast-math` or `-ffp-contract` switch; do not infer a non-default FP contraction policy from that absence.
- Debug compile-unit metadata marks the module `isOptimized=true`.
- `03_float.bc` SHA-256: `e7dd468a25e83aeddb1e109f367ff4ac9bb307c8327e0a19ee8fe29e39a98fdb`.
- `08_atomics.bc` SHA-256: `947b5cf0682bc035607f04297169365117f1161a97af4779dc8e0428021fd539`.

The inspected `float_math` LLVM function contains `fdiv`, a call to `llvm.fmuladd.f32`, two `fsub` operations and `ret`. It does not contain standalone `fmul` or `fadd`. The same module still contains separate F64 `fadd`, `fsub`, `fmul`, `fdiv` operations in `double_math`, and F32 `fmul` plus `fptosi` in `float_convert`. This confirms that the frontend/bitcode stage has already contracted the F32 multiply-plus-add expression into an LLVM fused-multiply-add intrinsic. It does not yet tell us how the translator handles that intrinsic because this bitcode-only artifact has no paired ESPB result.

The inspected `08_atomics.bc` functions call `__atomic_fetch_add_4`, `__atomic_compare_exchange_4`, `__atomic_load_4`, `__atomic_exchange_8`, `__atomic_store_8` and `__atomic_load_8`. There are no LLVM `atomicrmw`, `cmpxchg` or `fence` instructions in either helper function. The RISC-V target feature string contains `-a` (the A/atomic extension is disabled), consistent with the frontend leaving these builtins as helper calls instead of emitting RISC-V atomic instructions. The source-level atomic calls therefore cannot be used as evidence of raw ESPB atomic-opcode coverage.

This spot-check is pre-translation evidence only. Do not merge its LLVM operation counts into the historical ESPB emitted-opcode counts above. The next translator-quota use for this question should be a single targeted translation of this exact `03_float.bc`, not a new ten-group corpus run. That will determine whether `llvm.fmuladd.f32` is correctly lowered, expanded or lost by the translator.

## Confirmed gaps

- Integer: register DIV/REM signed and unsigned, OR/NOT, several shifts, I64 SUB/MUL/OR/NOT and many immediate variants.
- Floating point: MIN/MAX/ABS/SQRT for F32/F64 and most conversion variants; F32 ADD is not present in the emitted corpus.
- Comparisons: most signed/unsigned I32/I64 comparisons and most F32/F64 comparisons.
- Select/conversion: SELECT.F32 and many integer sign/zero extension and truncation variants.
- Memory: STORE.I8/U8/I16/U16/BOOL, LOAD.I8U/I16S/U16/PTR/BOOL, ADDR_OF.
- Atomics: raw RMW opcodes are not covered. The I32 fetch-add/CMPXCHG/load and I64 exchange in the C test are imported `__atomic_*` calls. The only raw atomic opcodes observed are I64 LOAD (`0xEC`) and STORE (`0xED`).
- Extended operations: MEMORY.INIT/COPY, DATA.DROP, ELEM.DROP, TABLE.INIT/COPY/FILL/SIZE/GET/SET, HEAP_REALLOC and HEAP_CALLOC are not covered.
- Native-to-ESPB callback bridge: `07_calls_callbacks.c` tests internal bytecode function pointers and recursion. It does not yet prove native `host_invoke_cb` / `host_invoke_cb2` calls invoke ESPB callbacks through CBMETA. Keep that as an explicit gap until the emitted metadata and both engine paths pass.

## Source / LLVM / translator lowering warning

The emitted `03_float` function corresponding to the F32 arithmetic helper contains DIV.F32 followed by two SUB.F32 operations, but no MUL.F32 or ADD.F32 for source expression `(a * b) + (a / b) - (b - a)`. This is an unresolved source-to-ESPB lowering discrepancy, not yet proof of a translator defect.

The actual bitcode build inherits the ESP-IDF CMake compile command, so frontend optimization and floating-point flags may already have transformed the source before translation. The ESPB translation request then enables additional LLVM optimizations, call-result optimization, alloca optimization, register patching, peephole optimization and compaction. To attribute this observation correctly, inspect the same function in disassembled LLVM IR from the exact .bc used for translation, then compare it with the decoded ESPB Code section:
- If fmul/fadd are already absent from LLVM IR, investigate Clang lowering, effective optimization flags, FP options and test construction.
- If fmul/fadd remain in LLVM IR but disappear from ESPB, investigate translator optimization/lowering.
- If the ESPB instructions exist but are not executed, fix dynamic path coverage rather than changing the translator.
- If they execute but the result is wrong, investigate runtime opcode semantics and expected-value calculation.

Do not infer the exact arithmetic opcode sequence from the C expression, and do not spend translator quota until the pre-translation IR and relevant compile options have been checked. The existing manifest binds the .bc SHA-256, but the current report does not yet retain the exact per-source compile command/options record.

## Runtime execution status

- QEMU run `44864781309` (workflow revision at head `513e582a7567b32a7ec54d6aa65353a494a78066`) failed on both Xtensa and RISC-V at the first Interpreter module `interp__01_integer32.espb`, before any group PASS or benchmark. Xtensa reported LoadProhibited; ESP32-C3 reported Load access fault at `espb_call_function`, `runtime_oc.c:4340`.
- QEMU run `44868439987` (workflow revision/head `114092dcf118209c5b10f70bc0a81c8247bdca85`) also failed on both targets at the same first Interpreter module and before semantic assertions or timing. This revision still used the fixed legacy artifact run `44861542751`.
- Artifact run `44861542751` predates integer32 source fixes `aba89fff64631a12a85da5ab63d54e058c5f640f` and `ae3e2a6925aa937aaf213a57fd7a5bb3933c96c6`. These legacy QEMU failures do not verify the corrected source corpus.
- Paired translator run `44864453025` built all ten LLVM bitcode groups successfully, but the translation step failed before producing paired ESPB modules: translator reported all configured API key slots were quota-exhausted. No artifact with the new provenance manifest was uploaded.
- The current QEMU workflow selects a completed successful paired-translator run and verifies the producer run ID, exact `head_sha`, current source hashes, translator submodule SHA, bitcode hashes and both bytecode hashes before runtime execution. It intentionally rejects legacy paired artifacts without `manifest.json`.
- Latest verified host-tool CI: run `44868924641` completed successfully with 9/9 tests. This verifies host-side helpers and QEMU workflow-selection contracts, not target execution.
- The separate bitcode-only workflow succeeded on run `44868439990` and built ten non-empty bitcode groups. It does not use translator API quota.
- No current QEMU runtime PASS has yet been established for a fresh manifest-bearing artifact.

## Audit rules

1. Report every coverage count with exact producer run ID and manifest source commit.
2. Distinguish implemented opcode count, statically emitted opcode count, dynamically executed opcode paths and semantic assertion coverage.
3. Do not count source syntax as opcode coverage; inspect pre-translation LLVM IR, the emitted ESPB Code section and actual runtime paths. Compiler `__atomic_*` builtins may become LLVM atomics, target-specific sequences or imported calls rather than raw atomic opcodes.
4. Keep static opcode audit outside timed regions. If runtime instrumentation is added, use a distinct coverage profile.
5. Refresh this audit whenever the corpus, translator revision, or opcode implementation changes.

## Acceptance

Before adding many source cases, generate a fresh provenance-bound paired artifact and get a minimal Interpreter/JIT smoke pair through both Xtensa and RISC-V QEMU. Then verify semantic results and expand the corpus against confirmed opcode gaps. Do not change runtime/JIT implementation based on static speculation alone. Preserve the current three-call execution limit for FreeRTOS groups.


## Current emitted-bytecode audit

Current, manifest-bound evidence is available from paired translation run `44879023927` (success), producer commit `3f14d1ff0810b4b5878abfb2feb857dcb9062a49`, artifact ID `14697435593`. Do not conflate these figures with the historical run above.</text>

- Bitcode source artifact: run `44878818621`, ten non-empty groups.
- Incremental paired build reused six exact SHA-matching pairs (`01_integer32`, `02_integer64`, `03_float`, `06_memory`, `09_freertos_task`, `10_freertos_timer`) and translated only four changed groups (`04_control_flow`, `05_select_convert`, `07_calls_callbacks`, `08_atomics`).
- All four translator requests succeeded using key slot 5. Key slots 1–4 reported quota exhausted; slots 6–9 were not needed.
- The emitted-opcode audit decoded all 20 modules (10 JIT + 10 Interpreter) without unknown primary opcodes, truncation or trailing Code bytes. Every pair was byte-identical after clearing only the HOT bit in function headers.
- 55 functions; 2,485 primary opcode occurrences (including the `0xFC` prefix); 30 extended instructions.
- 151 distinct primary opcode byte values were emitted out of 202 implemented Interpreter dispatch entries: **74.75%**. Every generated primary byte has an Interpreter dispatch handler.
- 12 of 14 implemented `0xFC` extended subopcodes were emitted: **85.71%**.
- The machine-readable and Markdown reports are stored in the paired artifact as `emitted-opcode-audit.json` and `emitted-opcode-audit.md`.

### Actual primary-opcode gaps

The current corpus does not emit these 51 implemented primary opcode bytes:

`00 01 05 0B 11 1C 2C 2D 2E 3D 3E 4A 71 73 7B 81 83 89 8E 92 95 96 9C A7 A8 A9 AB AF B0 B1 B3 B4 B5 C7 C8 CD CE CF D0 D1 D2 D3 DE DF EE F0 F2 F3 F4 F5 F6`

The actual generated set includes `0x0D CALL_INDIRECT_PTR`, `0xD7–0xDD` I32 atomic operations, `0xF1` I64 atomic SUB, and `0xEC/0xED` I64 atomic LOAD/STORE. This is evidence of translator output, not yet evidence that every backend implementation is semantically correct.

### Actual extended-opcode gaps

The two implemented extended subopcodes not yet emitted are:

- `0xFC.00 MEMORY.INIT`
- `0xFC.01 DATA.DROP`

Other extended operations now present include MEMORY.COPY/FILL, TABLE.INIT/COPY/FILL/SIZE/GET/SET and HEAP.REALLOC/FREE/CALLOC/MALLOC.

### Per-group emitted counts

| Group | Functions | Primary occurrences | Distinct primary bytes | Extended occurrences | Distinct extended |
|---|---:|---:|---:|---:|---:|
| 01_integer32 | 5 | 377 | 42 | 0 | 0 |
| 02_integer64 | 6 | 289 | 41 | 0 | 0 |
| 03_float | 9 | 401 | 62 | 2 | 1 |
| 04_control_flow | 4 | 99 | 18 | 0 | 0 |
| 05_select_convert | 8 | 295 | 54 | 0 | 0 |
| 06_memory | 4 | 358 | 30 | 15 | 6 |
| 07_calls_callbacks | 12 | 288 | 31 | 13 | 6 |
| 08_atomics | 3 | 260 | 36 | 0 | 0 |
| 09_freertos_task | 2 | 49 | 17 | 0 | 0 |
| 10_freertos_timer | 2 | 69 | 14 | 0 | 0 |

### Runtime status for the current work

- The root shadow-stack frame overlap was fixed: QEMU Interpreter `integer64` and `memory` now pass on both ESP32 and ESP32-C3.
- Interpreter `CALL_INDIRECT_PTR` now resolves raw linear-memory offsets through `func_ptr_map`; the first Interpreter call of `calls_callbacks` passed on both targets. A later repeated-call failure was traced to the test expecting TABLE size 10 after an earlier call had expanded the persistent table; the test now uses a repeatable lower-bound assertion.
- The same plain-offset resolution was added to the shared JIT indirect-pointer helper used by Xtensa and RISC-V. A full QEMU run against the latest paired artifact is still required to establish JIT success.
- `control_flow` and `select_convert` previously failed their aggregate semantic assertions. Their current sources print per-operation diagnostics; the next QEMU log will identify which check is mismatched.
- `atomics` previously failed its aggregate assertion. The current source prints I32 and I64 result values separately. The next QEMU log will determine whether the issue is in raw atomic opcodes or the RV32 `__atomic_exchange_8` host helper.
- No complete QEMU PASS for all ten groups has yet been established on the current artifact. Static emitted-opcode coverage must not be described as runtime semantic coverage.

## Translator coverage versus runtime-opcode coverage

The current **151 / 202 (74.75%)** figure is a static count of distinct primary opcode bytes emitted by this ten-group LLVM-to-ESPB corpus, divided by the number of primary dispatch entries discovered in the Interpreter source. It is not a measure of dynamically executed opcodes, semantic correctness, or complete JIT-backend support.

Do not treat every one of the 51 not-emitted primary bytes as a missing C test case. The LLVM bitcode frontend and the ESPB translator do not necessarily expose a one-to-one lowering path for every runtime opcode. Classify each gap before changing the C corpus:

1. **Source/IR expressible:** an equivalent operation exists in LLVM IR and can be retained in a test function.
2. **Translator lowering gap:** the operation is present in the exact input bitcode but the translator does not emit the corresponding ESPB opcode.
3. **Not expressible through the current LLVM frontend path:** the opcode represents an ESPB/runtime operation with no reliable source-level lowering route.
4. **Already emitted but not dynamically reached or semantically asserted:** fix the test path/assertion, not the translator.

For categories 2 and 3, add a separate raw-ESPB fixture path rather than spending translator quota or inventing C expressions that cannot produce the target opcode. Each fixture must have a valid module/function/signature context and valid operands, and must run in both modes: Interpreter with HOT clear and JIT with HOT set. Keep fixture provenance and counts separate from translator-produced modules, then combine them only in a higher-level runtime coverage report.

The next coverage matrix should track, per opcode, the source/IR construct, translator result (emitted / unsupported / optimized away), fixture source (translated / hand-authored), Interpreter execution, Xtensa JIT execution, RISC-V JIT execution, and semantic assertion. The current audit script checks emitted primary bytes against the Interpreter dispatch table; that check alone does not prove matching JIT dispatch coverage. Audit each JIT backend's opcode handlers as a separate implementation set.

The two current extended gaps, `FC.00 MEMORY.INIT` and `FC.01 DATA.DROP`, must be classified by the same process. Do not count a prefix byte `0xFC` as coverage of an individual extended subopcode.

## SSA RISC-V JIT opcode implementation status (December 2025)

The RISC-V SSA JIT (`components/espb/src/arch/jit_riscv.c`) now implements the primary and extended opcodes that were previously unhandled dispatch entries. Implemented in this pass, adapted from the pre-SSA `Copy_30` backend:

- `0x05` UNREACHABLE (emits `ebreak`).
- `0x7B` STORE.BOOL (SNEZ normalization before `sb`).
- `0x8E` ADDR_OF (vregs-residency mechanism; the operand register is synced to `v_regs[]` and its address is materialized from the frame base).
- Conversions `0xA7` CVT.F32.U64, `0xA8` CVT.F64.U32, `0xA9` CVT.F64.U64, `0xAB` CVT.F32.I64, `0xAD` CVT.F64.I64, `0xAF` CVT.U32.F64, `0xB0` CVT.U64.F32, `0xB3` CVT.I32.F64, `0xB4` CVT.I64.F32, `0xB5` CVT.I64.F64.
- `0xCD`–`0xD3` CMP.I64 signed/unsigned variants (the `0xCC` case widened).
- `0xFC.00` MEMORY.INIT, `0xFC.01` DATA.DROP, `0xFC.05` ELEM.DROP (bulk-memory; DATA.DROP and ELEM.DROP are no-ops, matching the interpreter).

Deliberately not implemented, matching the interpreter, which also has no dispatch entry for them:

- `0x35` (no interpreter handler; would be `op_unhandled`).
- `0x57` RESERVED (`op_unhandled` in the interpreter).

### Interpreter-parity note on conversion semantics

The interpreter reads conversion operands through its typed value macros, which for integer sources yields **signed** semantics for `0xAF` CVT.U32.F64, `0xB0` CVT.U64.F32 and `0xB1` CVT.U64.F64 despite the `U` naming. The pre-SSA `Copy_30` JIT used unsigned helpers there; the SSA JIT now matches the interpreter exactly (`(double)(int32_t)` for 0xAF, `(float)(int64_t)` for 0xB0/0xB1). Any future change to interpreter operand typing must be mirrored here.

### Coverage path for opcodes the translator does not emit

The LLVM-to-ESPB translator cannot emit `0x7B`, `0x8E` or `0xFC.00/01/05` from C sources, so the translated corpus can never cover them. Coverage for these, and for the conversions/CMP.I64 in a form independent of translator lowering, is provided by a hand-authored probe module generated by `tools/bytecode_groups/gen_ssa_jit_probe.py` (three functions: conversions + CMP.I64; STORE.BOOL + ADDR_OF + bulk-memory ops; UNREACHABLE guard). `tests/host_tools/test_ssa_jit_probe.py` asserts the generated module decodes cleanly and contains every target opcode. The probe module can be fed to any backend (host dump tool, QEMU runtime) for execution coverage.

The audit script's `EXTENDED_OPERANDS` table now includes `0xFC.05` (4 operand bytes) so the probe module decodes.

### Corpus probes added to translated groups

- `02_integer64.c`: `integer64_compare_probe` exercises all eight CMP.I64 variants (`0xCC`–`0xD3`) with mixed-sign operands.
- `03_float.c`: `float_widen_probe` (0xA7/A8/A9/AB/AD) and `narrow_to_float_probe` (0xAF/B0/B3/B4/B5 with values inside the interpreter's signed-operand range).
- An `unreachable_guard_probe` (0x05 via `__builtin_unreachable()`) was tried in `03_float.c` and removed: the translator does emit 0x05, but the Xtensa inline JIT has no handler and rejects the whole function at precompile (the ESP32-C3 validate run confirmed the RISC-V SSA JIT compiles the translator-emitted 0x05). Keep 0x05 execution coverage on the hand-authored probe module path instead.
