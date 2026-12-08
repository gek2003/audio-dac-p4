/*
 * ============================================================================
 *  dlna_hooks.h — адаптер DLNA-рендерера к аудиоконвейеру проекта
 *
 *  Единая точка стыка протокольного слоя (dlna_renderer.c) и плеера. Все
 *  вызовы — публичные API проекта (audio_pipeline.h / обёртки main.c), без
 *  заглушек и TODO.
 *
 *  Громкость: линейный маппинг, как в REST-пульте (web_ctrl.c):
 *    0% = -127.5 дБ ... 100% = 0 дБ (db = -pct * 1.275).
 *  SetVolume/SetVolumeDB сходятся в одну обёртку audio_user_set_volume() —
 *  качельки телефона идут тем же кодом, что кнопки UI и веб-пульт.
 *
 *  Позиция: только decoder_progress_ext() (счётчик по декодированным
 *  сэмплам); тиковый учёт resume_pos_s/start_tick из скелета не используется.
 * ============================================================================
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DLNA_NO_MEDIA = 0,   /* не задан URI (TransportState NO_MEDIA_PRESENT) */
    DLNA_STOPPED,        /* URI задан, декодер не запущен */
    DLNA_PLAYING,
    DLNA_PAUSED,
} dlna_state_t;

/* --- AVTransport ---------------------------------------------------------- */

/* Задать URI (http(s):// или file://). Через audio_user_set_source_url():
 * NVS + playlist_clear вне file:// + wifi_on + async decoder_request. */
void dlna_hooks_set_uri(const char *uri, esp_err_t *out);

/* Play: resume паузы, иначе перезапуск последнего URI; если URI не задан —
 * ESP_ERR_INVALID_STATE (SOAP-ошибка 710). */
void dlna_hooks_play(esp_err_t *out);

/* Pause: если играет — decoder_pause(); если уже пауза/не играет — ничего. */
void dlna_hooks_pause(void);

/* Stop: decoder_stop(). */
void dlna_hooks_stop(void);

/* Позиция/длительность в мс (decoder_progress_ext). out=ESP_OK, если есть
 * медиа; ESP_ERR_INVALID_STATE — декодер не запущен и URI не задан. */
void dlna_hooks_get_pos(uint32_t *pos_ms, uint32_t *total_ms, bool *seekable,
                        esp_err_t *out);

/* Перемотка в мс. Радио: ESP_ERR_NOT_SUPPORTED (рендерер смапит в 710). */
esp_err_t dlna_hooks_seek(uint32_t ms);

/* --- RenderingControl ----------------------------------------------------- */

int  dlna_hooks_get_volume_pct(void);        /* 0..100, линейный маппинг    */
void dlna_hooks_set_volume_pct(int pct);     /* 0..100, клампится           */
int  dlna_hooks_get_volume_db(void);         /* дБ, округлённо (-127..0)    */
void dlna_hooks_set_volume_db(int db);       /* клампится в [-127.5; 0]     */

bool dlna_hooks_get_mute(void);
void dlna_hooks_set_mute(bool mute);

/* --- Состояние ------------------------------------------------------------ */

dlna_state_t dlna_hooks_get_state(void);     /* из декодера, без кэша       */

/* Текущий URI (копия адаптера; "" если не задан). Для GetPositionInfo/
 * GetMediaInfo — указатель на внутренний буфер, валиден до следующего вызова
 * любого хука. */
const char *dlna_hooks_get_uri(void);

#ifdef __cplusplus
}
#endif
