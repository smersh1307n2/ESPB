# Контракты модулей (`espb_contract`)

Механизм **opt-in контрактов** в `espb_manager` позволяет резидентным модулям и прошивке взаимодействовать друг с другом по `module_id` без изменения бинарного формата `.espb`, без сдвига ABI `EspbInstance` и без привязки основной прошивки к конкретным функциям модулей.

Заголовок: `components/espb_manager/include/espb_contract.h` (автоматически подключается через `espb_manager.h`).
Включается при `CONFIG_ESPB_ENABLE_BLOB_STORE=y` или `CONFIG_ESPB_ENABLE_AOT=y`.

---

## Основная идея

1. **Пусто по умолчанию:** в каждом `EspbMgrActiveSlot` хранится указатель `EspbContract *contract`, инициализированный в `NULL`. Если модуль ничего не публикует наружу, память под контракт не выделяется (**0 байт** накладных расходов).
2. **Ленивая регистрация (opt-in):** таблица создаётся только при первом добавлении метода или callback-слота.
3. **Быстрый вызов за `O(1)`:** потребитель один раз делает `bind` по `module_id` и `method_id` (или по строковому имени) и получает хэндл `EspbContractHandle` с `slot_index`, `entry_index` и `generation`. Повторные вызовы идут напрямую по индексам без поиска по строкам.
4. **Единая работа во всех режимах:** записи типа `ESPB_CONTRACT_KIND_EXPORT_FN` одинаково работают для модулей в режимах `INTERP`, `JIT`, `BOTH` и `AOT`.
5. **Безопасный жизненный цикл:**
   - `refcount` не даёт выгрузить модуль-провайдер через `espb_mgr_stop_module()`, пока на него есть активные привязки или подписки (`ESPB_ERR_INVALID_STATE`).
   - При остановке модуля-потребителя его исходящие привязки и подписки на callback-слоты снимаются автоматически, а `refcount` провайдеров уменьшается.
   - Счётчик `generation` защищает от использования устаревших хэндлов после остановки/перезагрузки модуля (`ESPB_ERR_INVALID_STATE`).

---

## Типы записей контракта

| Тип | Макрос для таблицы | Назначение |
| --- | --- | --- |
| `ESPB_CONTRACT_KIND_EXPORT_FN` | `ESPB_CONTRACT_EXPORT_FN(id, name, export_name)` | Экспортированная функция `.espb`-модуля (`INTERP`/`JIT`/`BOTH`/`AOT`). |
| `ESPB_CONTRACT_KIND_NATIVE_FN` | `ESPB_CONTRACT_NATIVE_FN(id, name, fn, ctx)` | Нативная C-функция с произвольным контекстом `ctx`. |
| `ESPB_CONTRACT_KIND_CALLBACK_SLOT` | `ESPB_CONTRACT_CB_SLOT(id, name)` | Слот событий, на который могут подписываться прошивка и другие резидентные модули. |

---

## Быстрый пример

### 1. Провайдер (резидентный модуль `0x2002`)

```c
#define MOD_SENSOR   0x2002u
#define MOD_CLIENT   0x2001u

enum {
    M_ENTRY    = 1,
    M_ADD      = 2,
    CB_ON_DATA = 3,
};

typedef struct {
    int32_t last_value;
} SensorCtx;

static EspbResult sensor_add(void *ctx,
                             const Value *args,
                             uint32_t num_args,
                             Value *out_result) {
    (void)ctx;
    if (!args || num_args < 2u || !out_result) {
        return ESPB_ERR_INVALID_OPERAND;
    }
    *out_result = ESPB_I32(args[0].i32 + args[1].i32);
    return ESPB_OK;
}

// Декларативная регистрация таблицы контракта (abi_version = 1)
static SensorCtx s_ctx;
const EspbContractDesc table[] = {
    ESPB_CONTRACT_EXPORT_FN(M_ENTRY, "entry", "app_main"),
    ESPB_CONTRACT_NATIVE_FN(M_ADD, "add", sensor_add, &s_ctx),
    ESPB_CONTRACT_CB_SLOT(CB_ON_DATA, "on_data"),
};

EspbResult res = espb_mgr_contract_register_table(mgr, MOD_SENSOR, 1u, table, 3u);
```

Если нужен только один метод, таблицу собирать не обязательно:

```c
espb_mgr_contract_set_version(mgr, MOD_SENSOR, 1u);
espb_mgr_contract_export_fn(mgr, MOD_SENSOR, M_ENTRY, "entry", "app_main");
espb_mgr_contract_export_native(mgr, MOD_SENSOR, M_ADD, "add", sensor_add, &s_ctx);
espb_mgr_contract_add_cb_slot(mgr, MOD_SENSOR, CB_ON_DATA, "on_data");
```

### 2. Потребитель (прошивка или модуль `0x2001`)

Привязка выполняется один раз (по `method_id` или по имени), при этом указывается `owner_id`:
- `ESPB_CONTRACT_HOST_ID` (`0`) — если хэндлом владеет прошивка;
- `module_id` — если хэндлом владеет другой резидентный модуль (тогда при его остановке привязка освободится автоматически).

```c
EspbContractHandle h_entry, h_add;
espb_mgr_contract_bind(mgr, MOD_CLIENT, MOD_SENSOR, 1u, M_ENTRY, &h_entry);
espb_mgr_contract_bind_by_name(mgr, ESPB_CONTRACT_HOST_ID, MOD_SENSOR, 1u, "add", &h_add);

Value add_args[2] = { ESPB_I32(19), ESPB_I32(23) };
Value out = {0};
if (espb_mgr_contract_call(mgr, &h_add, add_args, 2u, &out) == ESPB_OK) {
    // out.i32 == 42
}

// Для хэндла, принадлежащего прошивке, освобождаем вручную:
espb_mgr_contract_unbind(mgr, &h_add);
```

### 3. Подписка на callback-слоты и публикация событий

```c
static EspbResult on_sensor_event(void *ctx,
                                  const Value *args,
                                  uint32_t num_args,
                                  Value *out_result) {
    (void)out_result;
    SensorCtx *c = (SensorCtx *)ctx;
    if (args && num_args > 0u) {
        c->last_value = args[0].i32;
    }
    return ESPB_OK;
}

EspbContractSubHandle sub_host, sub_mod;

// Подписка нативной функции (владелец — прошивка)
espb_mgr_contract_subscribe_native(mgr, ESPB_CONTRACT_HOST_ID,
                                   MOD_SENSOR, CB_ON_DATA,
                                   on_sensor_event, &s_ctx, &sub_host);

// Подписка экспортированной функции другого резидентного модуля (владелец — MOD_CLIENT)
espb_mgr_contract_subscribe_export(mgr, MOD_CLIENT,
                                   MOD_SENSOR, CB_ON_DATA,
                                   "on_sensor_data", &sub_mod);

// Публикация события: вызываются все активные подписчики
Value ev = ESPB_I32(77);
espb_mgr_contract_emit(mgr, MOD_SENSOR, CB_ON_DATA, &ev, 1u);

// Отписка вручную (для MOD_CLIENT произойдёт автоматически при остановке модуля)
espb_mgr_contract_unsubscribe(mgr, &sub_host);
```

### 4. Проверка пустого контракта и выгрузка

```c
bool empty = espb_mgr_contract_is_empty(mgr, module_id);
uint32_t count = espb_mgr_contract_get_count(mgr, module_id);
uint32_t refs = espb_mgr_contract_get_refcount(mgr, module_id);
uint16_t abi = espb_mgr_contract_get_abi_version(mgr, module_id);

// Пока refs > 0, espb_mgr_stop_module() вернёт ESPB_ERR_INVALID_STATE
EspbResult sr = espb_mgr_stop_module(mgr, MOD_SENSOR);
```

При `espb_mgr_stop_all()` и `espb_mgr_deinit()` менеджер выполняет выгрузку в три фазы:
1. Вызывает `deinit_name` у активных модулей (пока их исходящие привязки ещё живы).
2. Очищает все исходящие привязки и подписки.
3. Освобождает контракты и выгружает слоты.

---

## Справочник API

- **Проверка и метаданные:** `espb_mgr_contract_is_empty`, `espb_mgr_contract_get_count`, `espb_mgr_contract_get_refcount`, `espb_mgr_contract_get_abi_version`, `espb_mgr_contract_set_version`
- **Регистрация / очистка:** `espb_mgr_contract_export_fn`, `espb_mgr_contract_export_native`, `espb_mgr_contract_add_cb_slot`, `espb_mgr_contract_register_table`, `espb_mgr_contract_clear`
- **Вызовы:** `espb_mgr_contract_bind`, `espb_mgr_contract_bind_by_name`, `espb_mgr_contract_unbind`, `espb_mgr_contract_call`
- **События (callbacks):** `espb_mgr_contract_subscribe_native`, `espb_mgr_contract_subscribe_export`, `espb_mgr_contract_unsubscribe`, `espb_mgr_contract_emit`

---

## Важные правила

- **Владение памятью:** динамическая куча (`espb_heap_*`) привязана к конкретному `EspbInstance`. Не выделяйте буфер в модуле A с освобождением в модуле B — передавайте буфер вызывающей стороны или добавляйте функцию освобождения в сам контракт провайдера.
- **Версионирование ABI:** `bind` проверяет `contract->abi_version >= min_abi_version`. Новые методы добавляйте с новыми `method_id`, не переиспользуя старые номера.
- **Повторное использование при `emit`:** внутри `espb_mgr_contract_emit()` список подписчиков копируется в снимок, поэтому callback может безопасно вызывать `subscribe`/`unsubscribe`.
- **Потокобезопасность:** все операции сериализуются рекурсивным мьютексом `EspbManager`.
- **Пример в E2E-тесте:** см. блок `BOOT2G_UNIFIED_MANAGER` в `tests/aot_e2e_test/main/e2e_main.c`.

---

## Вызов контрактов прямо из байткода `.espb` (`espb_contract_host`)

Заголовок: `components/espb_manager/include/espb_contract_host.h`.

Чтобы сами `.espb`-модули могли регистрировать контракты, вызывать методы других резидентных модулей и подписываться на события без участия кода прошивки, зарегистрируйте готовую таблицу хост-символов один раз при старте:

```c
#include "espb_contract_host.h"

espb_contract_host_bind_manager(&mgr);
espb_contract_host_register_symbols(ESPB_CONTRACT_HOST_MODULE_NUM); // module_num = 2
```

Доступные функции (чистый скалярный/указательный ABI для `INTERP`, `JIT`, `BOTH` и `AOT`):

| Функция | Назначение |
| --- | --- |
| `espb_c_set_version(module_id, abi_version)` | Задать `abi_version` контракта |
| `espb_c_export_fn(module_id, method_id, name, export_name)` | Открыть экспортированную функцию модуля |
| `espb_c_add_cb_slot(module_id, method_id, name)` | Объявить слот событий/колбэков |
| `espb_c_is_empty(module_id)` / `espb_c_refcount(module_id)` | Проверить пустоту контракта / число ссылок |
| `espb_c_bind(owner_id, provider_id, min_abi, method_id)` | Привязка по ID → индекс хэндла (`>= 0`) или ошибка |
| `espb_c_bind_name(owner_id, provider_id, min_abi, name)` | Привязка по имени → индекс хэндла (`>= 0`) или ошибка |
| `espb_c_unbind(handle_id)` | Освободить хэндл |
| `espb_c_call_i32(h, argc, a0, a1, a2, &out)` | Вызвать метод с `int32_t`-результатом |
| `espb_c_call_i64(h, argc, a0, a1, a2, &out)` | Вызвать метод с `int64_t`-результатом |
| `espb_c_call_ptr(h, argc, a0, a1, a2, &out)` | Вызвать метод с указательными аргументами |
| `espb_c_subscribe(sub_mod_id, provider_id, slot_id, export_name)` | Подписать экспорт модуля на слот событий → `sub_id` |
| `espb_c_unsubscribe(sub_id)` | Отписаться от слота событий |
| `espb_c_emit_i32(provider_id, slot_id, argc, a0, a1, a2)` | Опубликовать событие всем подписчикам |

Пример изнутри модуля-клиента (`MOD_CLIENT`), который импортирует символы из `module_num = 2`:

```c
int32_t h = espb_c_bind(MOD_CLIENT, MOD_SENSOR, 1, M_ADD);
int32_t sum = 0;
if (h >= 0 && espb_c_call_i32(h, 2, 19, 23, 0, &sum) == 0) {
    // sum == 42
}
int32_t sub = espb_c_subscribe(MOD_CLIENT, MOD_SENSOR, CB_ON_DATA, "on_sensor_data");
```

При `espb_mgr_deinit(&mgr)` привязка менеджера и пулы хэндлов сбрасываются автоматически.

---

## Работа через `ESP32_PRJ_TO_LLVM` и `projects/llvm_espb`

Для сборки `.espb`-модулей из C-кода используется автономный заголовок без зависимостей от ESP-IDF и `espb_manager.h`:

- **`components/espb_manager/include/espb_contract_api.h`** — содержит только `#include <stdint.h>`, макрос `ESPB_CONTRACT_EXPORT` (`__attribute__((used, noinline))`) и `extern`-прототипы всех 14 функций `espb_c_*`.

Файл `espb_contract_host.c` в `ESP32_PRJ_TO_LLVM` **не** добавляется — его реализация уже находится в основной прошивке.

### Как резолвятся символы `espb_c_*` в связке `llvm_espb` ↔ `espb`

1. `LLVMTranslator_1.cs` собирает каждую внешнюю `declare`-функцию без тела с `ModuleNum = 0`, `ImportFlags = 0` и строковым именем `EntityName`.
2. `ApplyFastImportMapping()` (`TranslatorIntegration.cs`) при наличии флагов пытается заменить имя на индекс:
   - Приоритет №1: `--custom-fast custom_fast.sym` (`IMPORT_FLAG_INDEXED | IMPORT_FLAG_FAST_CUSTOM`, `0x30`).
   - Приоритет №2: `--idf-fast idf_fast.sym` (`IMPORT_FLAG_INDEXED | IMPORT_FLAG_FAST_IDF`, `0x50`).
   - Приоритет №3 (fallback): если символа нет в `.sym`-файлах, он остаётся **именованным** с `module_num = 0`.
3. `resolve_imports()` (`espb_interpreter_runtime.c`) выполняется **один раз при загрузке модуля** (в горячих циклах строкового поиска нет):
   - Для именованных импортов вызывается `espb_lookup_host_symbol(0, name)`.
   - `espb_host_symbols.c` сначала ищет в таблице `0`; если не найдено, автоматически проходит по `m = 1..255` (таблицы `0xFE`/`0xFF` имеют `symbols == NULL` и безопасно пропускаются) и находит `ESPB_CONTRACT_HOST_MODULE_NUM = 2`.
4. **Лимит таблиц:** `MAX_SYMBOL_TABLES = 10` (типовая занятость: `0xFF`, `0xFE`, `0`, `2` — 4 из 10 слотов).

### Пошаговый порядок действий (этап 1)

1. Скопируйте `components/espb_manager/include/espb_contract_api.h` в `main/` (или `include/`) проекта `ESP32_PRJ_TO_LLVM`.
2. Напишите код модуля, подключив `#include "espb_contract_api.h"`:

   **Пример провайдера (`MOD_SENSOR = 0x2001`):**
   ```c
   #include "espb_contract_api.h"

   #define MOD_SENSOR 0x2001u
   #define ABI_V1     1u
   #define M_ADD      1u
   #define CB_DATA    2u

   ESPB_CONTRACT_EXPORT
   int32_t sensor_add(int32_t a, int32_t b) {
       int32_t res = a + b;
       espb_c_emit_i32(MOD_SENSOR, CB_DATA, 1, res, 0, 0);
       return res;
   }

   int32_t app_main(int32_t argc, void *argv, void *envp) {
       (void)argc; (void)argv; (void)envp;
       espb_c_set_version(MOD_SENSOR, ABI_V1);
       espb_c_export_fn(MOD_SENSOR, M_ADD, "add", "sensor_add");
       espb_c_add_cb_slot(MOD_SENSOR, CB_DATA, "on_data");
       return 0;
   }
   ```

   **Пример клиента (`MOD_CLIENT = 0x2002`):**
   ```c
   #include "espb_contract_api.h"

   #define MOD_SENSOR 0x2001u
   #define MOD_CLIENT 0x2002u
   #define ABI_V1     1u
   #define M_ADD      1u
   #define CB_DATA    2u

   ESPB_CONTRACT_EXPORT
   void on_sensor_data(int32_t value) {
       (void)value;
   }

   int32_t app_main(int32_t argc, void *argv, void *envp) {
       (void)argc; (void)argv; (void)envp;
       int32_t h = espb_c_bind(MOD_CLIENT, MOD_SENSOR, ABI_V1, M_ADD);
       int32_t sub = espb_c_subscribe(MOD_CLIENT, MOD_SENSOR, CB_DATA, "on_sensor_data");
       int32_t sum = 0;
       if (h >= 0 && espb_c_call_i32(h, 2, 19, 23, 0, &sum) == ESPB_CONTRACT_OK) {
           /* sum == 42 */
       }
       espb_c_unsubscribe(sub);
       espb_c_unbind(h);
       return sum;
   }
   ```

3. Соберите `.bc` обычной командой в `ESP32_PRJ_TO_LLVM`:
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\get-ir-cmake.ps1 -SourceDirs "main" -EmitLL
   ```
4. Транслируйте `llvm_output/linked_module.bc` в `.espb` через `LLVM_ESPB` (можно с существующими `--custom-fast` / `--idf-fast` — функции `espb_c_*` автоматически останутся именованными и найдутся в таблице `2`):
   ```bash
   dotnet llvm_espb/bin/Debug/net9.0/LLVM_ESPB.dll -v \
     --custom-fast main/symbols/custom_fast.sym \
     --idf-fast components/espb/symbols/idf_fast.sym \
     llvm_output/linked_module.bc main/module.espb
   ```
5. В основной прошивке зарегистрируйте мост **до** загрузки модулей:
   ```c
   espb_contract_host_bind_manager(&mgr);
   espb_contract_host_register_symbols(ESPB_CONTRACT_HOST_MODULE_NUM);
   ```

### Ограничения и правила безопасности

- **Не меняйте порядок строк в `custom_fast.sym` / `idf_fast.sym`:** индексы в `FastSymbols.cs` позиционные (`ESPB_SYM` и `ESPB_SYM_OPT` нумеруются подряд). На первом этапе оставляйте `espb_c_*` в именованной таблице `module_num = 2`; если позже понадобится индексный доступ, добавляйте записи **только в конец** `custom_fast.sym` с одновременной пересборкой прошивки и `.espb`.
- **Конфликт имён и политика fallback:** при `module_num = 0` таблица `0` проверяется раньше `module_num = 2` — не заводите функции с префиксом `espb_c_*` в таблице `0`. При регистрации и при fallback-резолве `espb_host_symbols.c` логирует предупреждение (`ESP_LOGW`) о коллизиях имён между таблицами; для ограничения участия отдельной таблицы в fallback используйте `espb_register_symbol_table_ex(mod_num, tbl, false)` или `espb_host_symbols_set_fallback_enabled(mod_num, false)`.
- **Точка входа `entry_name`:** `espb_manager` находит точку входа **по имени экспорта** (`resolve_export_idx()` / `espb_aot_runtime_module_resolve()`), а не по индексу `0` — требование «держать `app_main` первой функцией» больше не нужно.
- **Безопасность динамической кучи в Release:** `espb_heap_manager.c` хранит `owner` в заголовке блока (24 Б на 32-bit, 40 Б на 64-bit) и диапазон `[min_user_addr, max_user_addr]` / `min_block_addr` / `max_back_offset` в `EspbHeapContext` (без изменения `espb_aot_instance_layout_hash()`). Некорректные/неотображённые указатели отвергаются до первого разыменования; при `<= 64` живых блоках (или `CONFIG_ESPB_DEBUG_CHECKS`) выполняется безопасный проход по списку, при `> 64` в Release — O(1)-проверка границ, `magic`, `back_offset` и `owner == ctx`.
- **Видимость экспортов:** `CollectExports()` (`LLVMTranslator.cs`) включает в секцию экспортов только функции с `LLVMExternalLinkage` (не-`static`). Используйте `ESPB_CONTRACT_EXPORT`, чтобы Clang не удалил и не заинлайнил функции, вызываемые только через контракт.
- **Указатели и маршалинг:** при передаче `&out_i32` и строк в `espb_c_call_i32` / `espb_c_call_ptr` / `espb_c_export_fn` после трансляции стоит проверить отчёт `PrintDetailedImportsReport` в `llvm_espb` на корректность `ImmetaSection`.

---

## Разделы 4 МБ и валидация пары контрактов под AOT/XIP

- **Актуальная разметка 4 МБ Flash** (`partitions_espb_4mb.csv`, `tests/aot_{e2e_test,jit_bench,store_test}/partitions_aot_4mb.csv`):
  - `espb_aot` (subtype `0x40`, `MMAP_INST`): offset `0x290000`, size `0x40000` (256 КиБ, четыре 64-КиБ MMU-страницы; увеличено с `0x20000`).
  - `espb_src` (subtype `0x41`, `MMAP_DATA`): offset `0x2D0000`, size `0x20000` (128 КиБ; сдвинуто с `0x2B0000`).
- **Защита активных 64-КиБ MMU-страниц:** `espb_blob_store.c` сохраняет запрет записи/стирания в любую страницу с активным отображением и при выборе свободного смещения (`allocate_pool_slot`) сразу перепрыгивает конец перекрывающих активных отображений (O(число отображений) вместо пошагового сканирования по 16 Б / 4 КиБ).
- **Гарантия отсутствия fallback:** явные политики `ESPB_MGR_EXEC_AOT_XIP_ONLY` и `ESPB_MGR_EXEC_AOT_FORCE_RECOMPILE` в `espb_manager.c` отключают `allow_jit_fallback` и `allow_interp_fallback` — успешный запуск гарантирует исполнение AOT-кода.
- **Проверенная пара `contract_provider` + `contract_consumer` (AOT/XIP, `tests/aot_e2e_test`, 24.12.2026):**

| Платформа | AOT/XIP пара | Результат | `refs` после stop | Heap | E2E |
| --- | :---: | :---: | :---: | :---: | :---: |
| ESP32 Xtensa QEMU | PASS | `119` | `0` | OK | PASS |
| ESP32-C3 RISC-V QEMU | PASS | `119` | `0` | OK | PASS |
| ESP32 Xtensa, 240 МГц | PASS | `119` | `0` | OK | PASS |
| ESP32-C3 RISC-V, 160 МГц | PASS | `119` | `0` | OK | PASS |

---

## Кооперативная остановка и обновление модулей (`Worker Drain`)

Если резидентный `.espb`-модуль запускает фоновые задачи FreeRTOS или таймеры, обычного вызова `deinit_name()` недостаточно: менеджер должен убедиться, что фоновые процессы завершились, **до** выгрузки кода и освобождения памяти (`unmap`/`free`). Для этого в `espb_contract_api.h` добавлен легковесный механизм кооперативной остановки без ломки ABI и без оверхеда для простых модулей.

### Константы и функции (`module_num = 2`, fallback из `0`)

| Символ | Назначение |
| --- | --- |
| `ESPB_STOP_NONE` (`0`) | Остановка не запрашивалась |
| `ESPB_STOP_STOP` (`1`) | Обычный `stop_module` / `stop_all` / `activate_set` |
| `ESPB_STOP_UPDATE` (`2`) | Модуль заменяется новой версией через `switch_module()` |
| `ESPB_STOP_REMOVE` (`3`) | Модуль удаляется через `remove_module()` |
| `ESPB_STOP_DEINIT` (`4`) | Выключение `EspbManager` (`espb_mgr_deinit`) |
| `ESPB_SLOT_STOP` (`0xFF00`) | Опциональный callback-слот: вызывается **один раз** при переходе `stop_requested: 0 -> 1` с `arg0 = reason` |
| `espb_c_worker_enter(module_id)` | Регистрирует живой фоновый worker и возвращает generation-safe токен (`> 0`). Возвращает `< 0`, если слот неактивен или остановка уже начата |
| `espb_c_worker_leave(token)` | Lock-free снимает регистрацию конкретного экземпляра слота (старый токен от прошлой версии не заденет новую) |
| `espb_c_worker_should_stop(token)` | Lock-free проверка флага остановки для конкретного экземпляра слота (`1` — пора завершаться, `0` — можно работать) |
| `espb_c_worker_stop_reason(token)` | Lock-free получение причины остановки (`ESPB_STOP_*`) |
| `espb_c_should_stop(module_id)` / `espb_c_stop_reason(module_id)` | Упрощённые lock-free проверки по `module_id` (без отслеживания worker'ов) |

### Трёхфазная остановка в `espb_manager`

1. **SIGNAL**: менеджер атомарно выставляет `stop_reason` и `stop_requested = 1`. Если в контракте модуля зарегистрирован слот `ESPB_CONTRACT_SLOT_STOP`, однократно вызывается `emit(module_id, 0xFF00, reason)` (удобно для мгновенного пробуждения задач, спящих на очереди/семафоре).
2. **DRAIN**: если `worker_count > 0`, менеджер **отпускает `mgr->lock`** и ждёт завершения worker'ов с таймаутом `EspbMgrConfig.stop_timeout_ms` (по умолчанию `2000 мс`).
   - Если по таймауту `worker_count > 0`, менеджер **не вызывает `deinit_name()` и не освобождает память слота**. Для `stop_module` это означает `ESPB_ERR_INVALID_STATE`; `espb_mgr_deinit()` имеет тип `void`, поэтому оставляет менеджер и ресурсы активными в состоянии `shutting_down`. После завершения worker'ов вызывающая сторона должна повторить `espb_mgr_deinit()`. Повторный `espb_mgr_init()` до успешного завершения deinit возвращает `ESPB_ERR_INVALID_STATE`, не затирая живой менеджер.
   - В `stop_all()` и `deinit()` сигнал выставляется сразу всем активным слотам, чтобы они завершались параллельно в одном окне таймаута.
3. **DEINIT & RELEASE**: только при `worker_count == 0` вызывается `deinit_name()` (финальная очистка ресурсов) и освобождается слот.

### Рекомендуемый шаблон для модуля с фоновой задачей

Вызывайте `espb_c_worker_enter(SELF_ID)` **в `app_main()` до `xTaskCreate()`**, чтобы исключить гонку, если команда `STOP`/`SWITCH` придёт раньше первого кванта новой задачи:

```c
#include "espb_contract_api.h"

#define SELF_ID 0x00002201u

static void worker_task(void *arg) {
    int32_t tok = (int32_t)(intptr_t)arg;

    while (!espb_c_worker_should_stop(tok)) {
        /* Полезная работа... */
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (espb_c_worker_stop_reason(tok) == ESPB_STOP_UPDATE) {
        /* Сохранение состояния перед обновлением на новую версию */
    }

    /* Очистка периферии / буферов задачи */
    espb_c_worker_leave(tok);
    vTaskDelete(NULL);
}

int app_main(void) {
    int32_t tok = espb_c_worker_enter(SELF_ID);
    if (tok < 0) return -1;

    if (xTaskCreate(worker_task, "mod_work", 4096, (void *)(intptr_t)tok, 2, NULL) != pdPASS) {
        espb_c_worker_leave(tok);
        return -1;
    }
    return 0;
}
```

Для задач, которые спят на семафоре/очереди и не используют polling-цикл, зарегистрируйте слот `ESPB_SLOT_STOP` и подпишите обработчик, который разбудит задачу:

```c
ESPB_CONTRACT_EXPORT void on_stop_signal(int32_t reason) {
    (void)reason;
    /* например, xSemaphoreGive(s_wake_sem); */
}

/* В app_main(): */
espb_c_add_cb_slot(SELF_ID, ESPB_SLOT_STOP, "on_stop");
espb_c_subscribe(SELF_ID, SELF_ID, ESPB_SLOT_STOP, "on_stop_signal");
```

Подписки на `ESPB_SLOT_STOP`, а также self-подписки (`subscriber_id == provider_id`), не увеличивают `refcount` контракта и не блокируют остановку, обновление (`switch`) или удаление модуля.

Простым модулям без фоновых задач ничего менять не нужно: их `worker_count == 0`, поэтому остановка выполняется мгновенно.

---

## Удалённая загрузка и управление

См. [REMOTE_CONTROL.md](REMOTE_CONTROL.md) — расширенный API `espb_manager` (RAM-модули с контрактами, `switch`/`activate_set`, `cascade`/`rollback`, `capabilities`) и компактный бинарный транспорт-независимый протокол `espb_mgr_ctl`.


## Worker lifetime and manager deinitialization

Worker tracking is cooperative and opt-in: every module task that may execute module code asynchronously must call `espb_c_worker_enter(SELF_ID)` before it starts using that code, and must call `espb_c_worker_leave(token)` before exiting. Unregistered tasks are not visible to the manager and cannot be drained safely.

`espb_mgr_deinit()` first closes admission to new work and drains registered workers. If the configured stop timeout expires while any worker remains, it returns without releasing active modules, mappings, the blob store, or the manager lock. The manager remains initialized and in shutdown state; new runs, uploads, worker registrations, and queued commands are rejected. After all workers have called `espb_c_worker_leave()`, the owner may call `espb_mgr_deinit()` again to complete teardown. Do not reinitialize or reuse the manager before that retry succeeds.

Queued command producers are tracked independently of the manager mutex so a producer waiting for queue space cannot deadlock teardown; deinitialization waits for in-flight producers before deleting the queue.
