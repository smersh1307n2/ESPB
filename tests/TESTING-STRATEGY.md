# ESPB testing architecture

This document defines how ESPB tests are layered and what each result proves. A green host test does not prove target execution; a successful firmware build does not prove bytecode semantics; a QEMU pass does not replace hardware benchmarking.

## 1. Test profiles

| Profile | Executes | Proves | Does not prove |
|---|---|---|---|
| Host tools | Python tools, format helpers, manifest and pair logic | Tool correctness, boundary checks, reproducibility gates | Runtime opcode semantics |
| LLVM corpus | Each isolated C/C++ group through ESP-IDF Clang | The selected sources build into bitcode | Translator output or runtime behavior |
| Translator | LLVM bitcode through ESPB translator | Bytecode artifact generation and structural validity | Correct execution |
| Paired runtime | Same ESPB functions in Interpreter (HOT clear) and JIT (HOT set) | Semantic behavior and engine parity on a target | Physical-board performance |
| ABI / FFI | Native imports, function pointers, native-to-ESPB callbacks and data pointers | Cross-boundary calling convention and marshalling behavior | RTOS scheduling behavior |
| RTOS | Bounded FreeRTOS task/timer cases | Task/timer/callback integration | Microbenchmark timings |
| Performance | Interpreter core, raw JIT entry, public API separately | Relative execution cost for a controlled workload | Translator time or compilation speed |
| Resources / lifecycle | Load, warm-up, execution, unload, heap/stack and code-size snapshots | Memory behavior and lifecycle cleanup | Long-run fragmentation without a dedicated soak test |

## 2. Data flow and provenance

The canonical corpus flow is:

`tests/bytecode_groups/*.c -> ESP-IDF CMake compile command / ESP-Clang -> LLVM .bc -> ESPB translator optimization passes -> ESPB Code section -> Interpreter or JIT`

The Interpreter twin is produced by clearing only the function-header HOT bit (`0x40`) in the translated module. The pair validator must prove:
- every JIT function is HOT;
- every corresponding Interpreter function is non-HOT;
- all non-HOT bits, function bodies, section contents and module metadata remain byte-identical;
- each pair has one-to-one group identity and no missing/extra artifact.

Every paired artifact includes a manifest. The manifest binds:
- repository, branch, producer workflow run ID;
- source commit and translator submodule commit;
- each C source SHA-256;
- each LLVM bitcode SHA-256;
- each JIT bytecode SHA-256;
- each Interpreter bytecode SHA-256.

QEMU must discover a successful producer workflow run, download its artifact and verify the manifest before staging any module or building firmware. A missing manifest, stale run, changed source, changed translator submodule, mismatched hash or missing group is a hard failure. Never silently fall back to an older artifact.

## 3. Correctness and coverage rules

Source syntax is not opcode coverage. The audit is based on decoded ESPB Code sections and the actual raw opcode / extended subopcode values emitted. A source-level `__atomic_*` call does not count as raw atomic-opcode coverage when it becomes an imported native call.

Each group needs:
- a clear semantic purpose and deterministic input;
- explicit expected result or side-effect assertion;
- a stable machine-readable PASS/FAIL marker;
- Interpreter and JIT execution of the same logical test;
- test evidence identifying target, group, mode, source run and module hash.

Opcode coverage and semantic execution coverage are separate:
- *Static emitted coverage* says an opcode occurs in a module.
- *Dynamic execution coverage* says a path containing that opcode actually executed.
- *Semantic assertions* say the output/side effects are correct.

Do not infer dynamic execution from static presence. Add runtime instrumentation only in a separate coverage profile; keep it out of timed benchmark regions. Keep the denominator tied to the exact implementation set and target dispatch implementation under audit.

### 3.1 Attribute a missing or changed opcode to the correct stage

The bitcode builder reuses the effective compiler arguments from ESP-IDF compile_commands.json. The translation request then enables additional LLVM, call-result and alloca optimizations, register patching, peephole optimization and compaction. Thus an expression in C is not a promise that a corresponding operation survives into ESPB.

For an opcode-specific case, compare four checkpoints:
1. C source: the intended operation and runtime-dependent inputs are present.
2. LLVM bitcode / disassembled LLVM IR before translation: determine what ESP-IDF Clang and its effective compile flags produced.
3. ESPB output: inspect what the translator optimization and lowering stages emitted into the Code section.
4. Dynamic runtime: prove that the relevant instruction path executed and its result or side effect is correct in each engine.

Attribute the first point where the operation disappears or changes. If it is absent from LLVM IR, investigate frontend lowering, compiler flags or test construction; this is not evidence of an ESPB translator defect. If it is present in LLVM IR but absent from ESPB, inspect translator optimization/lowering. If it is present in ESPB but not reached, the test lacks dynamic path coverage. If it executes and gives a wrong result, investigate runtime semantics and the expected value.

For reproducible investigations, record the actual compile command or normalized options, ESP-IDF and ESP-Clang versions, target triple/architecture, optimization level, relevant feature defines, floating-point options (including fast-math and contraction), .bc SHA-256, translator revision and translator options. The current paired manifest binds source and .bc hashes but does not itself explain the compiler flags that produced the bitcode.

Test-design caveats: noinline helps preserve a function boundary but does not preserve every operation inside it. Volatile makes specified memory accesses observable but does not guarantee an arithmetic opcode or prevent all algebraic simplification. Constant operands, dead results and compile-time-known branches can fold away the operation under test. Prefer runtime-dependent inputs and an externally observable result, then inspect LLVM IR and ESPB output before spending translator quota. Floating-point expressions are especially sensitive to effective FP flags and contraction/reassociation rules. Atomic builtins may become LLVM atomics, target-specific sequences or imported helpers; only decoded ESPB atomic opcodes count as raw-opcode coverage.

Keep the regular corpus representative of the normal optimized build. A targeted opcode probe may use narrowly scoped, documented controls to preserve an operation, but its results must not be mixed with production-like coverage. Do not globally change compiler flags or ESP-IDF configuration to force an opcode. A local attribute such as optnone may be considered for an isolated probe, but it is not a substitute for inspecting actual IR and final ESPB output.

## 4. ABI and callbacks

Keep distinct tests for:
1. direct local calls and call chains;
2. recursion;
3. function pointers / indirect calls entirely inside bytecode;
4. native imports with ordinary scalar and pointer arguments;
5. native code calling an ESPB function pointer (native-to-ESPB callback);
6. callback user-data and nontrivial argument signatures;
7. callback metadata / automatic closure creation (CBMETA path);
8. pointer marshalling metadata, where used.

The QEMU harness already exposes native helper functions `host_invoke_cb` and `host_invoke_cb2`. The existing `07_calls_callbacks.c` checks local function pointers and recursion, but is not evidence of the native-to-ESPB callback path until it actually imports and invokes those helpers with valid callback metadata. Keep this as an explicit coverage gap until produced bytecode and both engine modes prove it.

## 5. RTOS isolation

FreeRTOS task/timer tests are integration tests, not timing workloads. Keep them deterministic and bounded. The current harness limit is exactly three executor calls per mode for each RTOS group. Each RTOS case must clean up its own task/timer resources and report an explicit assertion. Do not derive Interpreter/JIT speed ratios from RTOS cases.

## 6. Benchmark methodology

Report three different execution costs:
- Interpreter core: resolved function index and execution frame/context overhead; public name lookup excluded.
- Raw JIT entry: direct generated JIT function execution; compilation, precompile, warm-up, register-buffer initialization and argument copying excluded.
- Public API: full public `espb_call_function_sync` path, reported separately.

Use repeated samples and a median (and retain individual samples). Keep correctness checks and instrumentation outside timed regions where practical. Do not include translator/API/build time in runtime execution time. Compare paired workloads, same target, same run and same inputs. QEMU timing is for regression diagnostics and engine ratios; physical-board results are required for external performance claims.

## 7. Resource and lifecycle methodology

Record snapshots outside timers:
- free heap before load;
- after load;
- after JIT readiness / warm-up;
- after execution;
- after unload;
- minimum free heap;
- stack high-water mark before/after;
- JIT generated code bytes;
- all module starts, completions and cleanup results.

A successful test requires unload recovery within a defined tolerance and no persistent heap growth during a repeated lifecycle test. Keep one-time runtime initialization distinct from per-module leaks.

## 8. Target matrix and acceptance gates

Run target jobs independently with fail-fast disabled:
- ESP32 Xtensa;
- ESP32-C3 RISC-V.

Do not mask one target's failure with the other's success. Keep the existing target configuration and CPU frequencies unchanged. Critical results later require physical-board confirmation.

Acceptance order:
1. Host tools pass.
2. All ten LLVM groups compile and produce exactly ten non-empty bitcode files.
3. Translator creates ten JIT and ten Interpreter modules and a valid provenance manifest.
4. Manifest and pair audit pass against the exact selected run.
5. QEMU firmware builds on both targets.
6. All Interpreter and JIT modules load, are ready, execute semantic assertions and unload cleanly.
7. All required group assertions pass in both modes; RTOS groups remain bounded and outside benchmarks.
8. Required benchmark and resource records are complete and valid.
9. Performance claims are rechecked on physical boards.

A failure at an earlier gate blocks interpretation of later gates. In particular, a firmware build pass is not a runtime pass, and a QEMU panic before group assertions is not a semantic opcode failure classification.

## 9. Current engineering constraints

- Work on `ESPB_WORK`; preserve `main` and all other branches.
- Do not alter global ESP-IDF/sdkconfig defaults, CPU frequencies, compiler/linker flags, or IRAM/DRAM placement to influence performance results. Test-only sdkconfig overrides are allowed only for documented functional requirements and must be applied consistently to both targets.
- Do not modify existing runtime modules to accommodate a test unless a reproducible root cause establishes a runtime defect.
- Add tests in small isolated groups and keep artifacts provenance-bound.
- Keep translator API use separate and manual/quota-aware; bitcode generation, LLVM IR inspection and host checks should not spend translator quota.
## 10. Operating sequence

1. A push that changes `tests/bytecode_groups/**` runs the LLVM bitcode build workflow. The fast host-tool workflow runs for changes to the host tools and their tests.
2. Run `Build paired ESPB opcode-group modules` manually when translator quota is available. It re-runs the host checks, compiles the ten LLVM groups, translates each once, creates the Interpreter twin and uploads one provenance-bound artifact.
3. Run `ESPB_WORK dual-mode QEMU tests` manually after the producer succeeds. Leave `paired_run_id` empty to select the newest successful producer run, or supply its exact run ID to reproduce a specific artifact.
4. QEMU verifies run ID, producer `head_sha`, source hashes, translator submodule SHA, bitcode hashes and both module hashes before staging bytecode. A legacy artifact without `manifest.json` is rejected by design.
5. When QEMU runtime code changes, the normal push path starts target tests. Corpus-only changes do not automatically launch QEMU against a possibly stale translator artifact.

The translator workflow is manual/quota-aware by design. Do not repeatedly launch it to validate CMake or bitcode generation: use the separate bitcode workflow, host tests and LLVM IR inspection for those layers.


## 11. On-device AOT E2E validation

AOT-on-device has a separate physical-board acceptance path; it is not covered
by the paired Interpreter/JIT QEMU workflow above. The AOT E2E sequence now
includes the complete `13_all_tests` module in addition to the focused
Fibonacci and Calls modules:

1. First boot compiles the module on the device, stores the serialized object
   in `ESPB_AOT`, and executes it through Flash XIP.
2. The board reboots without erasing the AOT partition.
3. Second boot reuses the stored XIP module and executes the same functional
   group again.
4. Both executions must emit the stable `all_tests=PASS` marker. The test
   also checks callback/FFI and FreeRTOS timer/task behavior.

Physical-board results (24 December 2026):

| Target | AOT XIP functions | Machine-code bytes | Serialized object bytes | First boot | XIP reuse | Functional group |
|---|---:|---:|---:|---|---|---|
| ESP32 Xtensa, 240 MHz | 51/51 | 40,760 | 43,719 | PASS | PASS | PASS |
| ESP32-C3 RISC-V, 160 MHz | 51/51 | 42,616 | 45,575 | PASS | PASS | PASS |

The previous ESP32-C3 `-57` was not an unsupported bytecode operation:
the RISC-V atomic helper addresses were absent from the AOT GOT. The JIT path
uses direct absolute calls and therefore did not expose the missing GOT
entries. All 18 RISC-V atomic helper slots (108–125) are populated: 16 load/store/RMW
helpers plus `jit_atomic_cmpxchg_4` and `jit_atomic_cmpxchg_8`.
`ESPB_AOT_GOT_USED_SLOTS=126`, and the GOT ABI version is 2. Version-1 AOT
objects are rejected and rebuilt instead of running with stale GOT contents.
The updated physical run compiles all 51
functions to XIP and passes `13_all_tests` both immediately after compilation
and after reboot with XIP reuse; the atomic tests execute in both runs. The newly emitted function adds 1,612 machine-code bytes and
1,669 serialized-object bytes compared with the previous 50/51 result.

The test-only configurations enable `CONFIG_LIBFFI_USE_IRAM_POOL=y` for
executable callback closures and set
`CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=4096` for the timer callback test.
These are isolated E2E test settings, not global ESP-IDF defaults. They must
remain documented and equivalent across targets.

The full group takes approximately 43 seconds because it includes deliberate
FreeRTOS delays. This is a functional/lifecycle check, **not** a performance
benchmark. Do not compare this duration against JIT or Interpreter timings.
Use the paired ten-workload physical-board tables for RAM-JIT versus AOT-XIP
performance comparisons.
