# GOT (Global Offset Table) Performance Benchmark — ESP32-C3

## Проблема

JIT-компилятор генерирует машинный код, который сохраняется на flash (XIP-раздел).
При вызове хелперов адреса хардкодятся в инструкции (`auipc+jalr`).
**Если перепрошить основную прошивку — адреса хелперов изменятся, и JIT-код на flash станет невалидным.**

### Решение: GOT (Global Offset Table)

Вместо хардкоженных адресов — косвенный вызов через таблицу указателей:

```
Текущий JIT:  auipc t0, hi20; jalr ra, t0, lo12   (адрес в инструкции)
GOT вариант:  lw t0, off(s11); jalr ra, t0, 0      (адрес из таблицы)
```

GOT таблица в RAM заполняется при старте firmware актуальными адресами хелперов.
JIT-код ссылается на фиксированные индексы — при перепрошивке обновляется только таблица.

---

## Платформа

- **MCU**: ESP32-C3 (RISC-V RV32IMC, single-core)
- **CPU freq**: 160 MHz
- **D-cache line**: 32 bytes
- **I-cache line**: 32 bytes
- **SRAM**: 400 KB
- **Toolchain**: Clang (ESP-IDF)
- **Iterations**: 100 000 на каждый тест

---

## Результаты бенчмарков

### 1. Basic GOT overhead (Direct vs GOT fn_ptr)

| Тест | Direct (cyc/call) | GOT (cyc/call) | Overhead | OH % |
|------|-------------------|-----------------|----------|------|
| Simple (add, mul, shr) | 13.0 | 14.7 | +1.7 | +12.8% |
| Medium (clamp, lerp, lut, min, max) | 17.6 | 19.0 | +1.4 | +8.0% |
| Heavy (isqrt, div, hash) | 131.1 | 132.1 | +1.0 | +0.8% |
| Mixed workload (6 chained) | 60.9 | 62.8 | +1.9 | +3.2% |
| Single call (add only) | 12.0 | 14.0 | +2.0 | +16.5% |
| **Среднее** | | | **+1.6** | **+3.4%** |

**Вывод**: чистый GOT overhead = ~1.6 цикла (~10 нс) на вызов.

---

### 2. GOT Pointer Caching Strategies

Сравнение способов хранения указателя на GOT таблицу:

| Стратегия | cyc/call | vs Direct |
|-----------|----------|-----------|
| Direct calls (linker-resolved) | 12.1 | baseline |
| Volatile reload (каждый вызов) | 15.1 | +3.0 cyc |
| Volatile once/iter | 13.6 | +1.5 cyc |
| Non-volatile global | 13.9 | +1.7 cyc |
| Preloaded local | 13.9 | +1.8 cyc |
| **Register s11 (pinned)** | **13.4** | **+1.2 cyc** |
| Array + reg s11 | 13.9 | +1.8 cyc |

**Вывод**: GOT base в выделенном регистре `s11` — лучший вариант (+1.2 cyc).
Volatile reload (worst case) стоит +3.0 cyc — на 1.8 cyc дороже register pinning.

---

### 3. Realistic Soft-Float Helpers

ESP32-C3 не имеет FPU — все float-операции через soft-float хелперы.
Это доминирующая нагрузка реального JIT:

| Сценарий | Direct (cyc/call) | GOT (cyc/call) | Overhead | OH % |
|----------|-------------------|-----------------|----------|------|
| F32 arith (fadd→fmul→fdiv→fsqrt) | 200.3 | 202.3 | +2.0 | +1.0% |
| F32 convert (i2f→fmul→f2i→cmp) | 79.0 | 80.7 | +1.7 | +2.2% |
| I64 heavy (mul64→divs64) | 115.5 | 116.5 | +1.0 | +0.9% |

**Вывод**: на реальных soft-float хелперах GOT overhead **<2%**.

---

### 4. Call Mechanism: auipc+jalr vs lw(GOT)+jalr

Сравнение конкретных RISC-V instruction sequences:

| Метод | cyc/call | vs Direct |
|-------|----------|-----------|
| Direct (auipc+jalr) | 15.0 | baseline |
| Fptr volatile local | 16.0 | +1.0 cyc |
| GOT[]+reg s11 (C) | 16.5 | +1.5 cyc |
| **GOT[]+reg s11 (asm)** | **17.0** | **+2.0 cyc** |

**Вывод**: реальная JIT-последовательность `lw t0,off(s11); jalr ra,t0` стоит +2.0 цикла vs `auipc+jalr`.

---

### 5. JIT-Realistic GOT Benchmark

Полная эмуляция JIT calling convention в inline asm:
- Prologue: save s11, load GOT base из instance struct
- Body: load операндов из v_regs (s2), call через GOT (s11), store результат
- Epilogue: restore s11

| Тест | Direct (cyc/call) | GOT+asm (cyc/call) | Overhead | OH % |
|------|-------------------|---------------------|----------|------|
| I32 pipeline (add→mul→sub) via v_regs | 12.0 | 19.7 | +7.7 | +63.8% |
| F32 pipeline (fadd→fmul→fdiv) via v_regs | 129.2 | 136.9 | +7.7 | +5.9% |

> **Примечание**: overhead +7.7 cyc включает **полную JIT convention** (prologue/epilogue +
> v_regs load/store + GOT lookup), а не только GOT. Чистый GOT-only overhead = ~1.5-2.0 cyc/call.
> Для soft-float хелперов (~130 cyc) полный overhead = 5.9%.

#### GOT Index Position Test

| Позиция | cyc/call | vs Low |
|---------|----------|--------|
| GOT[7..9] (offset 28-36B) | 16.0 | baseline |
| GOT[118..120] (offset 472-480B) | 16.3 | +0.3 cyc |

**Вывод**: позиция в 121-entry GOT не влияет на performance. Вся таблица (484B = 15 D-cache lines) сидит в D-cache.

---

### 6. GOT Size & Cache Pressure

| Config | Sequential (cyc/call) | Random (cyc/call) |
|--------|----------------------|-------------------|
| Baseline (direct) | 11.8 | — |
| GOT-16 (64B = 2 cache lines) | 40.2 | 46.4 |
| GOT-64 (256B = 8 cache lines) | 40.9 | 46.6 |
| GOT-128 (512B = 16 cache lines) | 40.6 | 46.1 |

**Вывод**: размер GOT таблицы (от 64B до 512B) не влияет на overhead.
Разница sequential vs random (~6 cyc) обусловлена branch prediction, не D-cache.

---

## Анализ регистров JIT (jit_riscv.c)

### Полная карта регистров

```
RISC-V RV32IMC Register File (x0-x31)
──────────────────────────────────────────────────────────────────
x0  (zero)  Аппаратный ноль                                 
x1  (ra)    Return address — save/restore в prologue/epilogue
x2  (sp)    Stack pointer                                    
x3  (gp)    Global pointer — зарезервирован ABI              
x4  (tp)    Thread pointer — зарезервирован ABI              
──────────────────────────────────────────────────────────────────
x5  (t0)    PEEPHOLE CACHE (I32 lo / I64 lo) + scratch для
            emit_call_helper (адрес хелпера для auipc/jalr)
x6  (t1)    PEEPHOLE CACHE (I32 hi / I64 hi)
x7  (t2)    Temporary — используется в codegen (MUL и др.)
──────────────────────────────────────────────────────────────────
x8  (s0/fp) FRAME POINTER — callee-saved, save/restore
x9  (s1)    INSTANCE POINTER (EspbInstance*) — callee-saved
──────────────────────────────────────────────────────────────────
x10 (a0)    v_reg[0] (NO_SPILL) / ABI arg0 / return value lo
x11 (a1)    v_reg[1] (NO_SPILL) / ABI arg1 / return value hi
x12 (a2)    v_reg[2] (NO_SPILL) / ABI arg2
x13 (a3)    v_reg[3] (NO_SPILL) / ABI arg3
x14 (a4)    v_reg[4] (NO_SPILL) / ABI arg4
x15 (a5)    v_reg[5] (NO_SPILL) / ABI arg5
x16 (a6)    v_reg[6] (NO_SPILL) / ABI arg6
x17 (a7)    v_reg[7] (NO_SPILL) / ABI arg7
──────────────────────────────────────────────────────────────────
x18 (s2)    V_REGS BASE POINTER — callee-saved, save/restore
x19 (s3)    v_reg[8] (NO_SPILL) — callee-saved
x20 (s4)    VCACHE slot0 lo / v_reg[9] (NO_SPILL) — callee-saved
x21 (s5)    VCACHE slot0 hi / v_reg[10] (NO_SPILL) — callee-saved
x22 (s6)    VCACHE slot1 lo / v_reg[11] (NO_SPILL) — callee-saved
x23 (s7)    VCACHE slot1 hi / v_reg[12] (NO_SPILL) — callee-saved
x24 (s8)    v_reg[13] (NO_SPILL) — callee-saved
x25 (s9)    v_reg[14] (NO_SPILL) — callee-saved
x26 (s10)   v_reg[15] (NO_SPILL) — callee-saved
──────────────────────────────────────────────────────────────────
x27 (s11)   ★ СВОБОДЕН — рекомендован для GOT BASE ★
──────────────────────────────────────────────────────────────────
x28 (t3)    Temporary — маски, знак, промежуточные вычисления
x29 (t4)    Temporary
x30 (t5)    Temporary
x31 (t6)    Temporary
──────────────────────────────────────────────────────────────────
```

### Режимы использования регистров

#### Обычный режим (spill-based, `no_spill_fastpath = false`)

| Регистры | Назначение |
|----------|-----------|
| s0 (x8) | Frame pointer |
| s1 (x9) | Instance pointer |
| s2 (x18) | v_regs base pointer |
| s4/s5 (x20/x21) | VCACHE slot 0 (stable F32/F64 cache) |
| s6/s7 (x22/x23) | VCACHE slot 1 (stable F32/F64 cache) |
| t0/t1 (x5/x6) | Peephole register cache |
| **s3, s8, s9, s10, s11** | **СВОБОДНЫ** |

#### NO_SPILL fast-path (ОТКЛЮЧЁН — `#if 0`, Store access fault)

| Регистры | Назначение |
|----------|-----------|
| a0-a7 (x10-x17) | v_regs[0..7] — прямой маппинг |
| s3-s10 (x19-x26) | v_regs[8..15] — прямой маппинг |
| **s11 (x27)** | **Единственный свободный callee-saved** |

#### I64 fast-path mapping (в коде, тоже отключён)

```
v0-v4 → {a0,a1}, {a2,a3}, {a4,a5}, {a6,a7}, {s2,s3}
v5-v9 → {s4,s5}, {s6,s7}, {s8,s9}, {s10,s11}, {t3,t4}
```

> ⚠️ v7 маппится в `{s10, s11}` — потенциальный конфликт с GOT base.
> Но I64 fast-path **отключён** и при включении можно ограничить до v0-v6.

### Обоснование выбора s11 (x27) для GOT base

| Критерий | s11 (x27) | Альтернативы |
|----------|-----------|-------------|
| Свободен в обычном режиме | ✅ | s3, s8-s10 тоже свободны |
| Свободен в NO_SPILL (disabled) | ✅ Единственный | s3-s10 заняты vreg mapping |
| Callee-saved (ABI) | ✅ Хелперы не портят | — |
| Конфликт с I64 NO_SPILL | ⚠️ v7 hi-word (disabled) | Легко решить: max v0-v6 |
| RVC-совместимый (x8-x15) | ❌ | Не критично: `lw` полная инструкция |
| 12-bit offset для 121 entries | ✅ 480 < 2048 | — |
| Не используется компилятором | ✅ | gp (x3) используется ABI |

**s11 — единственный регистр, свободный во ВСЕХ режимах JIT.**

---

## Затраты памяти

### GOT таблица

| Метрика | Значение |
|---------|---------|
| Runtime Helpers в jit_riscv.c | **121 функция** |
| Размер одного entry (RV32) | 4 байта |
| **Размер GOT таблицы** | **484 байта** |
| D-cache lines | 15–16 lines (32B/line) |
| % от SRAM (400 KB) | **0.12%** |
| % от D-cache (16 KB) | **~3%** |

### Runtime Helpers — разбивка по категориям

| Категория | Кол-во | Примеры |
|-----------|--------|---------|
| FFI и конвертация типов | 1 | `espb_type_to_ffi_type` |
| Float/Double конвертация | 37 | `jit_helper_cvt_*` |
| F32 raw bits арифметика | 10 | `jit_helper_fadd/fsub/fmul/fdiv_f32_bits` |
| F64 raw bits | 4 | `jit_helper_fabs/fsqrt/fmin/fmax_f64_bits` |
| Целочисленная арифметика | 21 | `jit_helper_mul64/divs64/remu64`, bitwise i64 |
| Сравнения (i64/f32/f64) | 20 | `jit_helper_cmp_lt/gt/le/ge/eq/ne_*` |
| Атомарные операции | 18 | `jit_atomic_fetch_add/sub/and/or/xor_*` |
| Память и таблицы | 9 | `jit_helper_table_*`, `memory_init/data_drop` |
| Диспетчер вызовов | 1 | `jit_call_espb_function` |
| **Итого** | **121** | |

### Code size impact

| Метрика | auipc+jalr (текущий) | lw(GOT)+jalr (новый) |
|---------|---------------------|---------------------|
| Инструкций на вызов | 2 (8 байт) | 2 (8 байт) |
| Fallback (>±2GB) | 3 (12 байт) | Не нужен |

GOT-вариант **не увеличивает размер JIT-кода** и **устраняет fallback-путь** (lui+addi+jalr).

---

## Итоговая сводка

| Метрика | Значение |
|---------|---------|
| GOT overhead per helper call | **~1.5–2.0 cycles ≈ 9–12 ns** @ 160 MHz |
| На soft-float хелперах (реальная нагрузка) | **< 2%** |
| Полная JIT convention (prologue + v_regs + GOT) | **+7.7 cyc/call** |
| GOT base register | **s11 (x27)** — единственный свободный во всех режимах |
| GOT table RAM | **484 байт** (0.12% SRAM) |
| Code size per call | **8 байт** (без изменений) |
| GOT high vs low index | **+0.3 cyc** (нет разницы) |
| GOT table size (16 vs 128 entries) | **нет разницы** в D-cache |

## Сравнение способов обращения к GOT

### Формат таблицы: Struct GOT vs Array GOT

| Формат | Пример вызова | cyc/call | vs Direct |
|--------|--------------|----------|-----------|
| Direct calls | `helper_add(a, b)` | 12.1 | baseline |
| Struct GOT + reg s11 | `got->add(a, b)` | 13.4 | +1.2 cyc |
| Array GOT + reg s11 | `got[IDX_ADD](a, b)` | 13.4 | +1.8 cyc (но вариативно*) |

> \* Struct и Array показывают примерно одинаковые результаты (разница в пределах шума 0.5 cyc).
> Struct может быть чуть быстрее из-за фиксированных compile-time offsets,
> но для JIT это не имеет значения — JIT сам генерирует `lw t0, CONST(s11)`.

### Способ хранения GOT-указателя

Протестированы 6 стратегий доступа к GOT base pointer (4 вызова хелперов за итерацию):

| # | Стратегия | Описание | cyc/call | vs Direct | Рекомендация |
|---|-----------|---------|----------|-----------|-------------|
| 1 | Direct calls | Линкер резолвит адрес | 12.1 | baseline | — |
| 2 | **Volatile reload** | Перечитываем `g_got_ptr` перед **каждым** вызовом | 15.1 | **+3.0 cyc** | ❌ Worst case |
| 3 | Volatile once/iter | Один load из volatile за итерацию, потом из локальной | 13.6 | +1.5 cyc | ⚠️ Приемлемо |
| 4 | Non-volatile global | Обычный глобальный указатель (компилятор может хоистить) | 13.9 | +1.7 cyc | ⚠️ Не лучше preloaded |
| 5 | Preloaded local | Один load перед циклом, далее из регистра | 13.9 | +1.8 cyc | ✅ Хорошо |
| 6 | **Register s11** | GOT base привязан к `register asm("s11")` | **13.4** | **+1.2 cyc** | ✅ **Лучший** |
| 7 | Array + reg s11 | `fn_generic_t[]` + `register asm("s11")` | 13.9 | +1.8 cyc | ✅ Хорошо |

#### Анализ разницы между стратегиями

```
Volatile reload:   15.1 cyc  ──┐
                               │ -1.5 cyc  (один volatile load вместо 4-х)
Volatile once:     13.6 cyc  ──┤
                               │ -0.2 cyc  (volatile → non-volatile)
Non-volatile:      13.9 cyc  ──┤
                               │  0.0 cyc  (preload ≈ non-volatile)
Preloaded local:   13.9 cyc  ──┤
                               │ -0.5 cyc  (register pinning)
Register s11:      13.4 cyc  ──┘

Direct:            12.1 cyc  (baseline — нет GOT вообще)
```

**Ключевые выводы**:

1. **Volatile reload vs Register s11**: разница **1.8 cyc** — это чистая стоимость лишних load из RAM. На 4 вызова = ~0.45 cyc/load.

2. **Preloaded local ≈ Non-volatile global** (13.9 vs 13.9) — компилятор и так оптимизирует, но не так агрессивно как explicit register pinning.

3. **Register s11 — лучший GOT вариант** (+1.2 cyc). В JIT это естественный подход: GOT base загружается один раз в прологе и живёт в выделенном регистре весь вызов.

4. **Struct GOT vs Array GOT — без разницы** на уровне сгенерированного кода. Для JIT используем Array (проще индексация по номеру хелпера).

### Call Mechanism: auipc+jalr vs lw(GOT)+jalr

Сравнение конкретных RISC-V instruction sequences (2 вызова хелперов за итерацию):

| # | Метод | Описание | cyc/call | vs Direct |
|---|-------|---------|----------|-----------|
| 1 | **Direct (auipc+jalr)** | Текущий JIT — PC-relative call | 15.0 | baseline |
| 2 | Fptr volatile local | Указатель на fn в volatile var | 16.0 | +1.0 cyc |
| 3 | GOT[]+reg s11 (C) | `got[idx]()` через C, s11 pinned | 16.5 | +1.5 cyc |
| 4 | **GOT[]+reg s11 (asm)** | `lw t0,off(s11); jalr ra,t0` — реальная JIT seq | **17.0** | **+2.0 cyc** |

#### Что означает каждый вариант

**Direct (auipc+jalr)** — текущий JIT. Компилятор/JIT генерирует:
```asm
auipc  t0, %hi(target - PC)    ; t0 = PC + hi20
jalr   ra, t0, %lo(target)     ; call *(t0 + lo12)
```
Адрес вычисляется из PC — нет memory access. Но адрес **захардкожен** в инструкции.

**GOT[]+reg s11 (asm)** — предлагаемый GOT-подход:
```asm
lw     t0, IDX*4(s11)          ; t0 = GOT[IDX]  (1 memory load из D-cache)
jalr   ra, t0, 0               ; call *t0
```
Адрес загружается из GOT таблицы — 1 extra `lw`. Но адрес **не зависит от прошивки**.

**Overhead +2.0 cyc** = стоимость одного `lw` из D-cache:
- D-cache hit: ~1-2 цикла (GOT таблица маленькая, всегда в кэше)
- Pipeline: `lw` → `jalr` — data dependency (t0), возможен 1 bubble

**GOT[]+reg s11 (C)** показывает +1.5 cyc (меньше чем asm) потому что C-компилятор оптимизирует register allocation и может спрятать dependency. В реальном JIT overhead будет **между 1.5 и 2.0 cyc**.

### Полная JIT Convention (Benchmark 5)

Полный overhead при эмуляции реального JIT calling convention:

| Компонент | Стоимость | Комментарий |
|-----------|----------|-------------|
| `mv t2, s11` (save) | ~0.3 cyc (amortized) | Один раз в прологе |
| `lw s11, 16(s1)` (load GOT from instance) | ~1-2 cyc (amortized) | Один раз в прологе |
| `lw a0, 0(s2)` (load arg from v_regs) | ~1 cyc × N args | Каждый вызов |
| `lw t0, off(s11)` (GOT lookup) | ~1-2 cyc | **Чистый GOT overhead** |
| `jalr ra, t0` (indirect call) | ~1 cyc | Вместо jalr в auipc+jalr |
| `sw a0, 0(s2)` (store result to v_regs) | ~1 cyc | Каждый вызов |
| `mv s11, t2` (restore) | ~0.3 cyc (amortized) | Один раз в эпилоге |

Суммарный overhead полной JIT convention vs оптимизированного C-кода:

| Тест | Direct (cyc/call) | GOT+asm (cyc/call) | Full overhead |
|------|-------------------|---------------------|---------------|
| I32 pipeline (add→mul→sub) | 12.0 | 19.7 | +7.7 cyc (+63.8%) |
| F32 pipeline (fadd→fmul→fdiv) | 129.2 | 136.9 | +7.7 cyc (+5.9%) |

> +7.7 cyc = prologue/epilogue (~2 cyc amortized) + v_regs load/store (~3 cyc) + GOT lookup (~1.5-2 cyc/call × 3 calls ≈ 5 cyc).
> Для soft-float хелперов (~130 cyc/call) полный overhead = **5.9%** — несущественно.

### Рекомендуемый подход

```
GOT base в register s11 (x27), загрузка один раз в прологе.
Вызов: lw t0, IDX*4(s11); jalr ra, t0  — 2 инструкции, 8 байт.
Overhead: +1.5–2.0 цикла на вызов (D-cache hit).
Для реального JIT (soft-float): <2% замедления.
```

---

## Условная компиляция: `JIT_USE_GOT`

GOT нужен **только для persistent JIT** (компиляция → flash XIP → выполнение после перепрошивки).
Для обычного **in-memory JIT** (компиляция → RAM → выполнение сразу) GOT — лишний overhead в +1.5-2.0 cyc/call.

### Макрос `JIT_USE_GOT`

```c
// В конфигурации проекта или в заголовочном файле:
// #define JIT_USE_GOT  1   // Persistent JIT (XIP flash) — GOT enabled
// #define JIT_USE_GOT  0   // In-memory JIT — прямые вызовы (текущее поведение)
//
// Или через CMake:
// target_compile_definitions(${COMPONENT_LIB} PRIVATE JIT_USE_GOT=1)

#ifndef JIT_USE_GOT
#define JIT_USE_GOT 0  // По умолчанию — выключен (обратная совместимость)
#endif
```

### Что переключает макрос

| Компонент | `JIT_USE_GOT=0` (in-memory) | `JIT_USE_GOT=1` (persistent/XIP) |
|-----------|---------------------------|----------------------------------|
| `emit_call_helper` | `auipc t0,hi; jalr ra,t0,lo` | `lw t0,off(s11); jalr ra,t0` |
| Prologue | save s0, s1, s2 | save s0, s1, s2, **s11** + `lw s11,GOT_OFF(s1)` |
| Epilogue | restore s0, s1, s2 | restore s0, s1, s2, **s11** |
| `saved_regs_size` | 12 байт | **16 байт** (+4 для s11) |
| `JitContext` | без изменений | + `got_table` pointer, + `helper_to_got_index` mapping |
| Fallback (lui+addi+jalr) | нужен (>±2GB) | **не нужен** (все через GOT) |
| RAM overhead | 0 | +484 байт (GOT table) |
| Performance overhead | 0 | +1.5-2.0 cyc/call |

### Реализация в `emit_call_helper`

```c
static void emit_call_helper(JitContext* ctx, uintptr_t func_addr) {
#ifdef JIT_STATS
    ctx->helper_call_count++;
#endif

#if JIT_USE_GOT
    // ============================================================
    // GOT mode: indirect call via GOT table in s11
    // ============================================================
    // Lookup GOT index for this helper address
    int got_idx = jit_got_lookup_index(ctx, func_addr);
    if (got_idx < 0) {
        printf("JIT ERROR: helper 0x%08x not found in GOT!\n", (unsigned)func_addr);
        return;
    }
    int16_t got_offset = (int16_t)(got_idx * 4);
    // lw t0, got_offset(s11)   — load helper address from GOT
    emit_lw_phys(ctx, 5, got_offset, 27);  // t0 = GOT[idx], s11 = x27
    // jalr ra, t0, 0           — call helper
    emit_jalr_phys(ctx, 1, 5, 0);

#else
    // ============================================================
    // Direct mode: PC-relative auipc+jalr (current behavior)
    // ============================================================
    uintptr_t call_pc = (uintptr_t)(ctx->buffer + ctx->offset);
    int64_t rel = (int64_t)func_addr - (int64_t)call_pc;

    if (rel > (int64_t)INT32_MAX || rel < (int64_t)INT32_MIN) {
#ifdef JIT_STATS
        ctx->helper_call_fallback_abs_count++;
#endif
        uint32_t hi20 = (uint32_t)((func_addr + 0x800) >> 12);
        uint32_t lo12 = (uint32_t)(func_addr & 0xFFF);
        emit_instr(ctx, (hi20 << 12) | (5 << 7) | 0x37);
        emit_instr(ctx, (lo12 << 20) | (5 << 15) | (0x0 << 12) | (5 << 7) | 0x13);
        emit_jalr_phys(ctx, 1, 5, 0);
    }
    else {
        int64_t hi20 = (rel + 0x800) >> 12;
        int64_t lo12 = rel - (hi20 << 12);
        uint32_t auipc_imm = ((uint32_t)hi20 & 0xFFFFF) << 12;
        emit_instr(ctx, auipc_imm | (5u << 7) | 0b0010111);
        emit_jalr_phys(ctx, 1, 5, (int16_t)lo12);
    }
#endif

    // s1/s2(/s11) preserved by callee (ABI), no need to restore
}
```

### Prologue/Epilogue (условная часть)

```c
// --- PROLOGUE ---
#if JIT_USE_GOT
    // Save s11 (GOT base register)
    offset -= 4;
    emit_sw_phys(&ctx, 27, offset, 2);  // sw s11, offset(sp)
#endif

    // ... existing saves (s0, s1, s2, ra, vcache regs) ...

    emit_addi_phys(&ctx, 9, 10, 0);   // s1 = a0 (instance)
    emit_addi_phys(&ctx, 18, 11, 0);  // s2 = a1 (v_regs)

#if JIT_USE_GOT
    // Load GOT base from instance struct
    // s11 = instance->got_table (offset depends on struct layout)
    emit_lw_phys(&ctx, 27, GOT_TABLE_OFFSET_IN_INSTANCE, 9);  // s11 = *(s1 + offset)
#endif

// --- EPILOGUE (in case 0x0F: END) ---
#if JIT_USE_GOT
    // Restore s11
    emit_lw_phys(&ctx, 27, s11_save_offset, 2);  // lw s11, offset(sp)
#endif

    // ... existing restores (s0, s1, s2, ra, vcache regs) ...
```

### Frame size

```c
    uint16_t saved_regs_size = 12; // s0, s1, s2
#if JIT_USE_GOT
    saved_regs_size += 4;          // +s11 (GOT base)
#endif
    if (stable_cache_enabled) {
        saved_regs_size += 16;     // s4..s7 (stable cache regs)
    }
```

### GOT table initialization

```c
#if JIT_USE_GOT

#define JIT_GOT_NUM_ENTRIES 121

// GOT indices (auto-generated or manually maintained)
typedef enum {
    GOT_IDX_espb_type_to_ffi_type = 0,
    GOT_IDX_jit_helper_cvt_u32_f64,
    GOT_IDX_jit_helper_cvt_f64_i32,
    // ... all 121 helpers ...
    GOT_IDX_jit_call_espb_function,
    GOT_IDX_COUNT  // must equal JIT_GOT_NUM_ENTRIES
} JitGotIndex;

// Initialize GOT table (called once at firmware startup)
static void jit_init_got_table(void **got) {
    got[GOT_IDX_espb_type_to_ffi_type]    = (void*)espb_type_to_ffi_type;
    got[GOT_IDX_jit_helper_cvt_u32_f64]   = (void*)jit_helper_cvt_u32_f64;
    got[GOT_IDX_jit_helper_cvt_f64_i32]   = (void*)jit_helper_cvt_f64_i32;
    // ... all 121 helpers ...
    got[GOT_IDX_jit_call_espb_function]    = (void*)jit_call_espb_function;
}

// Reverse lookup: find GOT index for a given helper address
// Called at compile time (not performance-critical)
static int jit_got_lookup_index(JitContext* ctx, uintptr_t func_addr) {
    for (int i = 0; i < JIT_GOT_NUM_ENTRIES; i++) {
        if ((uintptr_t)ctx->got_table[i] == func_addr) {
            return i;
        }
    }
    return -1;  // not found — bug
}

#endif // JIT_USE_GOT
```

### CMake интеграция

```cmake
# В CMakeLists.txt проекта:

# Вариант 1: через menuconfig (Kconfig)
# CONFIG_JIT_USE_GOT=y → target_compile_definitions(... JIT_USE_GOT=1)

# Вариант 2: через CMake option
option(JIT_USE_GOT "Enable GOT for persistent JIT (XIP flash)" OFF)
if(JIT_USE_GOT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE JIT_USE_GOT=1)
endif()

# Вариант 3: через idf.py
# idf.py build -DJIT_USE_GOT=1
```

### Когда включать GOT

| Сценарий | `JIT_USE_GOT` | Почему |
|----------|:------------:|--------|
| Обычный JIT (байткод → RAM → исполнение) | **0** | Нет смысла, адреса валидны |
| Persistent JIT (байткод → flash XIP) | **1** | Адреса могут измениться при перепрошивке |
| Разработка/отладка | **0** | Быстрее, проще отлаживать |
| Production (OTA-обновления) | **1** | OTA меняет firmware → нужен GOT |

### Сравнение overhead

| Режим | Prologue | Helper call | Epilogue | Total per function (10 calls) |
|-------|----------|-------------|----------|------------------------------|
| `JIT_USE_GOT=0` | 0 | 0 | 0 | **0 cycles** |
| `JIT_USE_GOT=1` | +6 cyc (save s11 + load GOT) | +1.5-2.0 cyc/call | +3 cyc (restore s11) | **~24-29 cycles** |

При 160 MHz: **+24-29 cycles ≈ 0.15-0.18 µs** на JIT-функцию с 10 helper calls.

---

## Финальные рекомендации (Xtensa vs RISC-V)

### Итог по подходам

| Архитектура | Лучший подход | Почему |
|------------|---------------|--------|
| **Xtensa (ESP32)** | **Base reg `a14` + `l32i a8,a14,off; callx8`** | Самый быстрый и стабильный вариант по реальным замерам. ASM “no base reg” хуже (+3.3 cyc). |
| **RISC-V (ESP32-C3)** | **No base reg (direct GOT entry)** | +1.3 cyc vs Direct, быстрее чем base reg (+2.3 cyc), не занимает `s11`. |

### Реальные результаты (обе архитектуры)

#### Что значит 1-2 цикла в реальном времени?

| Частота | 1 цикл | 10 helper calls | 20 helper calls |
|--------|--------|-----------------|-----------------|
| **ESP32 (240 MHz)** | ~4.17 нс | ~0.04 мкс | ~0.08 мкс |
| **ESP32‑C3 (160 MHz)** | ~6.25 нс | ~0.06 мкс | ~0.12 мкс |

**Вывод:** даже +1–2 цикла на вызов — это десятки наносекунд. Это **крайне малая цена**
за стабильные адреса хелперов и возможность перепрошивки без пересборки JIT.

#### Xtensa (ESP32, 160 MHz)

Benchmark 6 (Fixed-Address GOT):

| Метод | cyc/call | vs Direct |
|------|----------|-----------|
| Direct (no GOT) | 22.0 | baseline |
| GOT base reg (C) | 22.0 | +0.0 cyc |
| GOT instance (asm) | 24.4 | +2.3 cyc |
| GOT fixed (asm) | 24.3 | +2.3 cyc |
| **GOT no base reg (C)** | **22.7** | **+0.7 cyc** |
| **GOT no base reg (asm)** | **25.3** | **+3.3 cyc** ❌ |

**Вывод**: на Xtensa **лучший вариант — base регистр `a14`**.

#### RISC-V (ESP32-C3, 160 MHz)

Benchmark 6 (Fixed-Address GOT):

| Метод | cyc/call | vs Direct |
|------|----------|-----------|
| Direct (no GOT) | 13.0 | baseline |
| GOT base reg (asm) | 15.3 | +2.3 cyc |
| **GOT no base reg (C)** | **14.3** | **+1.3 cyc** ✅ |
| GOT fixed addr (C) | 14.0 | +1.0 cyc |

**Вывод**: на RISC‑V **лучший вариант — “no base reg”**.

---

## Рекомендации для реализации

### Изменения в JIT (jit_riscv.c)

1. **Prologue**: добавить save s11 + `lw s11, GOT_OFFSET(s1)` (load GOT base из instance)
2. **`emit_call_helper`**: заменить `auipc t0,hi; jalr ra,t0,lo` на `lw t0, IDX*4(s11); jalr ra, t0, 0`
3. **Epilogue**: добавить restore s11
4. **Удалить fallback** (lui+addi+jalr) — GOT всегда доступен через 12-bit offset
5. **Если NO_SPILL I64 будет включён**: ограничить fast-path до `max_reg_used <= 6`

### Структура данных

```c
// В EspbInstance добавить:
void **got_table;   // pointer to GOT array (121 × 4B = 484B)

// Инициализация при старте firmware:
void espb_init_got(EspbInstance *inst) {
    static void *got[121];
    got[0] = (void*)jit_helper_fadd_f32_bits;
    got[1] = (void*)jit_helper_fsub_f32_bits;
    // ... все 121 хелперов ...
    inst->got_table = got;
}
```

### Вызов хелпера из JIT-кода

```
// Вместо:
//   auipc t0, %hi(jit_helper_fadd_f32_bits)
//   jalr  ra, t0, %lo(jit_helper_fadd_f32_bits)

// Генерируем:
//   lw    t0, FADD_IDX*4(s11)    // 1 инструкция, 4 байта
//   jalr  ra, t0, 0              // 1 инструкция, 4 байта
```

### Перепрошивка

При перепрошивке основной firmware:
1. JIT-код на flash **не трогается** (XIP-раздел неизменен)
2. GOT таблица в RAM **перезаполняется** новыми адресами хелперов
3. JIT-код продолжает работать через GOT → новые адреса → корректные вызовы

**Стоимость решения: ~1.5 цикла (~10 нс) на вызов хелпера + 484 байта RAM.**

---

## Fixed-Address GOT: резервирование памяти

### Проблема

GOT по фиксированному адресу требует, чтобы 484 байта были **навсегда зарезервированы** —
ни `malloc`, ни стек, ни BSS не должны их затронуть. Адрес должен быть **одинаковым**
во всех прошивках, иначе JIT-код на flash станет невалидным.

### Почему `malloc`/`calloc` не подходят

```c
void *got = malloc(121 * 4);  // Адрес: 0x3FFB1234 сегодня
                               //        0x3FFB5678 после reboot
                               //        другой после перепрошивки
```

JIT-код на flash содержит захардкоженный адрес GOT. `malloc` возвращает **непредсказуемый**
адрес из heap — при перезагрузке или перепрошивке адрес изменится, JIT-код невалиден.

### Benchmark 6 результаты (ESP32 Xtensa, 240 MHz)

| Метод | cyc/call | vs Direct | Комментарий |
|-------|----------|-----------|-------------|
| Direct (no GOT) | 22.0 | baseline | Прямые вызовы |
| GOT from instance (C) | 26.3 | +4.3 cyc | Load GOT ptr из struct (каждый раз) |
| **GOT fixed addr (C)** | **21.3** | **-0.7 cyc** | Адрес известен компилятору — **быстрее direct!** |
| GOT fixed + reg (C) | 22.0 | 0.0 cyc | Register pinned |
| GOT instance (asm) | 24.3 | +2.3 cyc | `l32i a14, inst, 16` + indirect |
| GOT fixed (asm) | 24.3 | +2.3 cyc | `mov a14, const` + indirect |

> GOT по фиксированному адресу (C level) оказался **быстрее прямых вызовов** на Xtensa!

### Способы резервирования памяти

#### Способ 1: Linker Script (рекомендуемый)

Самый надёжный — адрес зафиксирован **навсегда**, исключён из heap.

**Через custom linker script** (`main/linker.lf` или `esp32.custom.ld`):
```ld
/* Резервируем 512 байт DRAM по фиксированному адресу */
PROVIDE(_jit_got_table = 0x3FFDC000);
```

В коде:
```c
extern void *_jit_got_table[];
#define JIT_GOT ((void**)&_jit_got_table)
```

#### Способ 2: `SOC_RESERVE_MEMORY_REGION` (ESP-IDF API)

Исключает область из heap allocator на этапе компиляции:
```c
SOC_RESERVE_MEMORY_REGION(0x3FFDC000, 0x3FFDC200, jit_got);
#define JIT_GOT ((void**)0x3FFDC000)
```

#### Способ 3: Уменьшить heap (простейший)

В `sdkconfig` уменьшить DRAM на 512 байт, использовать освободившийся кусок:
```
CONFIG_ESP32_FIXED_STATIC_RAM_SIZE=0x2C000  # было 0x2C200, минус 512
```
```c
#define JIT_GOT ((void**)0x3FFDC000)  // конец уменьшенного DRAM
```

### Memory map

```
ESP32:
0x3FFB0000 +--------------------------+
           |  .data / .bss (static)   |
           +- - - - - - - - - - - - - + _heap_start
           |  Heap (malloc)           |
           |  ...                     |
0x3FFDC000 +--------------------------+ <-- JIT GOT (484B)
           |  ЗАРЕЗЕРВИРОВАНО         |     Навсегда отрезано от heap
0x3FFDC200 +--------------------------+
           |  (remaining DRAM)        |
0x40000000 +--------------------------+

ESP32-C3:
0x3FC80000 +--------------------------+
           |  .data / .bss (static)   |
           +- - - - - - - - - - - - - + _heap_start
           |  Heap (malloc)           |
0x3FCD0000 +--------------------------+ <-- JIT GOT (484B)
           |  ЗАРЕЗЕРВИРОВАНО         |
0x3FCD0200 +--------------------------+
0x3FCE0000 +--------------------------+
```

### Инициализация GOT при старте

```c
#define JIT_GOT_ADDR   0x3FFDC000   // ESP32, фиксированный навсегда
#define JIT_GOT        ((void**)JIT_GOT_ADDR)
#define JIT_GOT_COUNT  121

void jit_init_got(void) {
    JIT_GOT[0]  = (void*)jit_helper_fadd_f32_bits;
    JIT_GOT[1]  = (void*)jit_helper_fsub_f32_bits;
    JIT_GOT[2]  = (void*)jit_helper_fmul_f32_bits;
    // ... все 121 хелперов ...
}
// Вызывается при каждом старте firmware (включая после OTA).
// JIT-код на flash ссылается на фиксированные индексы.
// При перепрошивке адреса хелперов меняются, но GOT обновляется.
```

### JIT пролог (сравнение)

**Xtensa:**
```asm
; Instance-loaded:
l32i    a14, a2, GOT_OFFSET     ; 1 DRAM load (~1-2 cyc)

; Fixed-address:
movi    a14, 0x3FFDC000         ; 0 memory loads, immediate (0 cyc)
```

**RISC-V:**
```asm
; Instance-loaded:
lw      s11, GOT_OFFSET(s1)    ; 1 DRAM load (~1-2 cyc)

; Fixed-address:
lui     s11, 0x3FFDC            ; 0 memory loads, immediate (0 cyc)
```

### Рекомендация

| Критерий | Instance-loaded | Fixed-address |
|----------|:--------------:|:------------:|
| Простота реализации | Проще | Нужен linker script |
| Performance пролога | +1-2 cyc | 0 cyc |
| Нужен instance ptr | Да | Нет |
| Multi-instance | Поддерживает | Одна GOT на все |
| Устойчивость к OTA | Да | Да (если адрес фиксирован) |
| `malloc` совместимость | Да | Нет (нужен linker) |
| Влияние на heap | 0 | -484 bytes |

**Для единственного JIT runtime — fixed-address лучше.**
**Для нескольких независимых JIT модулей — instance-loaded.**
