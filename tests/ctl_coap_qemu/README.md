# ESPB Control over CoAP (QEMU OpenETH / Hardware Wi-Fi)

Тестовый проект, повторяющий сетевую схему из `ZtLiteESP`:
- **`CONFIG_ETH_USE_OPENETH=y`** (по умолчанию) — виртуальный Ethernet `open_eth` (PHY DP83848C @ 1) в QEMU через slirp.
- **`CONFIG_ETH_USE_OPENETH=n`** — Wi-Fi Station (`esp_wifi`) на реальной плате (SSID/пароль задаются через `menuconfig` → `ESPB CoAP Demo Network`).

## Запуск в QEMU с пробросом CoAP (UDP 5683)

```bash
idf.py set-target esp32
idf.py build
idf.py merge-bin -o build/qemu_flash.bin --flash_mode dio --flash_size 4MB
truncate -s 4M build/qemu_flash.bin

qemu-system-xtensa -nographic -machine esp32   -drive file=build/qemu_flash.bin,if=mtd,format=raw   -nic user,model=open_eth,hostfwd=udp::5683-:5683
```

После строки `ESPB_COAP_READY port=5683 path=/ctl`:

```bash
python3 coap_ctl_client.py --host 127.0.0.1 --port 5683 selftest
```

Либо подключиться из `ESPB_Desktop_Client` через библиотеку `Espb.ControlClient.dll` (`CoapUdpTransport("127.0.0.1", 5683)`).

> Для реальной эксплуатации выключите `CONFIG_ESPB_DEMO_ALLOW_UNAUTH_CTL` и передавайте `auth` callback в `EspbCtlCoapConfig`.
