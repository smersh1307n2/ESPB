# ESPB paired JIT microbenchmarks

The ten cases in this directory are the shared Native / Interpreter / JIT benchmark corpus used by the QEMU workflow and the physical ESP32 runner. Keep their source, arguments, expected results and iteration count identical between those paths.

## Physical ESP32 firmware

The `espb-jit-bench.yml` workflow now builds a separate `esp32` firmware artifact after translating the paired corpus. It uses the same ten paired ESPB modules as the QEMU jobs.

For a local build, extract the `espb-jit-bench-paired` artifact and set:

```powershell
$env:ESPB_JIT_BENCH_DIR = "C:\path\to\paired-artifact"
idf.py set-target esp32
idf.py build
```

The root `main` component embeds the ten Interpreter/JIT pairs and compiles the exact same C sources as the Native baseline at `-Og`. It rejects partial benchmark corpora. Without the artifact, it builds a tiny skip stub and does not link the Native benchmark functions into the normal firmware.

Flash the resulting `ESPB_Test.bin` to the physical ESP32 and capture UART output. The benchmark runs after the existing 11 paired opcode-group checks.

## Measurement protocol

- Target: physical ESP32 Xtensa at the project's normal configured CPU frequency.
- Cases and source: exactly the ten cases in this directory, also used by QEMU.
- Arguments: `iterations=1024`, `seed=0x13579bdf`.
- One untimed warm-up, then seven timed samples per mode.
- Reported cycles: median of seven samples, measured with `esp_cpu_get_cycle_count()`.
- Modes: Native C compiled at `-Og`, Interpreter module, HOT/JIT module.
- Correctness: every sample must return the same result as Native.
- JIT size: sum of `jit_code_size` for every compiled HOT function in each case; per-case bytes and suite total are printed.
- Additional diagnostics: load/compile time, heap deltas after unload, and stack high-water-mark delta.

The stable output records are `[ESPB_BENCH] case=...` and `[ESPB_BENCH] suite=...`. Keep QEMU and physical-board results in separate reports; never compare their cycle counts directly.

The physical benchmark firmware contains extra embedded test modules, so its `.bin` size is a test-fixture size, not the production firmware size. The workflow records that binary size separately from compiled JIT code bytes.
