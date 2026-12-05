# c6_flasher — прошивщик ESP32-C6 с самого ESP32-P4

Утилитарный проект для платы **Waveshare ESP32-P4-WIFI6-Touch-LCD-5**: прошивает
сопроцессор ESP32-C6 (Wi-Fi/BT-модуль) напрямую с P4 по UART, без внешнего
USB-UART адаптера. Используется библиотека
[esp-serial-flasher](https://github.com/espressif/esp-serial-flasher) v2.1.0.

## Зачем это нужно

На плате Wi-Fi/BT обслуживает ESP32-C6, подключённый к P4 по SDIO. Заводская
прошивка C6 имеет версию `0.0.0` и **не поддерживает OTA-RPC ESP-Hosted 3.1.0**:
пример `host_performs_slave_ota` находит раздел `slave_fw`, читает валидный образ
3.1.0, но проваливается на первом же RPC-запросе:

```
E (2102) eh_init_evt: major version mismatch — OTA coprocessor from host
W (7238) eh_host_feat_rpc: request: no response uid=2 msg_id=350 (5000 ms)
E (12658) ota_partition: Failed to write OTA chunk 0: ESP_FAIL
```

Единственный способ доставить прошивку 3.1.0 на «заводской» C6 — прошить его
напрямую через UART0. На плате для этого есть отдельный разъём **J7 (C6-UART)**.

## Проводка (3 Dupont-провода)

| P4 (40-pin гребёнка) | Разъём J7 | Назначение |
|---|---|---|
| GPIO3 | RX | UART1 TX прошивальщика |
| GPIO5 | TX | UART1 RX прошивальщика |
| GPIO2 | IO9 | BOOT C6 — вход в download-режим |

- **GND отдельным проводом не нужен** — P4 и C6 сидят на общем минусе платы.
- **GPIO54 (C6 EN) в проводке не участвует** — он уже разведён на плате;
  библиотека сама делает reset по полю `reset_pin`.
- GPIO4 не используем: занят automute ES9039Q2M (`ES9039_GPIO1_AUTOMUTE_PIN`).
- Питание платы — Type-C, адаптер/второй USB не требуется.

## Образ прошивки

Единственный экземпляр образа хранится в `../tools/network_adapter_esp32c6.bin`
(ESP-Hosted v3.1.0, проект `network_adapter`, target esp32c6: bootloader +
partition table + приложение слитно, шьётся на адрес `0x0`). В репозитории
дубля нет: на этапе конфигурирования CMake копирует его в `main/`
(`configure_file COPYONLY`) и вшивает в приложение через `EMBED_FILES`.
Складывать образ на SD/флешку отдельно не нужно.

## Сборка

```powershell
idf.py set-target esp32p4
idf.py build
```

`sdkconfig.defaults` задаёт:

- кастомную таблицу разделов из `partitions.csv` (раздел `factory` на 4 МБ —
  вшитый образ C6 объёмом ~1,5 МБ в дефолтный 1 МБ не влезает);
- размер флеша 8MB (`CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y`).

Итоговый размер приложения — около 1,7 МБ.

## Прошивка и запуск

```powershell
idf.py -p COM4 flash monitor
```

Библиотека сама дёргает BOOT (GPIO2) и RESET (GPIO54), входит в download-режим
C6 и пишет образ на `0x0`. Прогресс выводится каждые 10 %. Скорость ROM-загрузчика
115200 бод — вся прошивка занимает 3–5 минут, процесс не прерывать.

Ожидаемый лог:

```
c6_flasher: Образ C6: 1472016 байт
c6_flasher: Подключение к C6, попытка 1...
c6_flasher: C6 в download-режиме. Пишу прошивку на 0x0 ...
c6_flasher: Прогресс: 10% ... 100%
c6_flasher: ГОТОВО: прошивка 3.1.0 записана в C6 по адресу 0x0
```

## После прошивки

1. Снять провода, нажать RESET (или переподключить Type-C).
2. В основном проекте (`audio_dac_p4/mcu_host`): `idf.py -p COM4 monitor` —
   должно быть `esp-hosted fw versions: host=3.1.0 coprocessor=3.1.0`,
   без `major version mismatch`.

## Альтернатива: USB-UART адаптер

Если адаптер доступен, C6 можно прошить с ПК:

1. Адаптер TX → J7 RX, RX → J7 TX, GND → J7 GND; перемычка **IO9 → GND**.
2. P4 удерживать в download-режиме (зажать BOOT Key2, нажать-отпустить RESET) —
   иначе рабочая прошивка P4 дёрнет GPIO54 и выкинет C6 из download-режима.
3. Подать питание платы, снять перемычку IO9, прошить с ПК:

```powershell
esptool --chip esp32c6 -p COM5 -b 460800 write_flash 0x0 network_adapter_esp32c6.bin
```

## Устранение неполадок

| Симптом | Причина / решение |
|---|---|
| `C6 не отвечает на 115200` все 5 попыток | Проверить перекрёстность TX/RX (P4 TX → J7 **RX**) и посадку IO9 на GPIO2 |
| Прошивальщик пишет прогресс рывками/ошибки записи | Плохой контакт Dupont-провода; снизить нечего (ROM фикс 115200), пересадить провода |
| `app partition is too small` при сборке | Не применился `sdkconfig.defaults`: удалить `sdkconfig`, `idf.py set-target esp32p4`, пересобрать |
| `does not fit in configured flash size 2MB` | В `sdkconfig.defaults` отсутствует `CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y` |
| После прошивки всё ещё `coprocessor=0.0.0` | Провода не сняты / RESET не нажат; убедиться, что IO9 свободен при старте |
| Не найден образ прошивки C6: ...	| Проект c6_flasher вынесен из audio_dac_p4 — поправьте FW_BIN_SRC в main/CMakeLists.txt на реальный путь к tools/