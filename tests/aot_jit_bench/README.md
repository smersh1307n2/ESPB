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
  64-KiB Flash allocation per module and total.
- Native / Interpreter / JIT / AOT correctness and heap integrity.

The app embeds the paired source modules in its test firmware. The AOT objects
are stored separately in the `espb_aot` partition. Firmware `.bin` size is a
test-fixture size and must not be confused with AOT Flash occupancy.

Build with `ESPB_JIT_BENCH_DIR` pointing to the paired artifact directory.
Do not flash a production device with this test partition table: the first boot
intentionally erases the test `espb_aot` partition.
