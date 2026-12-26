# ESPB — Dynamic Code Execution & Module Platform for ESP32

**ESPB** is a lightweight, embeddable runtime and dynamic module platform for the ESP-IDF framework (ESP32 Xtensa and ESP32-C RISC-V). It enables loading, persisting, compiling, and safely executing pre-compiled `.espb` bytecode modules without full firmware OTA updates — with an **Interpreter**, **Runtime JIT**, **On-Device AOT + Flash XIP**, **Module Manager**, **Inter-Module Contracts with Cooperative Worker Drain**, a **CoAP UDP Remote Control Interface**, and a **.NET / WPF Desktop Client**.

---

## Core Capabilities

### 1. Bytecode Runtime, FFI & Execution Engines (`components/espb`)
* **Sandboxed Execution**: Each module runs with an isolated operand/call stack, virtual registers, linear memory, and a dedicated `multi_heap` sandbox heap (`espb_heap_manager.h`), protected by FreeRTOS synchronization primitives.
* **Compact `.espb` Binary Format**: Section-based format (`Types`, `Imports`, `Functions`, `Code`, `Exports`, `Data`, `Relocations`, `cbmeta`, `immeta`) translated from LLVM IR bitcode (`.bc`). Supports 8–64 bit integers, `float`/`double`, pointers, and atomics.
* **Advanced FFI & Native Callbacks (`libffi`)**: Imports firmware/ESP-IDF host functions into modules, marshals IN/OUT pointer buffers, and generates IRAM-safe native closures so C/RTOS callbacks can invoke ESPB bytecode functions.
* **Multiple Execution Modes**:
  * **Interpreter**: Portable bytecode execution (`JIT_HOT` ignored).
  * **JIT** (Xtensa & RISC-V): Compiles all functions in a module to native machine code in RAM at load time.
  * **Interpreter + JIT (`JIT_HOT`)**: Compiles functions annotated with `__attribute__((annotate("espb_jit_hot")))` to native code while keeping cold functions interpreted.
  * **On-Device AOT + Flash XIP** (`AOT_XIP_ONLY`, `AOT_FORCE_RECOMPILE`, `AUTO`): Compiles modules once on-device, serializes them to the packed `espb_aot` Flash partition (`16`-byte object alignment with crash-safe A/B catalogs and active-mapping write guard), and executes persisted machine code directly from Flash via the 64-KiB MMU XIP cache across reboots. See [AOT-ARCHITECTURE.md](AOT-ARCHITECTURE.md).

### 2. Persistent Store & Module Manager (`components/espb_manager`)
* **Flash & RAM Module Lifecycle**:
  * Streams `.espb` images into the persistent `espb_src` blob partition (`MMAP_ZERO_COPY` or `RAM_COPY`) and maintains a CRC32-protected A/B manifest (up to 32 manifest entries, 8 concurrent active slots).
  * Supports **ephemeral RAM execution** (`espb_mgr_run_memory()`) for one-shot scripts or resident plugins without Flash writes — including direct RAM-to-`espb_aot` compilation when AOT is enabled.
* **Boot Orchestration & Fault Isolation**:
  * Declarative manifest metadata: module `role` (`ONESHOT` / `RESIDENT`), `exec_policy`, `order`, up to 4 dependencies (`depends_on`), `entry_name` / `deinit_name`, and flags (`ENABLED`, `AUTO_START`, `QUARANTINE`).
  * Tracks `boot_attempts` against `max_boot_attempts` and automatically quarantines persistently failing modules (`QUARANTINE`).
* **Dependency-Safe Transitions**:
  * `espb_mgr_run_sequence()` starts all `ENABLED && AUTO_START && !QUARANTINE` modules in topological dependency/`order` order.
  * `espb_mgr_stop_module_ex()` and `espb_mgr_remove_module_ex()` respect active contract references (`refcount`) and support `CASCADE` teardown of dependents.
  * **Atomic `SWITCH` & `ACTIVATE_SET`**: Replaces a live module or activates a target profile with `PERSIST` (updates `AUTO_START`), `CASCADE`, and automatic `ROLLBACK` on failure. Common dependencies across sets stay running without restarts.

### 3. Inter-Module Contracts & Cooperative Worker Drain (`espb_contract`, `espb_contract_api.h`)
* **Versioned Cross-Module RPC & Event Slots**: Modules export ABI-versioned methods (`espb_c_export_fn`), bind safely across Interpreter, JIT, and AOT XIP (`espb_c_bind` / `espb_c_bind_name` / `espb_c_call_i32|i64|ptr`), and publish/subscribe to callback slots (`espb_c_add_cb_slot`, `espb_c_subscribe`, `espb_c_emit_i32`).
* **Cooperative Stop & Background Worker Drain**: Modules spawning background FreeRTOS tasks or timers register workers via `espb_c_worker_enter()` / `espb_c_worker_leave()` (returning generation-safe tokens) and monitor lock-free shutdown flags (`espb_c_worker_should_stop()`, `espb_c_worker_stop_reason()`, or per-module `espb_c_should_stop()`).
  * Stop/Update/Remove/Deinit flows follow a 3-phase `SIGNAL -> DRAIN -> DEINIT & RELEASE` sequence using `ESPB_STOP_{STOP,UPDATE,REMOVE,DEINIT}` and an optional one-shot `ESPB_SLOT_STOP` (`0xFF00`) callback to wake sleeping tasks.
  * Slots with active workers hitting `stop_timeout_ms` (default `2000 ms`) are **retained safely in memory** (`ESPB_ERR_INVALID_STATE` / `ESPB_CTL_ERR_BUSY_STATE`) instead of unmapping live code; `espb_mgr_deinit()` enters `shutting_down` state, closes new work admission, drains queue producers cleanly, and allows safe retry once workers exit.
  * Full guide and module templates: [components/espb_manager/CONTRACTS.md](components/espb_manager/CONTRACTS.md).

### 4. Remote Control Protocol & CoAP UDP Transport (`espb_mgr_ctl`, `espb_ctl_coap`)
* **Compact Binary Control Protocol (`espb_mgr_ctl`)**: Transport-agnostic 14-byte CRC32-framed protocol supporting both stream parsing (`espb_mgr_ctl_feed()`) and datagrams (`espb_mgr_ctl_handle_frame()`):
  * `PING`, `CAPS`, `STATUS`, paginated `LIST`, chunked Flash upload (`UPLOAD_*`), chunked RAM streaming & run (`RAM_*`), `UPSERT`, `SET_FLAGS`, `REMOVE`, `START`, `STOP`, `STOP_ALL`, `SWITCH`, `ACTIVATE_SET`, `RUN_SEQUENCE`, `CALL_EXPORT`, and `REBOOT`.
  * Rich error codes (`BUSY_REFCOUNT`, `BUSY_STATE`, `ROLLBACK_FAILED` with transition diagnostic payload).
* **Fail-Closed Security**: Mutating commands require an application `auth(ctx, cmd, module_id)` callback by default (`UNAUTHORIZED` unless explicitly configured with `allow_unauthenticated = true` for isolated lab setups).
* **CoAP v1 UDP Adapter (`espb_ctl_coap`)**: Built-in RFC 7252 UDP server (`POST /ctl`) with `Content-Format: 42` (`application/octet-stream`) validation, unknown critical option rejection (`4.02 Bad Option`), and `(peer, MID, Token)` deduplication cache. Works identically over QEMU `open_eth` and real Wi-Fi/Ethernet. See [components/espb_manager/REMOTE_CONTROL.md](components/espb_manager/REMOTE_CONTROL.md).

### 5. Desktop Client & Toolchain (`projects/`)
* **`ESPB_Desktop_Client` & `Espb.ControlClient` ([`projects/ESPB_Desktop_Client`](projects/ESPB_Desktop_Client/README.md))**:
  * Cross-platform .NET 10 library (`Espb.ControlClient.dll`) implementing the `espb_mgr_ctl` codec and `CoapUdpTransport`, verified by xUnit tests.
  * Dark-themed Windows WPF app combining the **Translation API** (`.bc -> .espb` via `http://espb.runasp.net/`) and a full **Device Manager** tab: connect/ping, live status & Capabilities view, paginated module table, Flash upload & manifest editor (`MaxBoot`, flags, `Entry Args`), `Run in RAM`, `Call Export`, `Atomic Switch`, `Activate Set`, `Toggle Quarantine`, `Abort Session`, `Reboot` auto-reconnect polling, and actionable error hints (`BusyState`, `BusyRefcount`, `RollbackFailed`).
* **Module Compilation & Examples**: See [MODULE-GENERATION.md](MODULE-GENERATION.md), [`projects/llvm_espb`](https://github.com/smersh1307n2/llvm_espb) ([README](projects/llvm_espb/README.md)), and [`projects/ESP32_PRJ_TO_LLVM`](https://github.com/smersh1307n2/ESP32_PRJ_TO_LLVM).

---

## Repository Layout & Documentation

| Path | Description |
| --- | --- |
| `components/espb/` | Core `.espb` parser, Interpreter, Xtensa/RISC-V JIT, AOT compiler & `espb_aot`/`espb_blob_store` |
| `components/libffi/` | Embedded `libffi` with IRAM closure pool for callbacks |
| `components/espb_manager/` | Module Manager, persistent Flash store/manifest, `espb_contract` & `espb_mgr_ctl` ([CONTRACTS.md](components/espb_manager/CONTRACTS.md), [REMOTE_CONTROL.md](components/espb_manager/REMOTE_CONTROL.md)) |
| `components/espb_ctl_coap/` | Lightweight RFC 7252 CoAP v1 UDP transport adapter over lwIP sockets |
| `projects/ESPB_Desktop_Client/` | .NET 10 `Espb.ControlClient` library & Windows WPF GUI ([README](projects/ESPB_Desktop_Client/README.md)) |
| `projects/llvm_espb/` | Standalone LLVM IR `.bc` → `.espb` translator submodule ([`smersh1307n2/llvm_espb`](https://github.com/smersh1307n2/llvm_espb), [README](projects/llvm_espb/README.md)) |
| `tests/ctl_coap_qemu/` | ESP32 OpenETH QEMU & Wi-Fi CoAP firmware + Python E2E/regression runner ([README](tests/ctl_coap_qemu/README.md)) |
| `tests/host_c/` | Host C unit tests (`heap_manager`, `espb_blob_store`, `espb_manager`/`ctl`, `espb_coap_codec`) with ASan/UBSan |
| `tests/aot_e2e_test/`, `tests/aot_store_test/`, `tests/aot_jit_bench/` | On-device AOT, packed Flash store, multi-module Contract XIP & benchmark test projects |
| `AOT-ARCHITECTURE.md` | Design specification for on-device AOT & Flash XIP persistence |
| `tests/TESTING-STRATEGY.md` | Layered test architecture (host, translator, QEMU, hardware) |
| `LICENSE` / `COMMERCIAL-LICENSE.md` | Dual-licensing terms: GNU AGPLv3 and Commercial (License-Only) terms |
| `CONTRIBUTING.md` | Contributor License Agreement (CLA) for dual-licensed contributions |

---

## Architecture & Core `.espb` API

### Runtime Subsystems (`components/espb`)

* **Parser** ([`espb_interpreter_parser.h`](components/espb/include/espb_interpreter_parser.h)): Reads and validates `.espb` binary images (header, section table, `Types`, `Functions`, `Code`, `Imports`, `Exports`, `Data`, `Relocations`, `cbmeta`, `immeta`).
* **Runtime** ([`espb_interpreter_runtime.h`](components/espb/include/espb_interpreter_runtime.h)): Manages operand/call stacks, virtual registers, JIT/AOT dispatch, and bytecode execution.
* **Direct Core API** ([`espb_api.h`](components/espb/include/espb_api.h)): Low-level entry points for loading standalone modules (`espb_load_module`, `espb_call_function_sync`, `espb_unload_module`) when `espb_manager` is not used.
* **FFI & Callback System** ([`ffi_freertos.h`](components/espb/include/ffi_freertos.h), [`espb_callback_system.h`](components/espb/include/espb_callback_system.h)): Resolves host symbols, invokes native C functions via `libffi`, and manages closure lifetimes.
* **Heap Manager** ([`espb_heap_manager.h`](components/espb/include/espb_heap_manager.h)): Wraps `multi_heap` for sandboxed per-module allocations.

### Direct Core API Example (`espb_api.h`)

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
        ESP_LOGI("ESPB", "add(10, 32) = %d", (int)result.i32);
    }

    espb_unload_module(module_handle);
}
```

For production multi-module orchestration, persistent Flash storage, contracts, and remote management, initialize `EspbManager` (`components/espb_manager/include/espb_manager.h`) and `EspbCtlCoapServer` (`components/espb_ctl_coap/include/espb_ctl_coap.h`).

---

## Building, Configuration & Testing

* **Host C Test Suite** (runs in milliseconds with ASan/UBSan and `-Wall -Wextra -Werror`):
  ```bash
  bash tests/host_c/run_tests.sh
  ```
* **CoAP UDP + AOT + Reboot + Worker Drain QEMU E2E**: See [tests/ctl_coap_qemu/README.md](tests/ctl_coap_qemu/README.md).
* **Translation**: Translate LLVM `.bc` modules via [`llvm_espb`](projects/llvm_espb/README.md) (`projects/llvm_espb`), the [ESPB Web Translator](http://espb.runasp.net/), or the **Translation API** tab in [ESPB_Desktop_Client](projects/ESPB_Desktop_Client/README.md).

### Configuration Notes for RISC-V Targets & Callbacks

* When using `libffi` runtime trampolines on ESP32 RISC-V targets (`CONFIG_ESP_SYSTEM_MEMPROT_FEATURE`), disable memory protection in `menuconfig` (`Component config -> ESP System Settings -> Memory protection -> Enable memory protection`) after reviewing your security requirements.
* Recommended baseline stack/IRAM settings for callback-heavy modules:
  * Main Task Stack Size: `8192`, Timer Task Stack Size: `8192`
  * ESP32-C3 Shadow Stack Initial / Increment: `4096` / `4096`
  * `CONFIG_LIBFFI_USE_IRAM_POOL=y` (IRAM pool size `>= 1024` bytes)

## License

**ESPB** (runtime, JIT/AOT, `espb_manager`, `espb_ctl_coap`, ESPB `libffi` runtime glue, and companion submodules [`llvm_espb`](https://github.com/smersh1307n2/llvm_espb) and [`ESPB_Desktop_Client`](https://github.com/smersh1307n2/ESPB_Desktop_Client)) is **dual-licensed**:

* **Open Source — GNU AGPLv3 ([`LICENSE`](LICENSE))**: Free for open-source projects, research, and evaluation under the GNU Affero General Public License v3.0 (requires source disclosure for firmware, linked applications, and network-accessible services under Section 13; see also [`components/espb/LICENSE`](components/espb/LICENSE)).
* **Commercial License ([`COMMERCIAL-LICENSE.md`](COMMERCIAL-LICENSE.md))**: Permits closed-source proprietary firmware, commercial hardware products, private/hosted translation pipelines, and OEM desktop software without AGPLv3 source-disclosure obligations. Issued as **License-Only** (no mandatory support/SLA included). Inquiries: `smersh@bk.ru` or [Boosty](https://boosty.to/espb).
* **Contributing ([`CONTRIBUTING.md`](CONTRIBUTING.md))**: Contributions are accepted under the dual-license Contributor License Agreement (CLA).
* **Third-Party Attribution**: Upstream `libffi` core in [`components/libffi/LICENSE-libffi.txt`](components/libffi/LICENSE-libffi.txt) remains licensed under the **MIT License**; ESP-IDF, LLVMSharp/libLLVM, and .NET dependencies remain under their respective upstream open-source licenses.

---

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
| On-device compile + store + map (first boot) | 3,286,452 µs | 908,012 µs |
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

The 22 December benchmark above used one 64-KiB XIP slot per module (640 KiB total). The later sector-exclusive allocator reduced this to 40,960 bytes (10 × 4-KiB sectors). The 24 December packed-store validation below removes per-object sector rounding while retaining crash-safe updates.

### Execution cycles

The final column is the AOT cycle count relative to RAM JIT:
`(AOT / JIT - 1) × 100%`. Negative values mean AOT was faster.

#### ESP32-C3 — 160 MHz

| Workload | Native | Interpreter | JIT | AOT XIP | AOT vs JIT |
|---|---:|---:|---:|---:|---:|
| Arithmetic | 43,051 | 1,372,498 | 47,508 | 47,717 | +0.4% |
| Branches | 32,130 | 1,356,028 | 64,749 | 64,955 | +0.3% |
| Memory | 29,501 | 1,397,406 | 46,082 | 46,112 | +0.1% |
| Calls | 80,929 | 3,681,124 | 148,934 | 139,747 | -6.2% |
| Multiply immediate | 7,185 | 1,372,701 | 7,397 | 7,606 | +2.8% |
| SSA leaf | 22 | 1,363,245 | 219 | 427 | +95.0% |
| Register pressure | 61 | 1,422,705 | 253 | 462 | +82.6% |
| i64 register pressure | 28 | 1,373,187 | 244 | 453 | +85.7% |
| i64 call live-through | 571 | 1,421,082 | 1,942 | 1,944 | +0.1% |
| Fibonacci | 1,009,222 | 16,558,271 | 1,527,266 | 1,525,247 | -0.1% |

#### ESP32 Xtensa — 240 MHz

| Workload | Native | Interpreter | JIT | AOT XIP | AOT vs JIT |
|---|---:|---:|---:|---:|---:|
| Arithmetic | 55,361 | 2,082,251 | 57,748 | 58,906 | +2.0% |
| Branches | 47,359 | 2,082,239 | 72,826 | 73,039 | +0.3% |
| Memory | 37,958 | 2,102,137 | 46,910 | 45,979 | -2.0% |
| Calls | 102,426 | 4,431,296 | 165,356 | 165,402 | +0.0% |
| Multiply immediate | 6,168 | 2,061,443 | 7,398 | 7,609 | +2.9% |
| SSA leaf | 29 | 2,061,424 | 212 | 429 | +102.4% |
| Register pressure | 87 | 2,103,092 | 265 | 476 | +79.6% |
| i64 register pressure | 70 | 2,082,260 | 245 | 456 | +86.1% |
| i64 call live-through | 754 | 2,104,018 | 2,271 | 3,276 | +44.3% |
| Fibonacci | 1,326,302 | 21,449,693 | 2,416,082 | 2,416,901 | +0.0% |

### Findings

- `xtensa_sync_code()` now skips `esp_cache_msync()` for internal DRAM AOT staging buffers as well as IRAM. The physical rerun produced **zero** `esp_cache_msync(103): invalid addr or null pointer` warnings; AOT and RAM-JIT execution cycles remained at the previous baseline.

- For loop-heavy workloads (Arithmetic, Branches, Memory, Calls and
  Fibonacci), AOT XIP is within about 2.2% of RAM JIT on both targets.
- The benchmark now resolves the `app_main` export once and uses the
  module-local function index for timed calls. This removes repeated export
  name lookup and import counting from the hot path. Tiny SSA leaf and
  register-pressure cases improved by roughly 17–19% versus the initial AOT
  run, but still include fixed AOT runtime-call overhead.
- Xtensa i64 call live-through remains 44.3% slower than JIT, compared with
  0.1% on C3. The generated Xtensa AOT caller already uses direct internal
  calls, so this remaining difference is not the repeated export lookup; the
  XIP instruction-fetch/call path needs further isolation and profiling.
- AOT executable code size is close to JIT: +1.3% on Xtensa and -1.2% on C3.

## AOT store packing validation (24 December 2026)

The store now places objects at 16-byte boundaries, allowing multiple modules to share a 4-KiB erase sector and a 64-KiB XIP MMU page. It writes only into erased byte ranges. Sector reclamation is allowed only when neither the active nor the previous valid A/B catalog references an object in the erase range. Writes intersecting active XIP mappings are rejected.

The dedicated `tests/aot_store_test` passed on both physical targets. It covers first write, same-sector update, A/B rollback after corrupting the newer superblock, CRC and layout-hash rejection, XIP execution, shared-page mapping ownership, cross-page mapping and the active-page write guard.

The ten-workload `tests/aot_jit_bench` also passed on both targets after packing. All ten AOT XIP results matched the expected values; heap integrity passed. After each run, the dedicated `espb_aot` partition was read back and both catalogs showed generation 10 with ten entries. The catalog offsets confirm spans `0x4000-0x55DE` on Xtensa and `0x4000-0x58DE` on C3.

| Metric | ESP32 Xtensa (240 MHz) | ESP32-C3 RISC-V (160 MHz) |
|---|---:|---:|
| Serialized AOT object bytes | 5,514 | 6,302 |
| Packed Flash span | 5,598 bytes | 6,366 bytes |
| Previous 4-KiB sector-exclusive footprint | 40,960 bytes | 40,960 bytes |
| Flash reduction | 86.3% | 84.5% |
| Store test | PASS | PASS |
| AOT XIP suite | PASS 10/10 | PASS 10/10 |

The benchmark field `flash_alloc_bytes_total` still sums each object rounded to a 4-KiB reclaim span (40,960 bytes); it is not the packed physical occupancy. The packed span above is calculated from the 16-byte-aligned object offsets and actual object sizes.

## Latest packed AOT XIP execution comparison (24 December 2026)

This is the latest paired execution-cycle capture after the 16-byte packed-store
change. It compares persistent AOT code executed from Flash XIP against the
ordinary RAM JIT path, using the same ten-workload corpus. These are warm
steady-state measurements from physical boards; they are not compile or load
times. The AOT and JIT results are from the same benchmark run on each board.

The final column is `(AOT XIP / RAM JIT - 1) × 100%`: negative means AOT XIP
used fewer cycles; positive means ordinary RAM JIT was faster. Values are
rounded to two decimal places.

### ESP32 Xtensa — 240 MHz

| Workload | RAM JIT cycles | AOT XIP cycles | AOT vs JIT |
|---|---:|---:|---:|
| Arithmetic | 57,748 | 57,756 | +0.01% |
| Branches | 72,826 | 72,834 | +0.01% |
| Memory | 46,910 | 45,942 | -2.06% |
| Calls | 165,356 | 165,365 | +0.01% |
| Multiply immediate | 7,398 | 7,406 | +0.11% |
| SSA leaf | 212 | 220 | +3.77% |
| Register pressure | 265 | 273 | +3.02% |
| i64 register pressure | 245 | 253 | +3.27% |
| i64 call live-through | 2,271 | 2,292 | +0.92% |
| Fibonacci | 2,416,089 | 2,415,920 | -0.01% |

### ESP32-C3 RISC-V — 160 MHz

| Workload | RAM JIT cycles | AOT XIP cycles | AOT vs JIT |
|---|---:|---:|---:|
| Arithmetic | 47,509 | 47,506 | -0.01% |
| Branches | 64,750 | 64,747 | -0.00% |
| Memory | 45,720 | 45,883 | +0.36% |
| Calls | 148,935 | 139,716 | -6.19% |
| Multiply immediate | 7,398 | 7,395 | -0.04% |
| SSA leaf | 220 | 217 | -1.36% |
| Register pressure | 254 | 251 | -1.18% |
| i64 register pressure | 245 | 242 | -1.22% |
| i64 call live-through | 1,943 | 1,913 | -1.54% |
| Fibonacci | 1,527,265 | 1,525,214 | -0.13% |

### Interpretation

- **Xtensa:** AOT XIP is effectively level with RAM JIT for the larger
  workloads (within about 2.1%). The small leaf/register-pressure tests are
  3.0–3.8% slower in this capture, consistent with a small fixed call/dispatch
  cost rather than a broad XIP execution penalty.
- **ESP32-C3:** AOT XIP is level with or slightly faster than RAM JIT in nine
  workloads; Calls is 6.19% faster. Memory is 0.36% slower.
- The two targets show no broad steady-state performance regression from
  executing the persisted machine code out of Flash XIP. Small differences
  should be treated as measurement-level deltas, not architectural speedups.
- These results compare **AOT XIP with ordinary RAM JIT**, not AOT with the
  interpreter. The interpreter-vs-JIT baseline remains in the
  [Physical JIT microbenchmarks](#physical-jit-microbenchmarks) tables above.
  The earlier 22/23 December AOT tables retain their Native and Interpreter
  columns for the corresponding earlier runs; do not combine cycle columns
  from different captures as if they were measured simultaneously.

### Packed Flash footprint after the same run

| Metric | ESP32 Xtensa | ESP32-C3 RISC-V |
|---|---:|---:|
| Serialized AOT object bytes (10 modules) | 5,514 | 6,302 |
| Actual packed Flash span, including alignment gaps | 5,598 bytes | 6,366 bytes |
| Previous 4-KiB-per-object allocation | 40,960 bytes | 40,960 bytes |
| Reduction versus sector-exclusive allocation | 86.3% | 84.5% |
| AOT XIP benchmark | PASS 10/10 | PASS 10/10 |
| Heap integrity | PASS | PASS |

The packed spans were verified by reading back the physical `espb_aot`
partition and parsing the committed catalog entries (generation 10, ten
objects). The benchmark's `flash_alloc_bytes_total` field still reports the
sum of sector-rounded reclaim spans; it is **not** the packed physical
occupancy. The packed Flash figures above use actual object offsets and sizes.

### Full functional E2E: `13_all_tests` (24 December 2026)

The full functional group was added to the on-device AOT E2E sequence. It is
executed after compiling the module on the first boot and again after reboot
from the persisted XIP image. Both boards reported `all_tests=PASS` on both
passes.

| Metric | ESP32 Xtensa (240 MHz) | ESP32-C3 RISC-V (160 MHz) |
|---|---:|---:|
| Module source bytes | 30,026 | 30,026 |
| Functions emitted to AOT XIP | 51 / 51 | 51 / 51 |
| Generated machine-code bytes | 40,760 | 42,616 |
| Serialized AOT object bytes | 43,719 | 45,575 |
| First boot: compile + XIP execution | PASS | PASS |
| Second boot: XIP reuse + execution | PASS | PASS |
| Full `13_all_tests` result | PASS | PASS |

**RISC-V AOT fix (24 December 2026):** the previous `-57` was caused by
missing GOT entries for 18 RISC-V atomic helper functions. Ordinary JIT
emits direct absolute helper calls, while AOT requires every helper address
to be present in the fixed GOT. The missing entries made `emit_call_helper()`
set `ctx.error`, which surfaced as `ESPB_ERR_JIT_UNSUPPORTED_OPCODE`.
Slots 108-125 are assigned to all 18 RISC-V atomic helpers: 16 load/store/RMW helpers plus `jit_atomic_cmpxchg_4` and `jit_atomic_cmpxchg_8`.
`ESPB_AOT_GOT_USED_SLOTS` is 126, and the GOT ABI version is 2.
Version-1 objects are rejected and rebuilt so stale modules cannot execute
against the old table. On ESP32-C3 the module now compiles 51/51
functions to AOT XIP; no function fallback is needed. The first-boot compile
and second-boot XIP reuse both execute the full functional group successfully,
including I32 and I64 atomic operations. Compared with the previous 50/51 run,
the newly emitted function adds 1,612 bytes of machine code and 1,669 bytes to
the serialized object.

The test-only sdkconfig enables `CONFIG_LIBFFI_USE_IRAM_POOL=y` so callback
closures are allocated in executable memory, and raises
`CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH` to 4096 bytes for the timer callback
test. These are local E2E test settings; no global ESP-IDF defaults were
changed.

The full-suite duration is approximately 43.2 seconds per execution on both boards. The measured first-boot / post-reboot XIP execution times were 43.230 / 43.234 seconds on Xtensa and 43.188055 / 43.199027 seconds on ESP32-C3. It includes deliberate FreeRTOS delays and timer/task checks, so it is a functional validation duration, **not** a performance comparison.
The paired RAM-JIT versus AOT-XIP cycle comparisons remain the ten-workload tables
above; no JIT-versus-AOT speedup is inferred from `13_all_tests`.

## Latest Physical AOT XIP Validation (23 December 2026)

This section records the follow-up hardware run performed on 23 December. It
supersedes the 22 December AOT execution-cycle and storage figures above where
the measurements differ. Both targets completed all ten workloads with
matching Native/Interpreter/JIT/AOT return values and reported **10/10 PASS**.

### Test conditions and procedure

- ESP32 Xtensa at **240 MHz**; ESP32-C3 RISC-V at **160 MHz**; ESP-IDF v5.4.
- The same ten-workload corpus was used: Arithmetic, Branches, Memory, Calls,
  Multiply immediate, SSA leaf, Register pressure, i64 register pressure,
  i64 call live-through and Fibonacci.
- Each result is the median of seven timed samples. Cycle counts are reported
  as measured on the board; compare ratios within each board.
- AOT was executed directly from mapped Flash XIP objects, without JIT or
  interpreter fallback.
- The XIP probe is 448 bytes and compares an IRAM-resident code path with its
  XIP-resident counterpart. It reports the first cold access separately from
  warmed, cached accesses.

### Execution cycles

The last column is `(AOT XIP / RAM JIT - 1) × 100%`. A negative value means
AOT XIP used fewer cycles than RAM JIT.

#### ESP32 Xtensa — 240 MHz

| Workload | Native | Interpreter | JIT | AOT XIP | AOT vs JIT |
|---|---:|---:|---:|---:|---:|
| Arithmetic | 55,361 | 1,240,701 | 57,748 | 57,756 | +0.01% |
| Branches | 47,359 | 1,452,566 | 72,826 | 72,834 | +0.01% |
| Memory | 37,958 | 1,183,102 | 46,910 | 45,942 | -2.06% |
| Calls | 102,426 | 4,228,952 | 165,356 | 165,365 | +0.01% |
| Multiply immediate | 6,168 | 174,485 | 7,398 | 7,406 | +0.11% |
| SSA leaf | 29 | 9,156 | 212 | 220 | +3.77% |
| Register pressure | 87 | 10,556 | 265 | 273 | +3.02% |
| i64 register pressure | 70 | 10,197 | 245 | 253 | +3.27% |
| i64 call live-through | 754 | 30,577 | 2,271 | 2,292 | +0.92% |
| Fibonacci | 1,326,301 | 19,801,146 | 2,416,074 | 2,415,919 | -0.01% |

#### ESP32-C3 RISC-V — 160 MHz

| Workload | Native | Interpreter | JIT | AOT XIP | AOT vs JIT |
|---|---:|---:|---:|---:|---:|
| Arithmetic | 43,051 | 981,639 | 47,509 | 47,506 | -0.01% |
| Branches | 32,130 | 1,146,763 | 64,750 | 64,747 | 0.00% |
| Memory | 29,501 | 897,398 | 46,122 | 46,214 | +0.20% |
| Calls | 80,929 | 3,544,184 | 148,935 | 139,716 | -6.19% |
| Multiply immediate | 7,185 | 142,556 | 7,398 | 7,395 | -0.04% |
| SSA leaf | 22 | 4,970 | 220 | 217 | -1.36% |
| Register pressure | 61 | 6,137 | 254 | 251 | -1.18% |
| i64 register pressure | 28 | 5,865 | 245 | 242 | -1.22% |
| i64 call live-through | 571 | 20,205 | 1,943 | 1,913 | -1.54% |
| Fibonacci | 1,009,219 | 16,621,299 | 1,527,264 | 1,525,213 | -0.13% |

Across the loop-heavy workloads, AOT XIP is effectively at RAM-JIT speed:
the Xtensa differences are between -2.06% and +0.01%; the ESP32-C3
differences are between -6.19% and +0.20%. The tiny SSA/register-pressure
workloads show a larger fixed-cost sensitivity, but remain functionally
correct and within the measured range shown above.

### AOT object size and XIP loading

| Metric | ESP32 Xtensa | ESP32-C3 RISC-V |
|---|---:|---:|
| RAM JIT machine-code bytes (10 workloads) | 4,141 | 5,046 |
| AOT XIP executable-code bytes | 4,196 | 4,984 |
| Serialized AOT object bytes | 5,514 | 6,302 |
| Flash allocation for ten modules | 40,960 bytes | 40,960 bytes |
| Time to load/map ten XIP objects | 186,916 µs | 163,651 µs |

AOT executable-code size is close to RAM JIT: +1.33% on Xtensa and -1.23%
on ESP32-C3. The ten-module Flash allocation is 40 KiB in this run.

### Cold versus warm XIP fetch cost

The revised diagnostic forces a real I-cache eviction before every measurement. A 48-KiB sequential XIP NOP sweep (larger than the ESP32 32-KiB instruction cache) is generated at runtime and executed from the reserved scratch page. Its duration is reported separately from the measured probe call. Each row reports the first call after eviction and the median of nine warm calls.

| Probe | Iterations | IRAM after eviction | XIP after eviction | Cold XIP overhead | IRAM warm median | XIP warm median |
|---|---:|---:|---:|---:|---:|---:|
| L32R loop | 128 | 7,360 | 14,056 | +6,696 | 6,412 | 6,412 |
| L32R once | 1 | 1,009 | 7,720 | +6,711 | 62 | 62 |
| CALL8 × 9 loop | 256 | 33,472 | 41,110 | +7,638 | 32,524 | 32,524 |
| CALL8 × 9 once | 1 | 1,087 | 8,725 | +7,638 | 139 | 139 |
| GOT memset loop | 256 | 16,063 | 19,885 | +3,822 | 15,116 | 15,116 |
| GOT memset once | 1 | 1,018 | 4,852 | +3,834 | 71 | 71 |

The 48-KiB eviction sweep takes about **1,486,666 cycles** (approximately 6.19 ms at 240 MHz). Probe addresses: IRAM **0x4008E5FC**, XIP **0x40140000**. All six warm medians match IRAM exactly; the measured penalty is confined to the first instruction fetch after eviction, not steady-state execution. The diagnostic reports `summary=PASS`, `heap_ok=1`, `stub_bytes=448`, `image_bytes=49600`.

The sweep is assembled from small instruction templates in DROM and written to the reserved scratch page in 4-KiB chunks. It does not add a 48-KiB executable section to the firmware `.text`, avoiding code-layout changes that can perturb unrelated XIP measurements.
### Conclusions

- Both architectures passed **10/10** AOT XIP workloads with matching
  results across Native, Interpreter, JIT and AOT.
- For the principal loop/call/Fibonacci workloads, persistent AOT XIP
  execution is close to RAM JIT execution on both boards.
- ESP32-C3 Calls is 6.19% faster in AOT XIP than RAM JIT in this run.
- The isolated probe shows a cold first-fetch penalty, while warmed XIP
  execution matched IRAM in the measured loops.
- These are physical-board measurements, not QEMU timing estimates. Keep
  board frequency, firmware configuration, corpus and sampling procedure
  fixed for future comparisons.


## AOT multi-module Contract Host API XIP validation (24 December 2026)

The two-module Contract Host API test now runs with both modules compiled to AOT and executed from Flash XIP. It uses the existing `tests/aot_e2e_test` project and the existing `.espb` fixtures; no separate demo application is involved.

### C3 placement constraint and partition layout

The XIP mapper uses 64-KiB MMU pages while the AOT store allocates objects at 16-byte boundaries and reclaims 4-KiB erase sectors. Writes into any page covered by an active XIP mapping remain rejected. The previous 128-KiB AOT partition could have both of its MMU pages covered by the `13_all_tests` object and later A/B versions, leaving no independent page for another module while the first module remained active.

The fix preserves the active-mapping write guard and increases the 4-MB AOT partition from `0x20000` (128 KiB) to `0x40000` (256 KiB). `espb_src` moves from `0x2B0000` to `0x2D0000` and remains `0x20000` bytes. The corresponding layouts were updated in `partitions_espb_4mb.csv`, `tests/aot_e2e_test/partitions_aot_4mb.csv`, `tests/aot_jit_bench/partitions_aot_4mb.csv` and `tests/aot_store_test/partitions_aot_4mb.csv`. The larger `tests/aot_probe` partition was already sufficient.

Explicit manager policies `ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE` and `ESPB_MGR_EXEC_AOT_XIP_ONLY` now disable JIT and interpreter fallback. A successful run under either policy therefore cannot silently pass by executing non-AOT code.

### Contract pair and results

The provider registers ABI version 1, exports `add`, and exposes an event slot. The consumer binds to the provider, calls `add(19, 23)`, subscribes to the event and emits `77`. The expected combined result is `119`; both modules must stop with zero remaining references.

| Platform | AOT/XIP pair | Result | References after stop | Heap | E2E |
|---|---:|---:|---:|---:|---:|
| ESP32 Xtensa QEMU | PASS | 119 | 0 | OK | PASS |
| ESP32-C3 RISC-V QEMU | PASS | 119 | 0 | OK | PASS |
| ESP32 Xtensa, 240 MHz | PASS | 119 | 0 | OK | PASS |
| ESP32-C3 RISC-V, 160 MHz | PASS | 119 | 0 | OK | PASS |

On C3, the provider AOT object was stored at `0x20000` and the consumer at `0x30000`, on separate 64-KiB pages. The consumer compiled and executed while the provider's XIP mapping remained active. This directly exercises the placement case that failed with the 128-KiB partition.

All four runs also passed the existing `13_all_tests` AOT flow: boot 1 compiled and stored the module; after reboot, boot 2 reused it through Flash XIP. Each run ended with `BYTECODE_CONTRACT_PAIR ... mode=AOT_XIP PASS=1`, `refs=0`, `heap_ok=1` and `RESULT=PASS`.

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
