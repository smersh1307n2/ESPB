# ESPB Control over CoAP (QEMU OpenETH / Hardware Wi-Fi)

Тестовый проект, повторяющий сетевую схему из `ZtLiteESP`:

- **`CONFIG_ETH_USE_OPENETH=y`** (по умолчанию) — виртуальный Ethernet `open_eth` (PHY DP83848C @ 1) в QEMU через slirp.
- **`CONFIG_ETH_USE_OPENETH=n`** — Wi-Fi Station (`esp_wifi`) на реальной плате (SSID/пароль задаются через `menuconfig` → `ESPB CoAP Demo Network`).

## Безопасность по умолчанию (fail-closed)

- `CONFIG_ESPB_DEMO_ALLOW_UNAUTH_CTL` и `CONFIG_ESPB_DEMO_LAB_AUTH_POLICY` по умолчанию **выключены** (`default n`) и доступны только при `CONFIG_ETH_USE_OPENETH=y`.
- Без `auth` callback и без явного `allow_unauthenticated = true` изменяющие команды `espb_mgr_ctl` отклоняются с `ESPB_CTL_ERR_UNAUTHORIZED` (`0x03`).
- Сервер `espb_ctl_coap` требует RFC 7252 CoAP Option `12` (`Content-Format = 42`, иначе `4.15 Unsupported Content-Format`) и отклоняет неизвестные критические опции (`4.02 Bad Option`).

## Запуск в QEMU с пробросом CoAP (UDP 5683)

Для E2E-проверки в QEMU используется `sdkconfig.qemu-e2e.defaults` (включающий `demo_lab_auth_cb` с запретом sentinel ID `0xDEAD0001`):

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.qemu-e2e.defaults" set-target esp32
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.qemu-e2e.defaults" build
idf.py merge-bin -o qemu_flash.bin --fill-flash-size 4MB
qemu-system-xtensa -nographic -machine esp32 \
  -drive file=build/qemu_flash.bin,if=mtd,format=raw \
  -nic user,model=open_eth,hostfwd=udp::5683-:5683
```

После строки `ESPB_COAP_READY port=5683 path=/ctl`:

```bash
python3 coap_ctl_client.py --host 127.0.0.1 --port 5683 selftest
python3 coap_ctl_client.py --host 127.0.0.1 --port 5683 e2e-aot --espb-root ../..
```

Сценарий `e2e-aot` проверяет:
1. Отрицательные CoAP-тесты (`4.02 Bad Option`, `4.15 Unsupported Content-Format`) и отказ авторизации (`0xDEAD0001` → `UNAUTHORIZED`).
2. Чистое начальное состояние, загрузку `contract_provider.jit.espb` + `contract_consumer.jit.espb`, компиляцию в `espb_aot` и выполнение контракта.
3. Отзывчивость CoAP-менеджера (`PING`, `CALL_EXPORT`, разовый `RAM_COMMIT_RUN`) при активных модулях.
4. Команду `REBOOT` (`0x47`), автозапуск сохранённых модулей во втором цикле загрузки строго из `espb_aot` XIP (`ESPB_MGR_EXEC_AOT_XIP_ONLY`), `STOP` / `ACTIVATE_SET` / каскадное удаление `REMOVE`.

Либо подключиться из `ESPB_Desktop_Client` через библиотеку `Espb.ControlClient.dll` (`CoapUdpTransport("127.0.0.1", 5683)`).


## Full external Manager regression (46 modules)

`run_external_regression.py` validates the Manager through the public CoAP upload path. The firmware does **not** embed the regression `.espb` files: the client uploads the 26 core modules plus 20 Interpreter/JIT microbenchmarks, verifies their execution, reboots the device, and confirms that all 46 manifest entries and module blobs survived in Flash.

For the dedicated QEMU configuration, build with `sdkconfig.external_regression.defaults` in addition to `sdkconfig.defaults`:

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.qemu-e2e.defaults;sdkconfig.external_regression.defaults" set-target esp32
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.qemu-e2e.defaults;sdkconfig.external_regression.defaults" build
python3 run_external_regression.py --host 127.0.0.1 --port 5683 --timeout 120
```

The QEMU invocation must expose the OpenETH CoAP UDP port (`hostfwd=udp::5683-:5683`). The same firmware is also built for `esp32c3`; the external network regression runs on ESP32 QEMU because the ESP32-C3 QEMU target does not provide the OpenETH device used by this test.
