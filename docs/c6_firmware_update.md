# Обновление прошивки ESP32-C6 (сопроцессор Wi-Fi/BT)

## Контекст

Плата Waveshare ESP32-P4-WIFI6-Touch-LCD-5: радио (Wi-Fi 6 + BLE) вынесено на
ESP32-C6, связанный с P4 по SDIO (CLK=18, CMD=19, D0=14, D1=15, D2=16, D3=17,
RESET=GPIO54). Хост-сторона — esp_wifi_remote поверх ESP-Hosted 3.1.0.

Заводская прошивка C6 (версия `0.0.0`) не понимает RPC-протокол ESP-Hosted 3.1.0:
хост при инициализации видит `major version mismatch` и пытается выполнить OTA
через раздел `slave_fw` (метод Partition OTA, пример `host_performs_slave_ota`).
На заводской прошивке эта цепочка **не работает**: слейв молчит на запрос версии
и падает на первом записанном чанке (`Failed to write OTA chunk 0: ESP_FAIL`).
Раздел `slave_fw` при этом корректно заполнен образом 3.1.0 (1 472 032 байта) —
метод пригодится после того, как на C6 окажется прошивка, умеющая OTA.

## Проверенный способ прошивки C6

Два равнозначных пути (см. подробности в `c6_flasher/README.md`):

1. **Прошивальщик на самом P4** — проект `c6_flasher`: P4 через UART1
   (GPIO3 → J7 RX, GPIO5 → J7 TX) и BOOT-пин (GPIO2 → J7 IO9) шьёт C6 по
   ROM-протоколу (esp-serial-flasher). Нужны 3 Dupont-провода, адаптер не нужен.
2. **USB-UART адаптер** — классика: адаптер → J7, IO9 на GND при подаче питания,
   P4 в download-режиме (чтобы не дёргал GPIO54), затем
   `esptool --chip esp32c6 -p COMx write_flash 0x0 network_adapter_esp32c6.bin`.

Образ: цельный `network_adapter_esp32c6.bin` (bootloader + partition table +
приложение) из дистрибутива ESP-Hosted v3.1.0, адрес `0x0`.

## Проверка после прошивки

Монитор основного проекта должен показать согласованность версий:

```
I (xxxx) eh_init_evt: esp-hosted fw versions: host=3.1.0 coprocessor=3.1.0
```

и не содержать `major version mismatch`. После этого доступны: метод Partition OTA
для будущих обновлений C6 с хоста, нормальный Wi-Fi-стек и повышение скорости
SDIO-транспорта (SW aggregation на слейве).

## Мелочи, которые сэкономят время

- Скорость SDIO в логе хоста `40000 kHz` — дефолт; фактическая шина согласуется
  со слейвом (на заводской прошивке включался «compatible streaming mode»,
  после обновления — штатный).
- Запись `slave_fw` через esptool с ПК не выполняется автоматически командой
  `idf.py flash` — при необходимости вручную:
  `esptool --chip esp32p4 -p COM4 write_flash 0x5f0000 network_adapter_esp32c6.bin`.
- GPIO консоли P4 — 37/38, I2C тач/дисплей — GPIO7/8, automute DAC — GPIO4:
  эти пины нельзя занимать под вспомогательную периферию.
