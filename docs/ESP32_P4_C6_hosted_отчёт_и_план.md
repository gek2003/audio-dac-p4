# ESP32-P4 + ESP32-C6 (esp-hosted): восстановление копроцессора — отчёт и план работ

**Дата:** 06.12.2026 (сессия 05–06.12.2026)
**Проект:** `C:\audio_dac_p4`
**Статус:** ✅ копроцессор восстановлен, host и coprocessor синхронизированы (3.1.0 = 3.1.0)

---

## 1. Краткий итог

ESP32-C6 (копроцессор) находился в состоянии бесконечного WDT-цикла (битая/несовместимая прошивка).
Собрана новая прошивка esp-hosted CP 3.1.0 (Wi-Fi + BT/VHCI, транспорт SDIO), прошита по UART
через флешер c6_flasher, проверена диагностика (тест B — успех), после чего хост ESP32-P4
успешно поднял SDIO-транспорт и подтвердил совпадение версий.

Ключевые строки лога хоста (финальная проверка):

```
eh_init_evt: chip=0x0d (esp32c6) fw=0x00030100 caps=0x01 ext=0x00024010
eh_init_evt: RPC version negotiated: V2
eh_init_evt: esp-hosted fw versions: host=3.1.0 coprocessor=3.1.0 (match)
host_performs_slave_ota: Versions compatible - OTA not required
```

---

## 2. Окружение

| Компонент | Значение |
|---|---|
| Хост | ESP32-P4, rev v3.2, 400 МГц, 8 МБ flash |
| Копроцессор | ESP32-C6 (chip id 0x0d), 4 МБ flash |
| ESP-IDF | v6.1 |
| Python (venv) | `C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe` |
| esp-hosted | 3.1.0 (EH-3.1.0) |
| COM-порт | COM4 |
| Каталоги | `cp` (сборка CP), `c6_flasher` (UART-флешер на P4), `mcu_host` (хост-приложение), `tools` |

Разбиение флеша P4: `ota_0`/`ota_1` по 0x200000, `slave_fw` @ 0x5F0000 (0x200000) — туда
заливается бинарь копроцессора для OTA.

---

## 3. Что было сделано

### 3.1 Конфигурация копроцессора (C:\audio_dac_p4\cp)

1. Лог-уровень выставлен на Debug: `CONFIG_LOG_DEFAULT_LEVEL=4`.
2. Включён Bluetooth чипа: `CONFIG_BT_ENABLED=y`, Host = **Bluedroid (Dual-mode)**,
   Controller = Enabled (остальное — по умолчанию).
3. Это сняло зависимость, и включилась BT-фича esp-hosted:
   `CONFIG_ESP_HOSTED_CP_FEAT_BT=y`, `CONFIG_ESP_HOSTED_CP_BT_CTRL_VHCI=y` (HCI-режим —
   доставка HCI через hosted-транспорт; отдельного пункта «HCI» в меню нет).
4. Транспорт подтверждён: `CONFIG_EH_TRANSPORT_CP_SDIO=y`, режим SW_AGGR, High Speed,
   пины слейва CMD=18, CLK=19, D0–D3=20–23 (дефолт esp-hosted для C6).
5. Фичи, оставленные выключенными (сознательно): Network Split, Peer Data Transfer,
   GPIO Expander, Debug Utilities, External Coexistence, CLI Shell, OpenThread RCP.
6. Проект собран: `idf.py build`. Итоговое имя приложения — `eh_cp_wifi_sta` (имя задаётся
   примером, а не набором фич; оригинальный бинарь назывался `eh_cp_bt_wifi_hosted_hci_mcu`.
   На работу не влияет — хосту важна версия и транспорт, не имя файла).

### 3.2 Сборка и артефакты

```powershell
idf.py merge-bin -o merged_flash.bin
Copy-Item -Force build\merged_flash.bin C:\audio_dac_p4\tools\network_adapter_esp32c6.bin
Copy-Item -Force build\merged_flash.bin C:\audio_dac_p4\c6_flasher\main\network_adapter_esp32c6.bin
Copy-Item -Force build\merged_flash.bin C:\audio_dac_p4\mcu_host\components\ota_partition\slave_fw_bin\network_adapter_esp32c6.bin
& C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe -m esptool --chip esp32c6 image-info C:\audio_dac_p4\tools\network_adapter_esp32c6.bin
```

- PowerShell-нюанс: `copy /Y` — синтаксис cmd; в PowerShell использовать `Copy-Item -Force`.
- Бинарь копроцессора лежит в трёх местах: для флешера, для встроенной OTA-партции хоста и в tools.

### 3.3 Прошивка C6 через c6_flasher

- Перед запуском из сессии PowerShell убрана переменная окружения `IDF_TARGET=esp32c6`
  (осталась от сборки CP и конфликтовала с проектом флешера под P4):
  `Remove-Item Env:\IDF_TARGET`.
- Подключение: жёлтый/белый провода на J7, синий прижат лентой.
- `idf.py -p COM4 flash monitor` из `C:\audio_dac_p4\c6_flasher`.
- Диагностика флешера (тесты A/B/C):
  - до прошивки: тест B показывал WDT-цикл (старое состояние);
  - после прошивки: `ГОТОВО: прошивка 3.1.0 записана в C6 по адресу 0x0`;
  - после RESET: и тест A, и тест B показывают нормальный старт —
    `2nd stage bootloader`, `Project name: eh_cp_wifi_sta`, `ESP-Hosted Firmware version :: EH-3.1.0`,
    `Transport used :: SDIO only`, инициализация `SDIO_SLAVE`. **Критерий теста B выполнен.**
- Предупреждения флешера «Нет ответа: проверьте провода TX<->RX, GND, IO9» ПОСЛЕ записи —
  ожидаемы: новая прошивка CP общается по SDIO, а не по протоколу флешера на UART1.

### 3.4 Хост (mcu_host) и финальная проверка

- `idf.py -p COM4 flash monitor` из `C:\audio_dac_p4\mcu_host`.
- Встроенный OTA-механизм сам выбрал и залил наш бинарь в партицию `slave_fw` @ 0x5F0000.
- Результат: SDIO 4-bit 40000 kHz, card init success, RPC V2, версии совпали,
  OTA не потребовался, `ESP-Hosted initialized successfully`.

---

## 4. Текущее состояние (подтверждено)

- ✅ C6 загружает esp-hosted 3.1.0 стабильно (WDT-цикл устранён).
- ✅ SDIO-транспорт поднят и на слейве, и на хосте; SW_AGGR согласован (буферы 15872B).
- ✅ RPC V2 согласован; версии host=3.1.0 / coprocessor=3.1.0 — совпадение.
- ✅ Встроенная OTA хоста кладёт бинарь CP в `slave_fw` и при совпадении версий её пропускает.
- ⚠️ В согласованном списке extended features пока только `WLAN` и `AUX interface` —
  BT-фича в переговорах НЕ заявлена. Ожидаемо: BT-фича esp-hosted на стороне ХОСТА не включена.

---

## 5. Наблюдения и риски

1. **BT на хосте не включён.** Копроцессор BT умеет (VHCI в конфиге есть), но хост в
   ext-caps получает только WLAN+AUX. Пока BT-фича esp-hosted не включена в конфиге mcu_host,
   Bluetooth через копроцессор работать не будет.
2. **Имя приложения.** Наш CP-бинарь называется `eh_cp_wifi_sta` (имя из примера).
   Если для регрессии/сравнения с оригиналом потребуется точное имя
   `eh_cp_bt_wifi_hosted_hci_mcu` — это правка имени проекта в CP-примере, не фич.
3. **Разница в логах пинов SDIO.** Слейв логирует CMD=18/CLK=19, хост — CLK=18/CMD=19.
   Инициализация прошла успешно, так что фактическая разводка верна; вероятно, различие —
   в соглашении об именах логов. При проблемах с SDIO в будущем проверить в первую очередь.
4. **IDF 6.1 vs оригинальная сборка (5.5.6).** Всё собралось и заработало, но при будущих
   обновлениях esp-hosted стоит помнить о разнице версий IDF.
5. **Переменная IDF_TARGET** в сессии PowerShell склонна «переезжать» между проектами —
   перед сборкой/прошивкой другого проекта проверять/снимать (`Remove-Item Env:\IDF_TARGET`).

---

## 6. План работ (дальше)

### Шаг 1. Функциональная проверка Wi-Fi
- Прогнать пример со сканированием/подключением Wi-Fi на mcu_host — убедиться, что
  SDIO-канал шустрит не только на хендшейке (RPC, DHCP и т.д.).

### Шаг 2. Bluetooth через копроцессор (если цель)
- В mcu_host: `idf.py menuconfig` → поиск по `EH_BT`/`BT` → включить BT-фичу esp-hosted.
- Пересобрать, перешить хост; в логе переговоров ожидать появление BT в extended features.
- Проверить: HCI-трафик идёт через SDIO, стек на P4 видит контроллер C6.

### Шаг 3. Стресс/стабильность
- Нагрузка Wi-Fi (трафик) + BT одновременно — проверить coexistence и устойчивость SDIO.
- Несколько циклов RESET/перепрошивки — убедиться в повторяемости старта (нет возврата WDT).

### Шаг 4. Обновление документации проекта
- Зафиксировать в README/инструкции проекта: сборка CP из примера с включённым BT,
  расположение артефактов, процедура прошивки через c6_flasher, контрольные маркеры логов.

---

## 7. Полезные команды (шпаргалка)

```powershell
# Контроль конфига CP
Select-String -Path sdkconfig -Pattern "CONFIG_BT_ENABLED|ESP_HOSTED_CP_BT|ESP_HOSTED_CP_FEAT_BT|EH_TRANSPORT"

# Сборка CP
idf.py build
idf.py merge-bin -o merged_flash.bin

# Проверка образа
& C:\Espressif\tools\python\v6.1\venv\Scripts\python.exe -m esptool --chip esp32c6 image-info C:\audio_dac_p4\tools\network_adapter_esp32c6.bin
# Маркеры: App version 3.1.0; первый образ — bootloader

# Прошивка CP через флешер (провода на J7)
cd C:\audio_dac_p4\c6_flasher ; idf.py -p COM4 flash monitor

# Хост + встроенная OTA для CP
cd C:\audio_dac_p4\mcu_host ; idf.py -p COM4 flash monitor
```

Контрольные маркеры успешного старта C6: `2nd stage bootloader`, `ESP-Hosted Firmware version :: EH-3.1.0`,
`Transport used :: SDIO only`, `SDIO_SLAVE: Using SDIO interface`.
Контрольный маркер хоста: `esp-hosted fw versions: host=3.1.0 coprocessor=3.1.0 (match)`.

---

## 8. Сессия 07–08.12.2026: BT через копроцессор и BLE GATT

**Дата:** 08.12.2026 (сессия 07–08.12.2026)
**Статус:** ✅ BT работает, BLE GATT-сервис зарегистрирован и рекламируется; команды клиентом ещё не прогнаны.

### 8.1 Сделано (проверено на железе)

- BT через копроцессор (закрывает Шаг 2 раздела 6): в sdkconfig.defaults слейва
  включены `CONFIG_ESP_HOSTED_CP_FEAT_BT=y` и `CONFIG_BT_CTRL_HCI_MODE_VHCI=y`.
  Лог хоста: `caps=0x0d`, `HCI over SDIO`, `BLE only`,
  `esp_hosted_bt_nimble: NimBLE bound to hosted HCI`.
- OTA слейва переведена на skip-цикл: `CONFIG_OTA_VERSION_CHECK_SLAVEFW_SLAVE=y`
  на хосте; версия слейва возвращена с 3.1.0-bt1 на 3.1.0. Схема принудительного
  апдейта 3.1.0-btN — в комментариях cp/CMakeLists.txt.
- GATT-сервис медиацентра (mcu_host/main/main.c, блок «BLE: GATT-периферия»):
  CMD-чара `01FF…` (Write/Write No Rsp/Read) с опкодами 01 play / 02 pause /
  03 toggle / 04 next / 05 prev / 10+vol (0–100) / 20 статус; STATUS-чара `02FF…`
  (Read/Notify, формат [state, volume], state 0/1/2); SUBSCRIBE-хук с мгновенным
  notify текущего статуса; сброс подписки при disconnect.
- Ошибка регистрации GATT устранена: из таблицы убран явный CCCD-дескриптор —
  NimBLE добавляет CCCD сам для NOTIFY/INDICATE-чар. С ручным дескриптором —
  `ble_gatts_count_resources rc=3` (BLE_HS_EINVAL) и «GATT service registration failed».
- Финальный лог старта чистый: OTA not required → Wi-Fi OK (IP 192.168.1.25) →
  `NimBLE init done` → `ble: advertising as "ESP32-P4-mediacenter"`.

### 8.2 Дополнение к наблюдениям (раздел 5)

6. Явный CCCD-дескриптор в `ble_gatt_svc_def` не нужен — рушит подсчёт ресурсов (rc=3).
7. Системное меню Bluetooth телефона не подключает BLE GATT-устройства (пытается
   сопрягать как классическое аудио). Нужен GATT-клиент; на телефоне nRF Connect
   недоступен (AppGallery/RuStore) — тест делаем с ноутбука (bleak).
8. `.gitignore`: `ble_test_venv/` игнорировать, а `ble_test/` со скриптом коммитить.

### 8.3 Следующий шаг (при возвращении)

1. Прогнать команды клиентом: `python -m venv C:\audio_dac_p4\ble_test_venv`,
   `pip install bleak`, затем
   `C:\audio_dac_p4\ble_test_venv\Scripts\python C:\audio_dac_p4\ble_test\test_gatt.py`.
   Ожидание: в консоли `notify: state=… volume=…`; в мониторе `ble: connected`,
   `ble: cmd op=0x01`, `media: play` и т. д.
2. Подключить аудио-движок (I2S/ES9039Q2M) к `media_*` заготовкам main.c
   (маркеры TODO в блоке «Медиа-контроллер»).
3. Зарядить статус-модель: state/volume из реального плеера → `stat_notify()`;
   пределы громкости согласовать с DAC.
4. Затем — Шаг 3 раздела 6 (Wi-Fi+BT одновременно), фирменные UUID,
   опционально пейринг/шифрование GATT.
