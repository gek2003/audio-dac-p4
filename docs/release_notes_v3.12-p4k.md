# Релиз-ноты v3.12-p4k (07.12.2026)

## P1-6 — закрыт: OTA сопроцессора C6

Механизм slave OTA (esp-hosted, RPC-цепочка begin → write → end → activate,
метод Partition OTA) подтверждён на железе дважды подряд.

**Что было сделано:**

1. **Фикс чанка** (mcu_host/components/ota_partition/ota_partition.c):
   `#include "eh_host_cp_ota.h"` и `CHUNK_SIZE = EH_HOST_CP_OTA_CHUNK_MAX` (1488 Б —
   бюджет RPC-канала: 1536 − 20 − 12 − 16). Прежняя константа 1500 превышала лимит
   на 12 Б, и первый write отбивался мгновенно `ESP_FAIL` ещё до шины. Оверрайд
   через `#ifndef` сохранён.

2. **Вторая причина первого отказа** (вскрыта по ходу прогонов): в партиции
   `slave_fw` лежал не app-образ, а дамп флеша C6 — парсер «видел» только
   загрузочную часть (22112 Б, 3 сегмента в SRAM), у загрузчика нет app_desc, и
   вместо версии парсер вытащил мусор по фиксированному смещению. Ошибка
   `ESP_ERR_OTA_SPI_MODE_MISMATCH` (0x1508) приходила от слейва на валидации
   заголовка первого чанка — страховка IDF, сработавшая раньше порчи.

3. **Замена источника:** `tools/our_bt.bin` → `slave_fw_bin/network_adapter_esp32c6.bin`,
   прямая запись `esptool write-flash 0x5f0000` (1 150 304 Б, хеш сошёлся), далее —
   штатный OTA-цикл.

**Результат прогона (дважды):** desc распознан честно
(`version='c661544-dirty'`, `project='eh_cp_wifi_sta'`, 5 сегментов),
`Sent 1150320 bytes` (774 чанка: 773×1488 + 76), «Slave firmware version: 3.1.0»,
activate, рестарт хоста для resync — без ошибок.

**Открытые следствия (не блокеры, перенесены в план P1-6):**

- capabilities C6 сменились 0x0d (WLAN + HCI-over-SDIO + BLE) → 0x01 (только WLAN):
  в our_bt BT не заявлен. Проверить BLE-рекламу «ESP32-P4-mediacenter»; если BLE
  нужен — включить BT в сборке cp_c6 или вернуть network_adapter с BT;
- тест-пример host_performs_slave_ota гоняет OTA при каждой загрузке хоста — в
  основном приложении запускать OTA по требованию;
- укрепление парсера: требовать валидный app_desc (magic 0xABCD5432) до отправки,
  обрабатывать ext-заголовок, вернуть проверки версий (PROJECT_VER в cp_c6).

## P2-7 — каркас UAC2 (фаза 2, код не применён)

- `tools/uac2_descriptors.c`: multi-rate Clock Source (GET_RANGE/GET_CUR/SET_CUR),
  alt-настройки по семействам 44,1/48 кГц; в черновике исправлены wMaxPacketSize
  alt-44,1 (353 → 360), обрезанный device descriptor (13 → 18 Б), bNumInterfaces,
  C++-синтаксис, валидация SET_CUR по явным таблицам.
- Описание фазы: `docs/USB_Audio_Class_2.pdf` (векторная кириллица, PT Sans,
  тактирование путь A/B, feedback-таблица, питфоллы, телефон-полигон).

## P2-8 — DLNA-рендерер (план фазы 2, код не начат)

- План добавлен в docs/code_review_plan.md и README (§12): SSDP + SOAP
  (AVT/CM/RCS) поверх существующего httpd; интеграция на decoder_* и
  es9039_set_volume_db через тот же путь громкости, что UI и веб-пульт.
- Скелет ревизирован до кода: soap_response-заглушка, опечатка
  httpd_resp_sendstr_chunk, несуществующий HTTP_SUBSCRIBE (→ GET 501), баг
  LOCATION (чужой IP из M-SEARCH/NOTIFY), порт 0 вместо 1900.
- Первый риск: multicast до lwIP на мосту P4↔C6 — пассивный тест шага 1
  (tools/test_dlna.py) до всех остальных шагов.

## Документация

- README: «Изменения v3.12-p4k», статус §9 (Copro OTA закрыт), новый §12 (DLNA).
- План: P1-6 закрыт с результатами и следствиями; P2-8 добавлен; таблица E
  обновлена (P1-6 ✅, P2-7 🔧 каркас, P2-8 🟡 план); история G дополнена.
- HANDOFF: открытые задачи синхронизированы; строка о прогоне в «Статус сборки».

## Обновление репозитория

Архив audio-dac-p4-3.12-p4k.zip распаковать поверх клона (с заменой файлов),
затем:

    git add -A
    git commit -m "P1-6 closed: OTA C6 end-to-end (chunk fix + app image source); P2-7 UAC2 skeleton + PDF; P2-8 DLNA plan"
    git tag -a v3.12-p4k -m "v3.12-p4k — OTA C6 закрыт; каркас UAC2; план DLNA"
    git push origin main --follow-tags

Тег можно вешать: OTA-механизм доказан. Следствия P1-6 (BLE, OTA-по-требованию,
парсер) — отдельные пункты плана, релиз не блокируют.
