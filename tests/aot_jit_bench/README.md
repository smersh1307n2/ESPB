# ESPB on-device AOT physical benchmark

This test project reuses the exact ten-case corpus from `tests/jit_bench` and the
paired `.interpreter.espb` / `.jit.espb` artifact produced by
`.github/workflows/espb-jit-bench.yml`.

## Protocol

- Targets: ESP32 Xtensa at 240 MHz and ESP32-C3 RISC-V at 160 MHz.
- Inputs: `iterations=1024`, `seed=0x13579bdf`.
- Modes: Native C (`-Og`), Interpreter, RAM JIT, AOT compiled on device and
  executed from Flash XIP.
- One untimed warm-up, then seven timed samples per mode; report median cycles.
- Every mode must return the same 64-bit result as Native.
- Boot 1 erases only the dedicated test `espb_aot` partition, compiles all ten
  JIT-annotated `.espb` modules on-device, verifies execution and reboots.
- Boot 2 requires `ESPB_AOT_EXEC_XIP_REUSED` for every case; no JIT or
  Interpreter fallback is permitted for the AOT measurement.

## Reported metrics

- Boot-1 on-device compile/store/map time per module and total.
- Boot-2 source-parse / XIP-validation / map time per module and total.
- First-call cycles and warmed-up median execution cycles.
- JIT code bytes, AOT executable code bytes, serialized AOT object bytes and
  actual 4-KiB-sector Flash allocation per module and total (store format v3 packs
  multiple modules into shared 64-KiB XIP pages; ten ~0.6-KiB objects occupy ~40 KiB
  of flash sectors instead of 10 x 64 KiB = 640 KiB).
- Native / Interpreter / JIT / AOT correctness and heap integrity.

The app embeds the paired source modules in its test firmware. The AOT objects
are stored separately in the `espb_aot` partition. Firmware `.bin` size is a
test-fixture size and must not be confused with AOT Flash occupancy.

Build with `ESPB_JIT_BENCH_DIR` pointing to the paired artifact directory.
Do not flash a production device with this test partition table: the first boot
intentionally erases the test `espb_aot` partition.

## Packed store format v3 and lifetime rules

- AOT store format version is `3` (`ESPB_AOT_FMT_VER = 3`). Older store superblocks
  are treated as incompatible and formatted/recompiled on the next write.
- The pool starts at `ESPB_AOT_OFF_POOL = 0x4000` (right after the four 4-KiB
  superblock/catalog A/B sectors).
- Allocation granularity is one 4-KiB erase sector (`ESPB_AOT_STORE_ALLOC_ALIGN`).
  New objects are written and CRC-verified in free sectors before an A/B catalog
  commit; interrupted writes leave unreferenced sectors that future allocations
  erase and reuse. Committed neighbors are never erased.
- XIP loading rounds the mapping offset down to the containing 64-KiB MMU page and
  adjusts the object pointer inside the mapping. Concurrent modules sharing pages
  share an internal refcounted `s_page_maps` mapping; `esp_partition_munmap` is
  called only when the last user unloads.
- Always unmap AOT handles with `espb_aot_unload_module()` (never raw
  `esp_partition_munmap()`). Unload XIP mappings on a page before erasing or writing
  its flash sectors — ESP32 flash cache does not guarantee coherent XIP execution
  from pages being rewritten.
- `EspbAotFuncDesc` now persists `jit_compact_call_frame`, so compact leaf XIP
  functions take the same fast call path as RAM JIT. The benchmark asserts
  `compact_jit == compact_aot` per case.

## Xtensa IRAM vs Flash XIP fetch diagnostics

On `esp32` (Xtensa), after the AOT benchmark suite, the test copies the 448-byte
probe stub to IRAM and writes it to a scratch 64-KiB XIP page in the final,
reserved page of the unused `espb_modules` test partition. The diagnostic erases
and owns that complete 64-KiB page; do not run this test against production data
stored in `espb_modules`.

A 48-KiB sequential NOP stream is generated at runtime from small instruction
templates placed in DROM, then written to Flash in 4-KiB chunks. This keeps the
large sweep out of the firmware `.text` and avoids shifting application code
addresses. The stream is executed before each measurement to evict the ESP32
32-KiB instruction cache. Sweep time, first call after eviction, and the median
of nine warm calls are reported separately.

The six probe cases cover:

- `L32R` literal loads (single pass and 128-iteration loop);
- a chain of 9 direct `CALL8` calls (single pass and 256-iteration loop);
- GOT indirect calls to `memset` (single call and 256-iteration loop).

Output fields include `sweep_iram`, `sweep_xip`, `iram_evict_first`,
`xip_evict_first`, `iram_warm_med` and `xip_warm_med`. A successful run ends
with `[ESPB_AOT_FETCH] summary=PASS heap_ok=1`.