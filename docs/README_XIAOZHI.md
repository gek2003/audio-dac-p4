# Ассистент Xiaozhi на устройстве

## Что добавлено
- **Компонент `xiaozhi_client`** (`components/xiaozhi_client/`): WebSocket-клиент
  протокола Xiaozhi v1 (hello/listen/tts/stt), Opus 16 кГц mono 60 мс
  (uplink 24 кбит/с — `CONFIG_XZ_OPUS_BITRATE`), FSM
  `IDLE→CONNECTING→READY→LISTENING/SPEAKING`, очередь TTS (~1.4 с),
  эхоподавление через **esp-sr AFE** (`AFE_TYPE_VC`, формат `MR`).
- **Клиентский VAD (push-to-talk)**: кнопка «Разбудить» открывает микрофон
  (`listen start, mode manual`), кадры Opus шлются только когда речь есть
  (RMS-порог `CONFIG_XZ_PTT_RMS_THR`), конец фразы — по паузе
  `CONFIG_XZ_PTT_SILENCE_MS` (1200 мс) или лимиту 30 с. Повторное нажатие — стоп;
  во время озвучки нажатие прерывает TTS и сразу слушает.
- **Пауза плеера**: при LISTENING/SPEAKING вызывается `decoder_pause()`,
  при возврате в READY — `decoder_resume()` (штатные хуки из `audio_pipeline.h`,
  сами разбираются с радио и native-DSD).
- **Страница «Ассистент»** (`ui_ai_page.c`) + плитка на главном экране
  (10-я плитка, сетка 5×2 становится полной) + иконка `ui_icon_ai` (88×88).

## Режим AFE
`CONFIG_XZ_AFE_HIGH_PERF` (по умолчанию **y**) → `AFE_MODE_HIGH_PERF` — лучше
эхоподавление/шумодав, но больше нагрузки на CPU (на P4 ок: AFE живёт в задачах
компонента). Если появились пропуски звука в плеере — переключите на
`AFE_MODE_LOW_COST` (`idf.py menuconfig → Xiaozhi client`).

## Push-to-talk и пороги
Порог RMS завязан на гейн микрофона (ES7210, gain 30 dB): если речь не
детектируется — снизьте `CONFIG_XZ_PTT_RMS_THR` (сейчас 1400), если срабатывает
от фона — поднимите. Пауза конца фразы 1200 мс — комфортная для диалога;
для быстрых команд можно снизить до 600–800 мс.

## Конфигурация (NVS `xz_cfg`)
На странице «Ассистент»: **Адрес сервера** (`wss://api.tenclass.net/xiaozhi/v1/`
по умолчанию) и **Токен доступа** (получается на xiaozhi.me при привязке
устройства). Кнопка «Сохранить» пишет в NVS, «Подключить» — открывает сессию.

## Сборка
1. Скопировать `components/xiaozhi_client/` в корень проекта, `ui_ai_page.c/.h`,
   `ui_icon_ai.c` — в `main/`.
2. Применить патчи (см. `patches/PATCHES.md`) — **или** прислать архив проекта:
   пересоберу патчи машинно (`diff -u`), сверив якоря на фактических исходниках.
3. `idf.py add-dependency` подтянет `esp-sr`, `esp_websocket_client`, `78/opus`
   (см. `idf_component.yml`).
4. `idf.py menuconfig`: в разделе «Xiaozhi client» выбрать режим AFE и пороги VAD.

## Проверено и не проверено
- Логика FSM/протокола/PTT — сверена по протоколу v1; сигнатуры esp-sr
  (`esp_afe_sr_create`, `get_feed_chunksize`/`get_fetch_chunksize`, `feed`/`fetch`,
  `afe_config_init`) — совпадают с ожидаемыми.
- Компиляция в реальном окружении **не выполнялась** (нет toolchain в контейнере).
- Сверено по фактическим исходникам: масштаб `int16→int32` в `es_ai_assist_write` —
  `<<16` (формат совпадает с `decoder.c`); `decoder_pause()/decoder_resume()` есть
  в `audio_pipeline.h` — хуки плеера подключаются напрямую; хук референса AEC
  ставится **после** усиления fallback-пути, чтобы референс совпадал с играющим звуком.
- `managed_components` в zip проекта нет: при сборке `idf.py` подтянет зависимости
  по `idf_component.yml`; если версия `esp_websocket_client` старше 1.2, поле
  `headers` в конфиге замените на `auth`/свои заголовки.

---

**Примечание (P2-24, 25.12.2026).** Ref-хук AEC (`xz_ref_feed`) временно
отключён: активирует AEC-путь AFE, конкурирующий с декодером за CPU1 —
деградация звука и экрана. Вернуть после неблокирующего кольца референса,
см. docs/TODO_radio_network.md.
