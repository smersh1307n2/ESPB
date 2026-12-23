# ESPB AOT on Device — Архитектура и ABI v1

Документ фиксирует архитектуру **AOT on device** для `ESPB_WORK` (база аудита: `e2dbefc` / `1fbb734`).

## Главный принцип изоляции (zero overhead по умолчанию)

Существующие режимы **`Interpreter`**, **`JIT`** и **`Interpreter + JIT`** продолжают работать без изменений:

- При выключенных `ESPB_ENABLE_AOT` / `ESPB_ENABLE_AOT_GOT` в прошивку **не попадают**:
  - таблица GOT и её инициализация,
  - резервирование RAM под GOT в linker script,
  - загрузчик `ESPB_AOT` и код работы с `esp_partition_mmap`,
  - любые дополнительные инструкции или runtime-проверки в горячем пути JIT/интерпретатора.
- Вся функциональность AOT расширяется **только** при явном включении через `#define` / Kconfig (`ESPB_ENABLE_AOT`, `ESPB_ENABLE_AOT_GOT`).

---

## 1. Разделы Flash (4 MB) и выравнивание под MMU

По текущему `sdkconfig`:

- `CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y`
- `CONFIG_PARTITION_TABLE_SINGLE_APP=y` (нужен переход на custom `partitions.csv` **только** в AOT-конфигурации)
- **`CONFIG_MMU_PAGE_SIZE=0x10000` (64 KB)** — обязательное выравнивание `offset` и `size` раздела `ESPB_AOT` для `esp_partition_mmap(..., ESP_PARTITION_MMAP_INST, ...)`.

### Проект `partitions_aot_4mb.csv` (без OTA, максимум места под модули)

```csv
# Name,        Type, SubType,  Offset,   Size,     Flags
nvs,           data, nvs,      0x9000,   0x6000,
phy_init,      data, phy,      0xf000,   0x1000,
factory,       app,  factory,  0x10000,  0x180000,
espb_modules,  data, littlefs, 0x190000, 0x100000,
espb_aot,      data, 0x40,     0x290000, 0x170000,
```

| Раздел | Offset | Size | Назначение |
|---|---:|---:|---|
| `factory` | `0x010000` | `0x180000` (1.5 MB) | Прошивка (`esp32/both` ≈ `0xaa5a0` = ~681 KB, большой запас) |
| `espb_modules` | `0x190000` | `0x100000` (1.0 MB) | LittleFS с исходными `.espb` |
| `espb_aot` | `0x290000` | `0x170000` (1.44 MB) | Хранилище AOT (offset и size кратны `0x10000` = 64 KB) |

> Для конфигурации с OTA: `ota_0` (`0x10000`, `0x120000`), `ota_1` (`0x130000`, `0x120000`), `nvs` (`0x9000`, `0x4000`), `otadata` (`0xd000`, `0x2000`), `phy_init` (`0xf000`, `0x1000`), `espb_modules` (`0x250000`, `0x0b0000`), `espb_aot` (`0x300000`, `0x100000`, кратен 64 KB).

---

## 2. Исполнение AOT-кода: Вариант A (Flash XIP) и Вариант B (RAM fallback)

Текущий JIT вызывает скомпилированные функции напрямую через `body->jit_code`:

```c
typedef void (*JitFunc)(EspbInstance *instance, Value *v_regs);
((JitFunc)jit_code)(instance, v_regs);
```

Формат модуля в `espb_aot` делается **единым** для обоих вариантов:

- **Вариант A (основной — Flash XIP)**:
  - `esp_partition_mmap(part, module_offset, module_size, ESP_PARTITION_MMAP_INST, &map_ptr, &handle)`.
  - `module_offset` и `module_size` внутри `espb_aot` выровнены под 64 KB страницу MMU (или один общий mapping на весь активный пул модулей).
  - Внутри модуля literal pools выровнены по 4 байта (на Xtensa `L32R` из `IROM` разрешён).
  - **Критично**: во время исполнения кода из `espb_aot` нельзя выполнять erase/write в `espb_aot` (flash cache отключается на время записи).
- **Вариант B (fallback — загрузка в исполняемую RAM)**:
  - Чтение `Code Section` через `esp_partition_read()` в буфер `espb_exec_alloc(code_size)` + `xtensa_sync_code()` / `fence.i`.
  - Разница с Вариантом A ограничивается загрузчиком.

### Обязательная защита `espb_jit_cache.c`

Сейчас `espb_jit_cache_free()` и `espb_jit_cache_remove()` (`espb_jit_cache.c:79,160`) безусловно вызывают `heap_caps_free(jit_code)` (минуя `espb_exec_free()`). При включении `ESPB_ENABLE_AOT` необходимо отслеживать владение кодом (например, `uint8_t exec_owner` в `EspbJitCacheEntry` / `EspbFunctionBody`: `HEAP_EXEC` vs `AOT_XIP_MAPPED`), чтобы mapped-указатель из Flash никогда не передавался в `heap_caps_free()`.

---

## 3. Fixed-address Runtime GOT и последовательности вызовов

### Поправки к `GOT_BENCHMARK_RESULTS.md`

1. В `GOT_BENCHMARK_RESULTS.md` использован `movi a14, 0x3FFDC000`, но `0x3FFDC000` **не помещается в 12-битный `MOVI`** — на Xtensa нужен `L32R`.
2. Регистр **`a14` в `jit_xtensa_ssa.c` НЕ свободен** (используется как 5-й аргумент в 11 точках вызова helpers, включая `espb_jit_call_import_xt`, `espb_jit_alloca_ex`, `call_indirect*`, `jit_xtensa_cmp_i64_ordered`, `table_*`, `atomic_*`).
3. Выделение области через `CONFIG_ESP32_FIXED_STATIC_RAM_SIZE` недостаточно надёжно: для продакшена требуется **`SOC_RESERVE_MEMORY_REGION` / `NOLOAD`-секция в linker script с проверкой `ASSERT`**, подтверждённая против memory map `ESP-IDF v5.4` (WiFi/BT/ROM/heap) отдельно для **ESP32 (Xtensa)** и **ESP32-C3 (RISC-V)**.
4. **Опасные адреса в `GOT_BENCHMARK_RESULTS.md`** (подтверждено по реальным `.map` файлам `ESP-IDF v5.4.1`):
   - `0x3FFDC000` (ESP32) попадает в середину DRAM-кучи (`_heap_start=0x3ffb4e30.._heap_end=0x40000000`, `dram0_0_seg=0x3ffb0000..0x3ffdc200`);
   - `0x3FCD0000` (ESP32-C3) выходит **за пределы `dram0_0_seg` (`0x3fc80000..0x3fcce710`)** в область ROM data/stack!
5. Нельзя автоматически распространять адрес ESP32 на ESP32-S2/S3 или ESP32-C3 на другие RISC-V чипы.

### Проверенные кандидаты фиксированной GOT (`ESP-IDF v5.4.1`, `tests/aot_probe`)

| Таргет | `dram0_0_seg` (`.map`) | `ESPB_GOT_BASE_*` (512 B) | Статус QEMU (`8e39d95`, run `51058684434`) |
| --- | --- | --- | --- |
| **ESP32 (Xtensa)** | `0x3ffb0000..0x3ffdc200` (`_heap_end=0x40000000`) | **`0x3FFDFE00`** (`0x3FFDFE00..0x3FFE0000`, верхние 512 B SRAM2) | `in_dram=1 hit_static=0 hit_heap=0 heap_ok=1/1`, `RESULT=PASS` |
| **ESP32-C3 (RISC-V)** | `0x3fc80000..0x3fcce710` (`_data_start=0x3fc8c000`) | **`0x3FCCE000`** (`0x3FCCE000..0x3FCCE200`, ниже границы ROM `0x3fcce710`) | `in_dram=1 hit_static=0 hit_heap=0 heap_ok=1/1`, `RESULT=PASS` |

> **Примечание по BT/Wi-Fi**: если в продакшн-прошивке включается BT/BLE-контроллер на ESP32, диапазон SRAM2 (`0x3ffdfe00..0x3ffe0000`) нужно дополнительно перепроверить против резервирования памяти контроллера и закрепить через `NOLOAD`/`SOC_RESERVE_MEMORY_REGION` (на стенде проверено без BT/Wi-Fi).

### Практический нюанс XIP на Xtensa (найдено на `tests/aot_probe`)

- В ручном `.S`-коде на Xtensa директива `.long` перед `entry` в секции `.text.*` **без `.begin no-transform`** выносится ассемблером за пределы `[aot_stub_start, aot_stub_end)` (`off_helper=0`), из-за чего `l32r` после копирования во Flash XIP читает мусор перед `mmap_inst_ptr` (`LoadProhibited`).
- Использование `.begin no-transform` (или прямая запись байтов AOT-эмиттером с 4-байтным пулом внутри блока кода) гарантирует расположение `.Lgot_base` внутри модуля (`off_helper=4`, `stub_w0=0x3ffdfe00`).
- Подтверждённые результаты `esp_partition_mmap(..., ESP_PARTITION_MMAP_INST, ...)` с подменой `GOT[0]` в runtime без перезаписи Flash:
  - **ESP32**: `mmap_inst_ptr=0x400f0000`, `r0=83(83) r1=1072(1072) r2=148(148) r3=35(35) r4=120(120)` — **PASS**;
  - **ESP32-C3**: `mmap_inst_ptr=0x42030000`, `r0=83(83) r1=1072(1072) r2=148(148) r3=35(35) r4=120(120)` — **PASS**.

### Рекомендуемые последовательности вызова (0 занятых callee-saved GPR)

**ESP32 (Xtensa)** — один общий слот `ESPB_GOT_BASE_XTENSA` в literal pool:

```asm
l32r    a8, .Lgot_base        ; 3 B, PC-relative из локального 4B-выровненного пула
l32i    a8, a8, (idx * 4)     ; 3 B, смещение 0..1020 B (до 256 слотов)
callx8  a8                    ; 3 B
```

**ESP32-C3 (RISC-V)** — без пининга `s11`:

```asm
lui     t0, %hi(ESPB_GOT_BASE_RISCV)
lw      t0, %lo(ESPB_GOT_BASE_RISCV + idx * 4)(t0)  ; до 512 слотов в imm12
jalr    ra, t0
```

> Размер таблицы GOT ABI v1: **128 слотов × 4 B = 512 B** (108 занято, 20 в резерве). Оба варианта укладываются в одно смещение `l32i` / `lw`.

### Условная компиляция (zero overhead для обычного JIT)

```c
#if defined(ESPB_ENABLE_AOT_GOT) && ESPB_ENABLE_AOT_GOT
    /* Отдельный режим компиляции AOT: emit_call_helper_got(ctx, pool, slot_id) */
#else
    /* Обычный emit_call_helper(ctx, pool, helper_ptr) — без изменений */
#endif
```

При `ESPB_ENABLE_AOT_GOT=0` код, размер `.bin` и циклы выполнения для `Interpreter`, `JIT` и `Interpreter + JIT` не меняются.

---

## 4. Контракт `ESPB AOT ABI v1`

### 4.1. Проверка совместимости layout и ABI

Оба бэкенда (`jit_xtensa_ssa.c` и `jit_riscv.c`) обращаются напрямую по `offsetof()` к трём полям `EspbInstance`:

- `offsetof(EspbInstance, memory_data)`
- `offsetof(EspbInstance, globals_data)`
- `offsetof(EspbInstance, global_offsets)`

AOT-заголовок обязан проверять:

| Поле | Значение / смысл |
|---|---|
| `arch_id` | `1` = `esp32` (Xtensa), `2` = `esp32c3` (RV32IMC) |
| `aot_format_version` | `1` |
| `got_abi_version` | `1` |
| `got_entry_count` | Минимум требуемых слотов (<= `128`) |
| `got_base_addr` | Ожидаемый `ESPB_GOT_BASE_*` на момент компиляции |
| `instance_layout_hash` | Хэш/упаковка `sizeof(Value)`, `offsetof(EspbInstance, memory_data/globals_data/global_offsets)` |
| `flags` | `BIT0`: `internal_abi` exports, `BIT1`: XIP-ready (4B pools, no abs `L32R`), `BIT2`: `use_a15` leaf |

При несовпадении любого критичного поля модуль не запускается напрямую, а перекомпилируется из `espb_modules`.

### 4.2. Каноническая таблица слотов `ESPB GOT ABI v1` (append-only)

Вычислено по реальным `jit_xtensa_ssa.c` (**88** уникальных символов) и `jit_riscv.c` (**77** уникальных символов): **57 общих**, **31 только Xtensa**, **20 только RISC-V**, всего **108** занятых слотов (108..127 — резерв).

Существующие номера **никогда не перенумеровываются и не удаляются**; новые функции добавляются только в конец. Неиспользуемый на текущей архитектуре слот заполняется `NULL` (или trap-заглушкой с `abort()`/`ESP_LOGE`).

#### Общие слоты (`0..56`, обе архитектуры)

| ID | Символ |
|---:|---|
| 0 | `espb_heap_free` |
| 1 | `espb_heap_malloc` |
| 2 | `espb_heap_realloc` |
| 3 | `espb_jit_call_indirect` |
| 4 | `espb_jit_call_indirect_ptr` |
| 5 | `espb_jit_heap_calloc` |
| 6 | `espb_jit_ld_global` |
| 7 | `espb_jit_ld_global_addr` |
| 8 | `espb_jit_st_global` |
| 9 | `memcpy` |
| 10 | `memset` |
| 11 | `jit_helper_divs64` |
| 12 | `jit_helper_divu64` |
| 13 | `jit_helper_rems64` |
| 14 | `jit_helper_remu64` |
| 15 | `jit_helper_memory_init` |
| 16 | `jit_helper_data_drop` |
| 17 | `jit_helper_table_copy` |
| 18 | `jit_helper_table_fill` |
| 19 | `jit_helper_table_get` |
| 20 | `jit_helper_table_init` |
| 21 | `jit_helper_table_set` |
| 22 | `jit_helper_table_size` |
| 23 | `jit_helper_fadd_f32_bits` |
| 24 | `jit_helper_fsub_f32_bits` |
| 25 | `jit_helper_fmul_f32_bits` |
| 26 | `jit_helper_fdiv_f32_bits` |
| 27 | `jit_helper_fmin_f32_bits` |
| 28 | `jit_helper_fmax_f32_bits` |
| 29 | `jit_helper_fsqrt_f32_bits` |
| 30 | `jit_helper_fmin_f64_bits` |
| 31 | `jit_helper_fmax_f64_bits` |
| 32 | `jit_helper_fsqrt_f64_bits` |
| 33 | `jit_helper_fpromote_f32_to_f64_bits` |
| 34 | `jit_helper_fpround_f64_to_f32_bits` |
| 35 | `jit_helper_cmp_eq_f32` |
| 36 | `jit_helper_cmp_ne_f32` |
| 37 | `jit_helper_cmp_lt_f32` |
| 38 | `jit_helper_cmp_gt_f32` |
| 39 | `jit_helper_cmp_le_f32` |
| 40 | `jit_helper_cmp_ge_f32` |
| 41 | `jit_helper_cmp_eq_f64` |
| 42 | `jit_helper_cmp_ne_f64` |
| 43 | `jit_helper_cmp_lt_f64` |
| 44 | `jit_helper_cmp_gt_f64` |
| 45 | `jit_helper_cmp_le_f64` |
| 46 | `jit_helper_cmp_ge_f64` |
| 47 | `jit_helper_cvt_f64_i64` |
| 48 | `jit_helper_cvt_f64_u32` |
| 49 | `jit_helper_cvt_f64_u64` |
| 50 | `jit_helper_cvt_i32_f32_bits` |
| 51 | `jit_helper_cvt_i32_f64_bits` |
| 52 | `jit_helper_cvt_i64_f32_bits` |
| 53 | `jit_helper_cvt_i64_f64_bits` |
| 54 | `jit_helper_cvt_u32_f32_bits` |
| 55 | `jit_helper_cvt_u32_f64_bits` |
| 56 | `jit_helper_cvt_u64_f32_bits` |

#### Слоты Xtensa (`57..87`)

| ID | Символ |
|---:|---|
| 57 | `espb_jit_alloca_ex` |
| 58 | `espb_jit_call_import_xt` |
| 59 | `jit_call_espb_function_xtensa` |
| 60 | `jit_helper_fadd_f64_bits` |
| 61 | `jit_helper_fsub_f64_bits` |
| 62 | `jit_helper_fmul_f64_bits` |
| 63 | `jit_helper_fdiv_f64_bits` |
| 64 | `jit_helper_cvt_f32_i32_bits` |
| 65 | `jit_helper_cvt_f32_i64_bits` |
| 66 | `jit_helper_cvt_f32_u32_bits` |
| 67 | `jit_helper_cvt_f32_u64_bits` |
| 68 | `jit_helper_cvt_f64_i32_bits` |
| 69 | `jit_xtensa_cmp_i64_ordered` |
| 70 | `jit_xtensa_atomic_load_4` |
| 71 | `jit_xtensa_atomic_store_4` |
| 72 | `jit_xtensa_atomic_fetch_add_4` |
| 73 | `jit_xtensa_atomic_fetch_sub_4` |
| 74 | `jit_xtensa_atomic_fetch_and_4` |
| 75 | `jit_xtensa_atomic_fetch_or_4` |
| 76 | `jit_xtensa_atomic_fetch_xor_4` |
| 77 | `jit_xtensa_atomic_exchange_4` |
| 78 | `jit_xtensa_atomic_cmpxchg_4_val` |
| 79 | `jit_xtensa_atomic_load_8` |
| 80 | `jit_xtensa_atomic_store_8` |
| 81 | `jit_xtensa_atomic_fetch_add_8` |
| 82 | `jit_xtensa_atomic_fetch_sub_8` |
| 83 | `jit_xtensa_atomic_fetch_and_8` |
| 84 | `jit_xtensa_atomic_fetch_or_8` |
| 85 | `jit_xtensa_atomic_fetch_xor_8` |
| 86 | `jit_xtensa_atomic_exchange_8` |
| 87 | `jit_xtensa_atomic_cmpxchg_8_val` |

#### Слоты RISC-V (`88..107`)

| ID | Символ |
|---:|---|
| 88 | `espb_jit_alloca_ex_return_regs` |
| 89 | `espb_jit_call_import` |
| 90 | `jit_call_espb_function` |
| 91 | `jit_helper_add_f64` |
| 92 | `jit_helper_sub_f64` |
| 93 | `jit_helper_mul_f64` |
| 94 | `jit_helper_div_f64` |
| 95 | `jit_helper_cvt_f32_i32` |
| 96 | `jit_helper_cvt_f32_i64` |
| 97 | `jit_helper_cvt_f32_u32` |
| 98 | `jit_helper_cvt_f32_u64` |
| 99 | `jit_helper_cvt_f64_i32` |
| 100 | `jit_helper_cmp_lts_i64` |
| 101 | `jit_helper_cmp_ltu_i64` |
| 102 | `jit_helper_cmp_gt_i64` |
| 103 | `jit_helper_cmp_gtu_i64` |
| 104 | `jit_helper_cmp_le_i64` |
| 105 | `jit_helper_cmp_leu_i64` |
| 106 | `jit_helper_cmp_ge_i64` |
| 107 | `jit_helper_cmp_geu_i64` |

#### Резерв (`108..127`)

Зарезервированы под будущие helpers и межмодульный вызов (всего 128 × 4 B = 512 B).

---

## 5. Бинарный формат раздела `espb_aot`

Два каталога (`Catalog A` / `Catalog B`) в отдельных 4 KB erase-секторах обеспечивают атомарное обновление при потере питания.

```text
espb_aot partition (64 KB-aligned offset & size)
├── 0x0000: Superblock A (4 KB sector)
├── 0x1000: Superblock B (4 KB sector)
├── 0x2000: Catalog A    (4 KB sector)
├── 0x3000: Catalog B    (4 KB sector)
└── 0x10000: Module Pool (64 KB-aligned chunks for direct MMAP XIP)
```

### Основные структуры (little-endian, packed)

```c
#define ESPB_AOT_MAGIC_SB   0x544F4145u  /* "EAOT" */
#define ESPB_AOT_MAGIC_MOD  0x4D544F41u  /* "AOTM" */
#define ESPB_AOT_FMT_VER    1u
#define ESPB_AOT_GOT_VER    1u
#define ESPB_AOT_GOT_SLOTS  128u

typedef struct {
    uint32_t magic;            /* ESPB_AOT_MAGIC_SB */
    uint16_t format_version;   /* ESPB_AOT_FMT_VER */
    uint16_t active_catalog;   /* 0 = A, 1 = B */
    uint32_t generation;       /* монотонно растёт при commit */
    uint32_t catalog_crc32;
    uint32_t sb_crc32;
} EspbAotSuperblock;

typedef struct {
    uint32_t module_id;        /* хэш имени/пути или стабильный ID */
    uint32_t module_version;   /* версия или CRC32 исходного .espb */
    uint32_t data_offset;      /* смещение в espb_aot (кратное 64 KB для XIP) */
    uint32_t total_size;       /* полный размер объекта (код + метаданные) */
    uint32_t abi_version;      /* ESPB_AOT_GOT_VER */
    uint32_t instance_hash;    /* хэш layout EspbInstance/Value */
    uint32_t flags;
    uint32_t mod_crc32;
} EspbAotCatalogEntry;

typedef struct {
    uint32_t magic;            /* ESPB_AOT_MAGIC_MOD */
    uint16_t format_version;
    uint16_t arch_id;          /* 1=esp32, 2=esp32c3 */
    uint32_t got_abi_version;
    uint32_t got_base_addr;
    uint32_t instance_hash;
    uint32_t code_offset;      /* кратно 4 (для Xtensa L32R) */
    uint32_t code_size;
    uint32_t func_count;
    uint32_t func_table_off;
    uint32_t reloc_count;
    uint32_t reloc_table_off;
    uint32_t mod_crc32;
} EspbAotModuleHeader;

typedef struct {
    uint32_t local_func_idx;
    uint32_t entry_offset;          /* смещение body->jit_code от code_offset */
    uint32_t internal_entry_offset; /* UINT32_MAX, если нет internal_abi */
    uint32_t code_size;
    uint8_t  jit_internal_abi;
    uint8_t  jit_internal_i32_abi;
    uint8_t  jit_num_args;
    uint8_t  jit_max_reg_used;
    uint8_t  jit_call_zero_mask;
    uint8_t  jit_i32_high_clear_mask;
    uint16_t jit_ssa_frame_regs;
    uint8_t  jit_vreg_phys_lo[16];
    uint8_t  jit_vreg_phys_hi[16];
} EspbAotFuncDesc;
```

### Правило межфункциональных вызовов внутри модуля

Все функции одного AOT-модуля размещаются в **одном непрерывном блоке `Code Section`**:

- Внутримодульные `CALL8` (`emit_call_direct_entry`) остаются position-independent (диапазон ±512 KB).
- Если вызов выходит за ±512 KB (крайне редкий случай для огромного модуля), пишется запись в `reloc_table` (Вариант B правит пул при загрузке; Вариант A либо запрещает fallback >512 KB, либо использует offset-таблицу внутри модуля).
- Внешние helpers всегда вызываются через `ESPB_GOT_BASE + slot_id * 4` и не содержат ни одного адреса функции прошивки.

---

## 6. Порядок атомарного обновления модуля

1. Записать новый AOT-объект в неактивную область `Module Pool`.
2. Перечитать и сверить `mod_crc32`.
3. Подготовить неактивный каталог (`Catalog B`, если активен `A`), обновить `EspbAotCatalogEntry`, посчитать `catalog_crc32`.
4. Стереть и записать неактивный суперблок с `generation + 1`, `active_catalog = B`, `sb_crc32`.
5. При загрузке выбирается валидный суперблок с максимальным `generation`.

---

## 7. Минимальный план проверки (до изменения рабочего JIT)

1. ~~**Linker map check (ESP32 и ESP32-C3, ESP-IDF v5.4)**~~ — **проверено для базового конфига без BT/Wi-Fi**: `0x3FFDFE00` (ESP32), `0x3FCCE000` (ESP32-C3). Осталось перепроверить при включении BT/Wi-Fi и закрепить `NOLOAD` в linker script / `SOC_RESERVE_MEMORY_REGION` (с явной проверкой символа в `.map`).
2. ~~**XIP smoke-test в QEMU**~~ — **пройдено на обоих таргетах** (`tests/aot_probe`, commit `8e39d95`, run `51058684434`: `RESULT=PASS` на ESP32 и ESP32-C3, включая PC-relative вложенный вызов и runtime-подмену `GOT[0]`). Осталось прогнать тот же `tests/aot_probe` на физическом железе.
3. **Защита владения в `espb_jit_cache.c`** (под `#if ESPB_ENABLE_AOT`): не вызывать `heap_caps_free()` для XIP-указателей.
4. **Вертикальный срез**: 1 простой `.espb` → компиляция в AOT-режиме с `ESPB_ENABLE_AOT_GOT=1` → запись в `espb_aot` → перезагрузка → запуск через GOT → проверка результата.
5. **Сверка zero-overhead**: убедиться в CI, что при `ESPB_ENABLE_AOT=0` размеры `ESPB_Test.bin` для `interpreter`, `jit`, `both` совпадают с базой.


---

## 8. Упаковка Flash (store format v3) и согласованность XIP-кэша

- `ESPB_AOT_FMT_VER` поднят до `3`. Старые v2 суперблоки отклоняются по `format_version` и безопасно пересоздаются при следующей записи.
- Метаданные занимают четыре 4-КиБ сектора (`SB_A`, `SB_B`, `CAT_A`, `CAT_B`), поэтому `ESPB_AOT_OFF_POOL = 0x4000`.
- Гранулярность пула — 4-КиБ сектор стирания (`ESPB_AOT_STORE_ALLOC_ALIGN`), а не 64 КиБ. Модули упаковываются в общие 64-КиБ физические страницы Flash. Для 10 модулей бенчмарка (~0.6 КиБ каждый) выделяется 40 КиБ вместо 640 КиБ — уменьшение в 16 раз.
- Power-fail safety сохраняется: сначала выбирается диапазон 4-КиБ секторов, не пересекающийся с активным каталогом, стирается **только этот диапазон**, пишется и проверяется CRC32 объекта, и лишь затем выполняется A/B коммит каталога и суперблока. Незавершённые сиротские сектора не отражены в каталоге и переиспользуются следующими записями.
- `esp_partition_mmap` вызывается с округленным вниз `map_offset` (64 КиБ) и диапазоном, покрывающим объект, а указатель на объект корректируется на `page_delta`.
- Внутренний `s_page_maps` (refcount) решает проблему `spi_flash_mmap` с невладеющими handle (`list_num=0`): модуль никогда не снимает общий MMU-маппинг, пока его использует соседний модуль. Слот `page_map_slot` хранится в `EspbAotModuleHandle`.
- Исправлено потерянное поле `jit_compact_call_frame` в AOT-дескрипторе и загрузчике; компактные функции XIP теперь вызываются так же быстро, как RAM JIT (без полного кадра `execute_jit_code`).
- Важное аппаратное правило: перед стиранием/записью секторов страницы необходимо размонтировать активные XIP-маппинги этой страницы (через `espb_aot_unload_module`). Испытано на QEMU ESP32 и ESP32-C3: перезапись сектора при активном XIP-маппинге соседа на той же странице приводит к чтению устаревших `0xFFFFFFFF` через инструкционный путь даже при корректном `esp_partition_read`.
