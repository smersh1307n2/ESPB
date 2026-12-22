# ESPB Interpreter Component

## Overview

**ESPB** is a lightweight, embeddable bytecode interpreter designed for the ESP-IDF framework. It enables loading and execution of pre-compiled code modules in a sandboxed environment on ESP32 microcontrollers. The interpreter is written in C and integrates with FreeRTOS and `libffi` to provide a Foreign Function Interface (FFI) for calling native C/C++ functions from interpreted code.

This component is useful for applications that require dynamic code loading, safe execution of third-party logic, or updating application logic without a full firmware OTA update.

## Core Features

* **Sandboxed Execution**: Code runs within a dedicated memory space, with controlled access to system resources.
* **Custom Bytecode Format (`.espb`)**: A section-based binary format optimized for low-memory environments, inspired by formats such as WebAssembly.
* **Rich Type System**: Supports integers (8 to 64-bit), floats, doubles, and pointers.
* **Advanced FFI**: Calls native C functions from bytecode using `libffi`.
* **Host Bindings & Callbacks**:
  * Import native functions into the sandbox.
  * Pass interpreter functions as callbacks to native functions.
  * Automatic marshalling for pointer arguments (e.g. IN/OUT buffers).
* **Memory Management**: A custom heap manager (`multi_heap`) manages allocations within the sandbox.
* **Thread-Safety**: Instance-level operations use FreeRTOS synchronization primitives.

## JIT Compilation

ESPB includes a Just-In-Time (JIT) compiler that translates ESPB bytecode into native machine code at runtime.

### Supported Architectures

* **Xtensa** (ESP32 series)
* **RISC-V** (ESP32-C series)

JIT has been exercised on ESP32, ESP32-C3 and ESP32-C6. Other targets may require additional validation.

### Execution Modes

The runtime supports these execution policies:

* **Interpreter**: Execute functions in the interpreter. `JIT_HOT` annotations are ignored.
* **JIT**: Compile all functions in the loaded module to native code. A module must be compilable in this mode; do not treat an interpreter fallback as a successful JIT-only run.
* **Interpreter + JIT**: Compile functions marked `JIT_HOT` to native code and execute other functions in the interpreter.

### JIT_HOT Functions

In the mixed **Interpreter + JIT** mode, functions marked with the `JIT_HOT` attribute are compiled to native code and executed as native machine code. Other functions remain interpreted.

For example, mark a function in the LLVM IR source before translating it to ESPB bytecode:

```c
__attribute__((annotate("espb_jit_hot")))
int performance_critical(int value) {
    return value * 2;
}
```

For translation instructions and examples, see the companion project: [ESP32_PRJ_TO_LLVM](https://github.com/smersh1307n2/ESP32_PRJ_TO_LLVM).

## Hardware Test Results (21 December 2026)

The following results were collected on physical boards using the ESPB_WORK test firmware. They are measurements from this specific test run, not universal performance guarantees.

### Test conditions

| Parameter | ESP32-C3 | ESP32 (Xtensa) |
|---|---:|---:|
| Target architecture | RISC-V | Xtensa |
| CPU frequency (runtime UART report) | 160 MHz | 240 MHz |
| ESP-IDF compiler optimization profile | DEBUG | DEBUG |
| Build directory | `build_c3` | `build_xtensa` |
| Board connection during this run | COM7 | COM10 |

* ESP-IDF version: v5.4.
* Both targets were built with the DEBUG optimization profile (not PERF).
* The same test firmware and paired ESPB test modules were used on both boards.
* The hardware runner loaded 13 module pairs in Interpreter and JIT variants: 26 module executions per board. The run reached `13_all_tests` in both modes.
* The separate physical JIT microbenchmark suite contains 10 paired workloads. Each workload executes 1,024 iterations per sample; seven samples are collected and the median cycle count is reported.
* The benchmark reports Native, Interpreter and JIT execution cycles. JIT compilation time and generated JIT code size are reported separately; compilation time is not included in the execution-cycle comparison.
* Cycle counts are board-clock cycles. Since the boards ran at different frequencies (160 vs 240 MHz), compare raw cycle counts within each board; for cross-board time comparisons use cycles divided by the clock frequency.

### Physical JIT microbenchmarks

All ten workloads reported `result=PASS` on both boards. The 64-bit result value matched between Native, Interpreter and JIT for every workload on each board. The **Interpreter / Native** and **JIT / Native** columns show execution-cycle ratios against Native (`mode cycles ÷ Native cycles`). For example, `1.50x` means the mode takes 50% more execution cycles than Native; `1.00x` is parity. Ratios are rounded to two decimal places.

#### ESP32-C3 — 160 MHz

| Workload | Native cycles | Interpreter cycles | Interpreter / Native | JIT cycles | JIT / Native | JIT code bytes |
|---|---:|---:|---:|---:|---:|---:|
| Arithmetic | 42,030 | 1,439,929 | 34.26x | 47,510 | 1.13x | 782 |
| Branches | 31,615 | 1,438,558 | 45.50x | 64,751 | 2.05x | 446 |
| Memory | 30,589 | 1,436,444 | 46.96x | 45,751 | 1.50x | 386 |
| Calls | 81,953 | 3,679,062 | 44.89x | 148,937 | 1.82x | 526 |
| Multiply immediate | 6,161 | 1,372,541 | 222.78x | 7,399 | 1.20x | 68 |
| SSA leaf | 22 | 1,372,645 | 62392.95x | 221 | 10.05x | 24 |
| Register pressure | 61 | 1,439,948 | 23605.70x | 255 | 4.18x | 128 |
| i64 register pressure | 30 | 1,372,158 | 45738.60x | 246 | 8.20x | 108 |
| i64 call live-through | 580 | 1,437,022 | 2477.62x | 1,944 | 3.35x | 2,022 |
| Fibonacci | 1,099,840 | 16,963,072 | 15.42x | 1,527,265 | 1.39x | 556 |

Total generated JIT code across these ten workloads: **5,046 bytes**.

#### ESP32 Xtensa — 240 MHz

| Workload | Native cycles | Interpreter cycles | Interpreter / Native | JIT cycles | JIT / Native | JIT code bytes |
|---|---:|---:|---:|---:|---:|---:|
| Arithmetic | 55,361 | 2,124,957 | 38.38x | 57,748 | 1.04x | 594 |
| Branches | 47,359 | 2,124,978 | 44.87x | 72,826 | 1.54x | 328 |
| Memory | 37,958 | 2,124,018 | 55.96x | 46,889 | 1.24x | 296 |
| Calls | 102,426 | 4,412,202 | 43.08x | 165,336 | 1.61x | 387 |
| Multiply immediate | 6,168 | 2,082,357 | 337.61x | 7,398 | 1.20x | 69 |
| SSA leaf | 29 | 2,082,357 | 71805.41x | 212 | 7.31x | 36 |
| Register pressure | 87 | 2,124,015 | 24413.97x | 265 | 3.05x | 141 |
| i64 register pressure | 70 | 2,104,122 | 30058.89x | 245 | 3.50x | 108 |
| i64 call live-through | 754 | 2,124,960 | 2818.25x | 2,250 | 2.98x | 1,666 |
| Fibonacci | 1,326,301 | 22,130,662 | 16.69x | 2,416,006 | 1.82x | 516 |

Total generated JIT code across these ten workloads: **4,141 bytes**.

### Fibonacci performance module

The separate `12_fibonacci_performance` module ran 7,000 calls on each board. The firmware reported:

| Board | Mode | Total cycles (7,000 calls) | Average cycles per call |
|---|---|---:|---:|
| ESP32-C3, 160 MHz | Interpreter | 107,924,497 | 15,417 |
| ESP32-C3, 160 MHz | JIT | 10,207,090 | 1,458 |
| ESP32 Xtensa, 240 MHz | Interpreter | 139,242,718 | 19,891 |
| ESP32 Xtensa, 240 MHz | JIT | 15,977,439 | 2,282 |

### Full test module

The `13_all_tests` module was loaded and executed in both Interpreter and JIT modes on both boards. The logs report `all_tests=PASS arg=1112` for all four runs. The visible checks include indirect calls and tables, control-flow operations, and memory copy/fill. The compare-exchange message containing `(failure)` is the expected failed compare-exchange case: the expected value is updated to the actual value (100), while the atomic variable remains 100.

**Test-reporting limitation:** `13_all_tests` currently reports an aggregate result and diagnostic text rather than a machine-readable count of every individual assertion. Therefore, the aggregate PASS should not be interpreted as a formal per-assertion test report. The dedicated 10-case microbenchmark suite does provide an explicit `passed=10 expected=10` result on each board.

### Results summary

* The dedicated microbenchmark suite passed **10/10** cases on ESP32-C3 and **10/10** on ESP32 Xtensa.
* Native, Interpreter and JIT produced matching result values in all ten paired benchmark workloads.
* JIT execution was faster than Interpreter in all ten workloads on both boards.
* The Fibonacci workload remains slower in JIT than Native: approximately 1.39x Native time on ESP32-C3 and 1.82x Native time on ESP32 Xtensa, based on the measured cycles at each board's clock.
* Cross-board comparisons must account for the different CPU frequencies. For example, the JIT Fibonacci workload is about 9.55 ms on C3 and 10.07 ms on Xtensa when converting the reported cycles using the configured CPU clocks.

These measurements are useful as a reproducible baseline for subsequent JIT and interpreter changes. For a valid before/after comparison, keep the firmware configuration, module inputs, CPU frequency, and measurement procedure unchanged.

## Physical AOT-on-device Results (22 December 2026)

AOT-on-device was tested on physical ESP32 Xtensa and ESP32-C3 boards using
the same ten-workload corpus listed above. Unlike the JIT baseline, the AOT
modules were compiled on the device, persisted in the dedicated Flash
partition, and then executed after reboot from the mapped XIP objects.

### Test procedure

- ESP32 Xtensa: 240 MHz; ESP32-C3: 160 MHz; ESP-IDF v5.4.
- The ten paired workloads were Arithmetic, Branches, Memory, Calls,
  Multiply immediate, SSA leaf, Register pressure, i64 register pressure,
  i64 call live-through and Fibonacci.
- Boot 1 compiled the ten JIT-annotated modules on-device and stored the AOT
  objects in the dedicated `espb_aot` partition.
- After reboot, boot 2 reused the persisted objects through XIP. The AOT path
  was required to run without JIT or interpreter fallback.
- Each workload used 1,024 iterations, one warm-up and seven timed samples;
  the median cycle count is reported. Native, Interpreter, JIT and AOT results
  were checked for matching return values. Both boards reported
  `PASS 10/10` and `heap_ok=1`.
- AOT load time includes source parsing, compatibility and CRC validation,
  instantiation and mapping; it is not MMU mapping time alone.

### Startup, code and storage

| Metric | ESP32 Xtensa | ESP32-C3 RISC-V |
|---|---:|---:|
| On-device compile + store + map (first boot) | 3,266,786 µs | 908,012 µs |
| Reuse/load of all 10 XIP objects (second boot) | 428,857 µs | 433,020 µs |
| Average XIP load per module | 42.89 ms | 43.30 ms |
| JIT machine-code bytes | 4,141 | 5,046 |
| AOT executable-code bytes | 4,196 | 4,984 |
| AOT serialized-object bytes | 5,500 | 6,288 |
| Flash allocation for 10 AOT modules | 655,360 bytes | 655,360 bytes |
| Test firmware `.bin` size | 624,480 bytes | 609,072 bytes |

The firmware `.bin` includes the benchmark harness and embedded source modules;
it is not the size of the persisted AOT payload. AOT object and executable
machine-code sizes are shown separately.

The current store allocates one 64-KiB XIP slot per module: 640 KiB of slot
space for only 5.5–6.3 KiB of serialized objects. This is the main storage
inefficiency in the current ten-module test. Packing multiple objects into
shared XIP pages is a follow-up design target; it must preserve independent
module replacement and crash-safe catalog updates.

### Execution cycles

The final column is the AOT cycle count relative to RAM JIT:
`(AOT / JIT - 1) × 100%`. Negative values mean AOT was faster.

#### ESP32-C3 — 160 MHz

| Workload | Native | Interpreter | JIT | AOT XIP | AOT vs JIT |
|---|---:|---:|---:|---:|---:|
| Arithmetic | 42,029 | 1,371,776 | 47,513 | 47,717 | +0.4% |
| Branches | 31,614 | 1,365,666 | 64,754 | 64,955 | +0.3% |
| Memory | 30,588 | 1,373,627 | 46,084 | 46,112 | +0.1% |
| Calls | 81,952 | 3,681,105 | 148,936 | 139,747 | -6.2% |
| Multiply immediate | 6,160 | 1,362,903 | 7,402 | 7,606 | +2.8% |
| SSA leaf | 21 | 1,372,296 | 224 | 427 | +95.0% |
| Register pressure | 61 | 1,423,916 | 258 | 462 | +82.6% |
| i64 register pressure | 29 | 1,372,791 | 249 | 453 | +85.7% |
| i64 call live-through | 579 | 1,405,855 | 1,944 | 1,944 | +0.1% |
| Fibonacci | 1,099,830 | 16,568,137 | 1,527,268 | 1,525,247 | -0.1% |

#### ESP32 Xtensa — 240 MHz

| Workload | Native | Interpreter | JIT | AOT XIP | AOT vs JIT |
|---|---:|---:|---:|---:|---:|
| Arithmetic | 55,361 | 2,081,298 | 57,748 | 58,906 | +2.0% |
| Branches | 47,359 | 2,081,289 | 72,826 | 73,039 | +0.3% |
| Memory | 37,958 | 2,102,147 | 46,910 | 45,979 | -2.0% |
| Calls | 102,426 | 4,431,896 | 165,356 | 165,402 | +0.0% |
| Multiply immediate | 6,168 | 2,060,487 | 7,398 | 7,609 | +2.9% |
| SSA leaf | 29 | 2,060,489 | 212 | 429 | +102.4% |
| Register pressure | 87 | 2,102,151 | 265 | 476 | +79.6% |
| i64 register pressure | 70 | 2,081,315 | 245 | 456 | +86.1% |
| i64 call live-through | 754 | 2,102,138 | 2,271 | 3,276 | +44.2% |
| Fibonacci | 1,326,302 | 21,443,966 | 2,416,084 | 2,416,901 | +0.0% |

### Findings

- For loop-heavy workloads (Arithmetic, Branches, Memory, Calls and
  Fibonacci), AOT XIP is within about 2.2% of RAM JIT on both targets.
- The benchmark now resolves the \`app_main\` export once and uses the
  module-local function index for timed calls. This removes repeated export
  name lookup and import counting from the hot path. Tiny SSA leaf and
  register-pressure cases improved by roughly 17–19% versus the initial AOT
  run, but still include fixed AOT runtime-call overhead.
- Xtensa i64 call live-through remains 44.2% slower than JIT, compared with
  0.1% on C3. The generated Xtensa AOT caller already uses direct internal
  calls, so this remaining difference is not the repeated export lookup; the
  XIP instruction-fetch/call path needs further isolation and profiling.
- AOT executable code size is close to JIT: +1.3% on Xtensa and -1.2% on C3.

The detailed run log and methodology are recorded in
`AOT_JIT_BENCH_RESULTS.md`; the reproducible test project is
`tests/aot_jit_bench`.

## Architecture

The ESPB component consists of several key modules:

* **Parser** ([`espb_interpreter_parser.h`](include/espb_interpreter_parser.h)): Reads and validates the `.espb` binary file, including its header, section table, and sections such as Types, Functions, Code, Imports, Exports and Data.
* **Runtime** ([`espb_interpreter_runtime.h`](include/espb_interpreter_runtime.h)): Manages VM state, including the operand stack, call stack and virtual registers, and executes bytecode instructions.
* **Public API** ([`espb_api.h`](include/espb_api.h)): Entry points for loading modules and calling exported functions.
* **FFI & Callback System** ([`ffi_freertos.h`](include/ffi_freertos.h), [`espb_callback_system.h`](include/espb_callback_system.h)): Resolves imported host symbols, invokes native functions through `libffi`, and creates native closures for ESPB callbacks.
* **Heap Manager** ([`espb_heap_manager.h`](include/espb_heap_manager.h)): Wraps `multi_heap` to provide a dedicated heap for each module instance.

## The .espb Binary Format

The `.espb` format consists of a header and a series of sections.

* **Header** (`EspbHeader`): Contains the magic number (`ESPB`), version, flags and section count.
* **Section Table**: An array of `SectionHeaderEntry` structures describing section IDs, offsets and sizes.

Key sections include:

* `Types`: Function signatures.
* `Imports`: Required host functions, globals or memories.
* `Functions`: Internal functions and their type signatures.
* `Code`: Bytecode for each function.
* `Exports`: Functions exposed to the host.
* `Data`: Data segments loaded into module linear memory.
* `Relocations`: Runtime relocation information for functions and data.
* `cbmeta` / `immeta`: Metadata for FFI callbacks and pointer marshalling.

## Public API Usage

The main API functions are declared in [`espb_api.h`](include/espb_api.h).

### Data Types

* `espb_handle_t`: An opaque handle representing a loaded module instance.
* `Value`: A union representing a value of any supported type on the operand stack.
* `EspbResult`: An enum for status and error codes.

### Core Functions

* `espb_load_module(const uint8_t *data, size_t size, espb_handle_t *handle)`: Parses, validates and instantiates an ESPB module from a byte buffer.
* `espb_unload_module(espb_handle_t handle)`: Frees resources associated with a module instance, including memory, globals and FFI closures.
* `espb_call_function_sync(espb_handle_t handle, const char* name, const Value *args, uint32_t num_args, Value *results)`: Calls an exported function by name.

### Example

```c
#include "espb_api.h"
#include "esp_log.h"

extern const uint8_t my_module_espb_data[];
extern const size_t my_module_espb_size;

void run_espb_code(void) {
    espb_handle_t module_handle = NULL;
    EspbResult res = espb_load_module(
        my_module_espb_data, my_module_espb_size, &module_handle);

    if (res != ESPB_OK) {
        ESP_LOGE("ESPB", "Failed to load module: %d", res);
        return;
    }

    Value args[2] = { ESPB_I32(10), ESPB_I32(32) };
    Value result;

    res = espb_call_function_sync(module_handle, "add", args, 2, &result);
    if (res == ESPB_OK) {
        ESP_LOGI("ESPB", "add(10, 32) = %d", result.value.i32);
    }

    espb_unload_module(module_handle);
}
```

## Building

The component is configured via `CMakeLists.txt` and registered as a standard ESP-IDF component.

## License

Components espb and libffi are licensed under the **GNU Affero General Public License v3.0**. See the [`LICENSE`](LICENSE) file for details.

## Configuration for RISC-V Targets

When using this component on ESP32 RISC-V targets, special configuration may be required for closures (callbacks).

For the tested `libffi` trampoline implementation, memory protection must be disabled because `libffi` writes executable trampoline code to RAM, which memory protection can prevent:

* Open `Component config` -> `ESP System Settings` -> `Memory protection`.
* Disable `Enable memory protection`.

Review the security implications for your application before changing this setting.

## Stack and IRAM Settings for Examples

The following settings have been verified for the provided examples. Adjust them to your application's requirements.

* **Main Task Stack Size**: `8192`
  * `Component config` -> `ESP System Settings` -> `Main task stack size`
* **Timer Task Stack Size**: `8192`
  * `Component config` -> `ESP System Settings` -> `Timer task stack size`
* **Initial Shadow Stack Size**: `4096`
  * `Component config` -> `ESP32C3-specific` -> `Initial shadow stack size (bytes)`
* **Shadow Stack Increment Size**: `4096`
  * `Component config` -> `ESP32C3-specific` -> `Shadow stack increment size (bytes)`
* **Enable IRAM Pool for Closures**:
  * `Component config` -> `libffi` -> `Use IRAM memory pool for closures`
* **IRAM Pool Size**: `1024` bytes.

## Translation

The generated LLVM IR can be translated using the web-based translator:

**[ESPB Web Translator](http://espb.runasp.net/)**

For translation, use the `linked_module.bc` binary file.

---

## Support ESPB ❤️

ESPB is a solo-maintained open-source project. Your support helps accelerate development.

Due to regional restrictions in Russia, direct GitHub Sponsors / Open Collective payouts are not available.

Please support via **Boosty** (main channel — RU + international cards, subscriptions, one-time):

* https://boosty.to/espb
* https://boosty.to/espb/purchase/3843441?ssource=DIRECT&share=subscription_link
* https://boosty.to/espb/purchase/3843676?ssource=DIRECT&share=subscription_link

Funds go directly to:

* On-device AOT compilation
* Offline/local converter
* JIT optimizations
* Cross-platform toolchain
* Tests, documentation and examples

Thank you for supporting ESPB! 🚀
