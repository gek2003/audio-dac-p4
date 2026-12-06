v3.12-p4j (06.12.2026) — WiFi и BT подняты на сопроцессоре C6.
- Сопроцессор ESP32-C6 заведён через ESP-Hosted 3.1.0 (транспорт SDIO):
  хост (ESP32-P4) получает Wi-Fi STA/AP и BLE через RPC-канал;
  копроцессор виден в эфире как "ESP32-P4-mediacenter".
- Wi-Fi: скан сетей из UI, подключение, IP по DHCP — рабочие.
- BT: NimBLE-стек поднят, advertising и подключение — рабочие.
- Сопроцессорные проекты добавлены в репозиторий:
  cp/ — прошивка C6 (ESP-IDF 6.1, target esp32c6),
  mcu_host/ — хост-сборка с esp-hosted (target esp32p4),
  c6_flasher/ — первичная прошивка C6 по UART (esp-serial-flasher).
  Bin-образ копроцессора включён (mcu_host slave_fw); mcu_host/sdkconfig
  не публикуется (генерируется из sdkconfig.defaults, может содержать креды).
- OTA сопроцессора (P1-6): диагноз установлен, фикс НЕ применён —
  ota_partition шлёт чанки по 1500 Б, лимит RPC-канала 1488 Б
  (1536 - 20 - 12 - 16); первый write мгновенно падает ESP_FAIL.
  Лечение (после тега): CHUNK_SIZE = EH_HOST_CP_OTA_CHUNK_MAX в
  ota_partition.c, пересборка mcu_host. См. docs/code_review_plan.md (P1-6).
- Документация синхронизирована: README.md (раздел 9, Copro OTA),
  docs/code_review_plan.md (P1-6), HANDOFF_brief.md (06.12.2026).
- .gitignore дополнен путями сборки cp/, mcu_host/, c6_flasher/.
Заменяет тег v3.12-p4i (в нём WiFi/BT на C6 ещё не были подняты).
Как обновить: прошить через OTA (POST /api/ota) или idf.py -p COM5 flash
monitor; откат — на предыдущий релиз v3.12-p4i.
