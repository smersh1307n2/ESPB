# Physical AOT-on-device benchmark results

Date: 2026-12-22
Source corpus: `README.md` → **Physical JIT microbenchmarks**
Test project: `tests/aot_jit_bench`

## Method

The exact ten-workload corpus was used on both targets: Arithmetic, Branches,
Memory, Calls, Multiply immediate, SSA leaf, Register pressure, i64 register
pressure, i64 call live-through and Fibonacci.

- Native C baseline compiled with `-Og`.
- Paired Interpreter and JIT `.espb` modules from `.work/jit_bench/paired`.
- AOT compiles the JIT-annotated module on the device on boot 1, writes it to
  `espb_aot`, verifies it, and reboots.
- Boot 2 must reuse the persisted XIP object. JIT/Interpreter fallback is
  disabled for the AOT path.
- Each result uses 1024 iterations, one untimed warm-up, seven timed samples,
  and the median cycle count. All four modes must return the same value.
- Both boards reported `heap_ok=1`.

## Physical targets and aggregate results

| Metric | ESP32 Xtensa | ESP32-C3 RISC-V |
|---|---:|---:|
| CPU frequency | 240 MHz | 160 MHz |
| GOT base | `0x3FFDFE00` | `0x3FCCE000` |
| Physical suite | PASS 10/10 | PASS 10/10 |
| On-device compile + store + map, boot 1 | 3,266,786 µs | 908,012 µs |
| XIP reuse/load total, boot 2 | 428,927 µs | 431,598 µs |
| Average XIP load per module | 42.89 ms | 43.16 ms |
| JIT code bytes (same corpus) | 4,141 | 5,046 |
| AOT executable code bytes | 4,196 | 4,984 |
| AOT serialized object bytes | 5,500 | 6,288 |
| AOT Flash allocation | 655,360 bytes | 655,360 bytes |
| Test firmware `.bin` size | 624,208 bytes | 608,912 bytes |

The firmware image includes the test harness and embedded source modules; it is
not the AOT payload size. AOT object size and executable code size are reported
separately.

## Per-workload execution cycles

The last column is `(AOT / JIT - 1) × 100%`: negative means AOT was faster.

### ESP32-C3 — 160 MHz

| Workload | Native | Interpreter | JIT | AOT XIP | AOT vs JIT |
|---|---:|---:|---:|---:|---:|
| Arithmetic | 42,029 | 1,371,776 | 47,513 | 47,810 | +0.6% |
| Branches | 31,614 | 1,365,666 | 64,754 | 65,048 | +0.5% |
| Memory | 30,588 | 1,373,627 | 46,084 | 46,205 | +0.3% |
| Calls | 81,952 | 3,681,105 | 148,936 | 139,840 | -6.1% |
| Multiply immediate | 6,160 | 1,362,903 | 7,402 | 7,699 | +4.0% |
| SSA leaf | 21 | 1,372,296 | 224 | 520 | +132.1% |
| Register pressure | 61 | 1,423,916 | 258 | 555 | +115.1% |
| i64 register pressure | 29 | 1,372,791 | 249 | 546 | +119.3% |
| i64 call live-through | 579 | 1,405,855 | 1,944 | 2,037 | +4.8% |
| Fibonacci | 1,099,830 | 16,568,137 | 1,527,268 | 1,525,340 | -0.1% |

### ESP32 Xtensa — 240 MHz

| Workload | Native | Interpreter | JIT | AOT XIP | AOT vs JIT |
|---|---:|---:|---:|---:|---:|
| Arithmetic | 55,361 | 2,081,298 | 57,748 | 59,004 | +2.2% |
| Branches | 47,359 | 2,081,289 | 72,826 | 73,137 | +0.4% |
| Memory | 37,958 | 2,102,147 | 46,910 | 46,076 | -1.8% |
| Calls | 102,426 | 4,431,896 | 165,356 | 165,499 | +0.1% |
| Multiply immediate | 6,168 | 2,060,487 | 7,398 | 7,707 | +4.2% |
| SSA leaf | 29 | 2,060,489 | 212 | 527 | +148.6% |
| Register pressure | 87 | 2,102,151 | 265 | 574 | +116.6% |
| i64 register pressure | 70 | 2,081,315 | 245 | 554 | +126.1% |
| i64 call live-through | 754 | 2,102,138 | 2,271 | 3,373 | +48.5% |
| Fibonacci | 1,326,302 | 21,443,966 | 2,416,084 | 2,417,000 | +0.0% |

## Storage and startup interpretation

The 22 December baseline used one 64-KiB XIP slot per module (640 KiB). A subsequent sector-exclusive allocator used 40,960 bytes for ten objects (one 4-KiB sector each). The 24 December packed-store follow-up is documented below.

The first boot compiles all ten modules in about 3.27 s on Xtensa and 0.91 s on
C3. After reboot, loading/validating/mapping the ten persisted objects takes
about 0.43 s on either board. This XIP-load number includes parsing the source
module, compatibility/CRC checks, instantiation and mapping; it is not a
measurement of MMU mapping alone.

## Performance interpretation and next bottlenecks

- On the loop-heavy workloads (Arithmetic, Branches, Memory, Calls and
  Fibonacci), AOT XIP is within roughly 2.2% of RAM JIT on both targets. Calls
  is 6.1% faster on C3; Memory is 1.8% faster on Xtensa.
- The small SSA leaf and register-pressure cases are 2.1–2.5× slower through
  the current AOT runtime call path. This is not evidence that XIP instruction
  fetch alone costs that much: `espb_aot_runtime_module_call()` currently
  counts function imports and linearly searches exports by name on each call.
  That dispatch work dominates tiny functions. Resolve/cache the function
  index once per loaded module and benchmark the direct cached call path next.
- Xtensa i64 call live-through is 48.5% slower than JIT, versus 4.8% on C3.
  This deserves a separate audit of the Xtensa AOT call/GOT helper path.
- AOT code size is close to JIT: 1.3% larger on Xtensa and 1.2% smaller on C3.
- The most important Flash-capacity optimization is packing multiple small
  modules into shared 64-KiB XIP pages while retaining independent module
  replacement and crash-safe catalog updates.

## Reproduction

See `tests/aot_jit_bench/README.md`. The app intentionally erases only its
dedicated test `espb_aot` partition on the first boot. Do not use its test
partition table on a production device.

## 24 December 2026: packed-store follow-up

Both physical boards passed `tests/aot_store_test` and the ten-case AOT XIP benchmark after the 16-byte packing change. Serialized payloads occupied 5,514 bytes on Xtensa and 6,302 bytes on C3. Including 16-byte alignment gaps, the packed spans were 5,598 and 6,366 bytes respectively, starting at `0x4000`.

Compared with the previous 10 × 4-KiB sector-exclusive allocation (40,960 bytes), this reduces the occupied span by 86.3% on Xtensa and 84.5% on C3. The older 640-KiB figure in the 22 December baseline refers to the earlier 64-KiB-per-module XIP slot policy.

The per-object `flash_alloc_bytes` benchmark field remains the sector-rounded reclaim span; summing it is not a measurement of packed physical occupancy.
