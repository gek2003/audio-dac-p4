# PATCHES — патч 005 «Xiaozhi ассистент» (ПРИМЕНЁН)

Статус: все патчи 001–007 применены машинно (`diff -u` сверен по фактическим
исходникам), машинные diff-ы — в каталоге `diffs/*.diff`.

## Состав патча 005

**Новые файлы (из оверлея):**
- `components/xiaozhi_client/` — клиент ассистента: `xiaozhi_client.c` (задачи,
  WebSocket, состояния), `xz_afe.c` (AFE/AEC), `xz_opus.c` (Opus 16 кГц),
  `xz_protocol.c`, `xz_nvs.c`, `Kconfig`, `CMakeLists.txt`, `idf_component.yml`;
- `main/ui_ai_page.c`, `main/ui_ai_page.h` — страница ассистента (текстовая
  область через `ui_pub_textarea`, локализация через `ui_get_lang`);
- `main/ui_icon_ai.c` — иконка плитки 88×88 ARGB8888 (совместима с LVGL 9/8);
- `README_XIAOZHI.md` — настройка (`CONFIG_XZ_*`, сервер, URL).

**Изменённые файлы:**

1. `main/es_ai_codec.c/.h` —
   - `#include "xiaozhi_client.h"`;
   - `mic_task`: тестовый цикл разомкнут в `for(;;)` (без `t0`, финального лога
     и `vTaskDelete`); лог RMS раз в `ES_AI_MIC_LOG_MS`; после RMS левый канал RX
     int32 → int16 (`>>16`, с сатурация) → `xz_mic_feed(mono, frames)`;
   - создание задачи микрофона вынесено из-под `#if ES_AI_BOOT_TEST` (живёт при
     `has_adc`), тест-тон остался под флагом;
   - хук AEC-референса `xz_ref_feed` в `es_ai_fallback_write`: после гейна/лимитера,
     до `i2s_channel_write`, чанки по 2048, левый канал `>>16` с сатурацией;
   - `es_ai_assist_write(const int16_t *mono48k, int n)` в конце файла: `<<16`
     (масштаб декодера), стерео-дубль, чанки по 2880 кадров (60 мс @48 кГц),
     при первом чанке — активация ES8311 (volume + unmute), флаг `s_tts_started`;
   - в `es_ai_codec.h`: `void es_ai_assist_write(const int16_t *mono48k, int n);`

2. `main/main.c` —
   - `#include "xiaozhi_client.h"`;
   - `xz_state_cb` объявлен на файловом уровне перед `app_main` (в исходном
     патче был вложенным — дефект исправлен);
   - блок хуков (`decoder_pause`/`decoder_resume` — сигнатуры сверены с
     `audio_pipeline.h`) и `xiaozhi_client_init` размещён всегда после Wi-Fi
     (строки ~686–693), до SD/MSC-блока — не внутри `if (werr != ESP_OK)`
     (дефект исправлен).

3. `main/ui.c` —
   - `PAGE_AI` в enum страниц, `STR_ASSIST` в enum строк и таблице `S`;
   - плитка Ассистента в `tiles[10]`: `{ PAGE_AI, &ui_icon_ai, STR_ASSIST }`
     (в исходном патче стоял несуществующий `PAGE_ASSIST` — дефект исправлен);
   - `i < 10`, `in_last = 10`, комментарий сетки 5×2;
   - `case PAGE_AI: ui_ai_page_build(page); break;` в `ui_rebuild`;
   - `ui_pub_textarea()` (обёртка над `make_textarea`) и оба include
     (`ui_ai_page.h`, комментарий иконок 10 шт.).

4. `main/ui.h` — `lv_obj_t *ui_pub_textarea(lv_obj_t *parent, lv_coord_t x,
   lv_coord_t y, lv_coord_t w, bool pwd);`

5. `main/ui_icons.h` — `extern const lv_image_dsc_t ui_icon_ai;`

6. `main/CMakeLists.txt` — `"ui_ai_page.c"`, `"ui_icon_ai.c"` в SRCS и
   `xiaozhi_client` в REQUIRES.

## Проверено сверкой

- API `xiaozhi_client.h` ↔ все вызовы (`xz_mic_feed`, `xz_ref_feed`, хуки, `init`);
- сигнатуры хуков: `void decoder_pause(void)` / `void decoder_resume(void)`
  (`audio_pipeline.h`) ↔ `xz_music_hooks_t`;
- `ui_ai_page.c`: `ui_get_lang`, `UI_LANG_EN`, `ui_pub_textarea`, `montserrat_28` —
  все существуют;
- `ui_icon_ai.c`: дескриптор 88×88, `data_size` = 30976 = 88·88·4;
- баланс скобок во всех правленых файлах — 0 (совпадает с исходниками).

## Сборка

`idf.py build` — при первом запуске настроить `CONFIG_XZ_*` (URL сервера, токен,
устройство) через `idf.py menuconfig` (см. `README_XIAOZHI.md`).

---

**Примечание (P2-24, 25.12.2026).** Ref-хук AEC (`xz_ref_feed`) временно
отключён: активирует AEC-путь AFE, конкурирующий с декодером за CPU1 —
деградация звука и экрана. Вернуть после неблокирующего кольца референса,
см. docs/TODO_radio_network.md.
