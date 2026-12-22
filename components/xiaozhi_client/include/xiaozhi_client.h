#pragma once
/* xiaozhi_client — клиент Xiaozhi AI (xiaozhi.me) v1 поверх WebSocket.
 * Транспорт: Opus 16 кГц / mono / 60 мс (24 кбит/с по умолчанию).
 * Коллбэки вызываются из задач компонента; функции xz_ui_* безопасно звать
 * из контекста LVGL (например, из обработчиков кнопок страницы «Ассистент»). */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    XZ_IDLE = 0,      /* не подключено */
    XZ_CONNECTING,    /* идёт соединение / обмен hello */
    XZ_READY,         /* сессия установлена, ждёт «Разбудить» */
    XZ_LISTENING,     /* пуш-ту-ток: микрофон открыт, ждёт речь */
    XZ_SPEAKING,      /* сервер озвучивает ответ (TTS) */
    XZ_ERROR,
} xz_state_t;

typedef void (*xz_state_cb_t)(xz_state_t st, void *arg);

/* Хуки на плеер: подставить decoder_pause()/decoder_resume() из audio_pipeline.h */
typedef struct { void (*pause)(void); void (*resume)(void); } xz_music_hooks_t;
/* Приёмник TTS: подставить es_ai_assist_write() из es_ai_codec.h (моно 48 кГц int16) */
typedef struct { void (*write)(const int16_t *mono48k, int n); } xz_tts_sink_t;

esp_err_t xiaozhi_client_init(xz_state_cb_t on_state, void *arg);
void      xiaozhi_client_deinit(void);

void xz_music_hooks_set(const xz_music_hooks_t *h);
void xz_tts_sink_set(const xz_tts_sink_t *t);
void xz_ws_binary(const uint8_t *data, int len);

/* Потоки аудио (зовутся из es_ai_codec.c): моно 48 кГц int16, любые размеры порций */
void xz_mic_feed(const int16_t *mono, int n); /* микрофон (mic_task) */
void xz_ref_feed(const int16_t *mono, int n); /* референс AEC (перед fallback-записью) */

/* Конфиг: NVS namespace "xz_cfg", ключи url / token */
int       xz_cfg_get(char *url, size_t url_len, char *token, size_t tok_len);
esp_err_t xz_cfg_set(const char *url, const char *token);

void xz_ui_connect(void);        /* IDLE/ERROR -> CONNECTING */
void xz_ui_listen_toggle(void);  /* READY<->LISTENING; в SPEAKING — прерывает TTS */
void xz_ui_listen_stop(void);    /* завершить фразу досрочно */
xz_state_t  xz_state_get(void);
const char *xz_state_name(xz_state_t st);

#ifdef __cplusplus
}
#endif
