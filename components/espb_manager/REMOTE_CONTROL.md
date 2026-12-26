# Удалённая загрузка, переключение программ и бинарный протокол (`espb_mgr_ctl`)

## Архитектура размещения

- **`components/espb`** — движок исполнения и хранения (`EspbBlobStore`, `interp`/`JIT`/`AOT`). Добавлен только helper `espb_blob_store_get_space_info()` (+ `espb_aot_store_get_space_info()`) для телеметрии свободного/занятого места и крупнейшего непрерывного блока вне активных 64-КиБ MMU-страниц.
- **`components/espb_manager`** — единая модель слота, зависимости, переключение наборов и транспорт-независимый бинарный протокол (`espb_mgr_ctl.{h,c}`):
  - `CONFIG_ESPB_MGR_ENABLE_CTL` (по умолчанию `n`) в `components/espb_manager/Kconfig` — нулевой оверхед в сборках без удалённого управления.
  - Никаких зависимостей от Wi-Fi, BLE, lwIP или UART.
- **Адаптеры транспортов (отложенный этап, отдельно от `espb_manager`)** — тонкие мосты `espb_ctl_tcp`, `espb_ctl_ble` (NimBLE GATT), `espb_ctl_uart`, которые лишь передают байты в `espb_mgr_ctl_feed()` / `espb_mgr_ctl_handle_frame()` и реализуют callback `send`.

## Новые возможности `espb_manager`

- **Самоописание сборки:** `espb_mgr_get_capabilities()` возвращает флаги движков (`INTERP`, `JIT`, `AOT_XIP`, `AOT_COMPILE`), источников (`FLASH_MMAP`, `FLASH_RAM`, `RAM_EPHEM`, `AOT_FROM_RAM`), фич, лимиты, свободное место во `espb_src`/`espb_aot`, свободный heap и `aot_layout_hash`. Запрос неподдерживаемого режима возвращает `ESPB_ERR_UNSUPPORTED` без скрытого fallback.
- **Единый список модулей:** `espb_mgr_list_modules()` объединяет `espb_src`, манифест и активные слоты (включая эфемерные RAM-модули), с `presence_flags`, `active_kind`, `active_refcount` и наличием AOT-кэша.
- **Запуск из RAM без записи во Flash:** `espb_mgr_run_memory()` принимает `EspbMgrMemorySpec` (`ONESHOT`-скрипт или `RESIDENT`-плагин), поддерживает `depends_on`, контракты `espb_contract` / `espb_c_*`, а при `CONFIG_ESPB_ENABLE_AOT=y` умеет компилировать прямо из RAM в `espb_aot` через `EspbAotMemorySourceCtx`.
- **Управление флагами и защита провайдеров:**
  - `espb_mgr_set_module_flags()` — включение/выключение `ENABLED`/`AUTO_START` и снятие `QUARANTINE` (с обнулением `boot_attempts`).
  - `espb_mgr_remove_module()` теперь проверяет `refcount > 0` (как и `espb_mgr_stop_module()`). Для плановой каскадной остановки зависимых модулей (по живым контрактам и `depends_on`) добавлены `espb_mgr_stop_module_ex()` и `espb_mgr_remove_module_ex()` с `ESPB_MGR_TRANS_CASCADE`.
- **Переключение программ и наборов:**
  - `espb_mgr_switch_module(old_id, new_id, trans_flags, ...)` — остановка старого (с `deinit_name`) и запуск нового; поддерживаются `PERSIST` (обновляет `AUTO_START`), `ROLLBACK` (возвращает остановленные при сбое нового) и `CASCADE`.
  - `espb_mgr_activate_set(ids[], count, trans_flags, ...)` — активация набора/профиля (например, «2 насоса» → «подпитка»): общие провайдеры (`depends_on`-замыкание) **не перезапускаются**, выходящие модули останавливаются в обратном порядке зависимостей, входящие запускаются в порядке `order`.

## Формат бинарного фрейма (`espb_mgr_ctl`)

Все многобайтовые поля — little-endian, накладные расходы **14 байт**:

```text
[magic:2 = 'E','C'] [ver:1 = 1] [type:1] [seq:2] [cmd:1] [flags:1] [len:2] [payload:len] [crc32:4]
```

- `type`: `1 = REQ`, `2 = RESP` (первый байт payload — `EspbCtlStatus`), `3 = EVT`.
- `crc32`: `espb_blob_calc_bytes_crc32()` по `frame[0 .. 10 + len - 1]`.
- Потоковый вход: `espb_mgr_ctl_feed()` (авто-ресинхронизация по `'E','C'`).
- Датаграммный вход: `espb_mgr_ctl_handle_frame()`.
- При обрыве связи вызывается `espb_mgr_ctl_reset_session()` (сброс RX-буфера, abort активного Flash-upload и освобождение `ram_buf`).

### Команды

| Код | Имя | Назначение |
| --- | --- | --- |
| `0x01` | `PING` | Проверка связи, версия протокола и состояние сессии |
| `0x02` | `CAPS` | `EspbMgrCapabilities` текущей прошивки (100 Б) |
| `0x03` | `STATUS` | Короткий срез: активные слоты, heap, Flash, сессия (72 Б) |
| `0x04` | `LIST` | Постраничный список `EspbMgrModuleStatus` (48 Б/элемент) |
| `0x10..0x13` | `UPLOAD_BEGIN/CHUNK/COMMIT/ABORT` | Потоковая запись `.espb` в `espb_src` |
| `0x20..0x23` | `RAM_BEGIN/CHUNK/COMMIT_RUN/ABORT` | Загрузка `.espb` в RAM и запуск (`ONESHOT`/`RESIDENT`, `INTERP`/`JIT`/`AOT`) |
| `0x30` | `UPSERT` | Запись/обновление packed `EspbMgrManifestEntry` (100 байт, LE) |
| `0x31` | `SET_FLAGS` | `set_mask` / `clear_mask` (`ENABLED`, `AUTO_START`, `QUARANTINE`) |
| `0x32` | `REMOVE` | Удаление (`REMOVE_AOT_CACHE`, `REMOVE_CASCADE`) |
| `0x40..0x42` | `START` / `STOP` / `STOP_ALL` | Запуск/остановка (с `CASCADE` и аргументами) |
| `0x43` | `SWITCH` | Переключение `old_id -> new_id` (`PERSIST`, `ROLLBACK`, `CASCADE`) |
| `0x44` | `ACTIVATE_SET` | Переключение набора/профиля с сохранением общих провайдеров |
| `0x45` | `RUN_SEQUENCE` | Запуск всех `ENABLED && AUTO_START && !QUARANTINE` |
| `0x46` | `CALL_EXPORT` | Вызов экспортированной функции активного модуля |
| `0x47` | `REBOOT` | Программная перезагрузка через `reboot` callback (требует авторизации) |

### Коды статусов (`EspbCtlStatus`)

`0x00 OK`, `0x01 INVALID`, `0x02 UNSUPPORTED`, `0x03 UNAUTHORIZED`, `0x04 NOT_FOUND`, `0x05 BUSY_REFCOUNT`, `0x06 BUSY_STATE`, `0x07 NO_SPACE`, `0x08 NO_MEM`, `0x09 CRC`, `0x0A BAD_MAGIC`, `0x0B RUNTIME`, `0x0C OVERFLOW`, `0x0D ROLLBACK_FAILED`.

## Отложенные задачи

1. **Группы системных функций в `components/espb/symbols/idf_fast.sym`:** будут оформлены через SDK Configuration (`Kconfig`) по основным компонентам и системным функциям ESP-IDF с привязкой к версии ESP-IDF (с сохранением индексов через `ESPB_SYM_OPT`).
2. **Транспортные адаптеры:** `espb_ctl_tcp` (Wi-Fi/Ethernet), `espb_ctl_ble` (NimBLE GATT), `espb_ctl_uart`.
3. **Консольная утилита (CLI / Python):** опциональный скриптовый клиент для CI и автоматизации (GUI уже реализован в `projects/ESPB_Desktop_Client` поверх `Espb.ControlClient.dll`).

## Безопасность и откат транзакций (`espb_mgr_ctl`)
- По умолчанию при `auth == NULL` изменяющие команды **отклоняются** (`ESPB_CTL_ERR_UNAUTHORIZED`). Для локальных/доверенных каналов требуется явный opt-in `allow_unauthenticated = true`.
- Каждая команда проверяется в `auth(ctx, cmd, module_id)` по фактическому `module_id`:
  - `UPLOAD_CHUNK`/`UPLOAD_COMMIT`/`UPLOAD_ABORT` — по `flash_module_id` текущей сессии;
  - `RAM_CHUNK`/`RAM_COMMIT_RUN`/`RAM_ABORT` — по `ram_module_id` текущей сессии;
  - `SWITCH` — по обоим ID (`old_id` и `new_id`);
  - `ACTIVATE_SET` — по каждому `ids[i]` (и `0`, если список пуст или задан `STOP_OTHERS`).
- При ошибке `SWITCH`/`ACTIVATE_SET` возвращается диагностический payload `[orig_status:1][rollback_attempted:1][rollback_ok:1][active_count:1][failed_module_id:4][active_ids:active_count*4]`. Если откат не удался, код ответа кадра — `ESPB_CTL_ERR_ROLLBACK_FAILED` (`0x0D`).

## Кооперативная остановка фоновых задач (`Worker Drain`)

- Команды `STOP`, `STOP_ALL`, `SWITCH`, `REMOVE` и `ACTIVATE_SET` перед выгрузкой кода выставляют флаг остановки (`ESPB_STOP_*`) и однократно вызывают опциональный callback-слот `ESPB_CONTRACT_SLOT_STOP` (`0xFF00`).
- Если у модуля есть зарегистрированные фоновые задачи (`espb_c_worker_enter()`), менеджер ждёт их завершения до `EspbMgrConfig.stop_timeout_ms` (по умолчанию `2000 мс`).
- При истечении таймаута слот сохраняется в памяти (без вызова `deinit_name()` и без освобождения кода), а клиент получает статус `ESPB_CTL_ERR_BUSY_STATE` (`0x06`). Подробный контракт и шаблоны для модулей — в [CONTRACTS.md](CONTRACTS.md).
