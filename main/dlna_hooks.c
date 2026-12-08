/*
 * ============================================================================
 *  dlna_hooks.c — адаптер DLNA к аудиоконвейеру (см. dlna_hooks.h)
 * ============================================================================
 */

#include <string.h>
#include <math.h>

#include "esp_log.h"
#include "audio_pipeline.h"
#include "dlna_hooks.h"

static const char *TAG = "dlna_hooks";

/* Копия текущего URI: GetPositionInfo/GetMediaInfo/Play-после-Stop. */
static char s_uri[512];
static volatile bool s_uri_set;

/* ------------------------------------------------------------------ URI -- */

void dlna_hooks_set_uri(const char *uri, esp_err_t *out)
{
    esp_err_t e = ESP_OK;
    if (uri == NULL || uri[0] == '\0') {
        e = ESP_ERR_INVALID_ARG;
    } else {
        /* Обёртка в main.c: NVS + playlist_clear (вне file://) + wifi_on +
         * async decoder_request. Тот же путь, что /api/src и кнопки UI. */
        e = audio_user_set_source_url(uri);
        if (e == ESP_OK) {
            snprintf(s_uri, sizeof(s_uri), "%s", uri);
            s_uri_set = true;
        }
    }
    if (out) *out = e;
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "set_uri(%s): %s", uri ? uri : "(null)", esp_err_to_name(e));
    }
}

const char *dlna_hooks_get_uri(void)
{
    return s_uri_set ? s_uri : "";
}

/* ----------------------------------------------------------------- Play -- */

void dlna_hooks_play(esp_err_t *out)
{
    esp_err_t e = ESP_OK;
    if (decoder_running()) {
        if (decoder_paused()) {
            decoder_resume();
        }
        /* играет — повторный Play ничего не ломает */
    } else if (s_uri_set && s_uri[0] != '\0') {
        /* Stop -> Play: перезапуск последнего URI через ту же обёртку */
        e = audio_user_set_source_url(s_uri);
    } else {
        e = ESP_ERR_INVALID_STATE;
    }
    if (out) *out = e;
}

void dlna_hooks_pause(void)
{
    if (decoder_running() && !decoder_paused()) {
        decoder_pause();
    }
}

void dlna_hooks_stop(void)
{
    if (decoder_running()) {
        decoder_stop();
    }
}

/* ------------------------------------------------------------- Позиция --- */

void dlna_hooks_get_pos(uint32_t *pos_ms, uint32_t *total_ms, bool *seekable,
                        esp_err_t *out)
{
    esp_err_t e = ESP_OK;
    if (decoder_running() || s_uri_set) {
        decoder_progress_ext(pos_ms, total_ms, seekable);
    } else {
        e = ESP_ERR_INVALID_STATE;
    }
    if (out) *out = e;
}

esp_err_t dlna_hooks_seek(uint32_t ms)
{
    /* Радио вернёт ESP_ERR_NOT_SUPPORTED — рендерер смапит в SOAP-ошибку 710 */
    return decoder_seek(ms);
}

/* ------------------------------------------------------------ Громкость -- */
/* Линейный маппинг web_ctrl.c: 0% = -127.5 дБ ... 100% = 0 дБ. */

int dlna_hooks_get_volume_pct(void)
{
    float db = audio_user_volume_db();
    int pct = (int)((-db / 127.5f) * 100.0f + 0.5f);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

void dlna_hooks_set_volume_pct(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    audio_user_set_volume((float)pct * -1.275f);
}

int dlna_hooks_get_volume_db(void)
{
    float db = audio_user_volume_db();
    /* округление до целого дБ (UPnP RCS — целые) */
    int r = (int)(db + ((db >= 0.0f) ? 0.5f : -0.5f));
    if (r > 0) r = 0;
    if (r < -127) r = -127;
    return r;
}

void dlna_hooks_set_volume_db(int db)
{
    if (db > 0) db = 0;
    if (db < -127) db = -127;
    audio_user_set_volume((float)db);
}

/* ---------------------------------------------------------------- Mute --- */

bool dlna_hooks_get_mute(void)
{
    return audio_user_muted();
}

void dlna_hooks_set_mute(bool mute)
{
    /* mute в NVS не пишется (правило main.c) — обёртка это знает */
    audio_user_set_mute(mute);
}

/* ------------------------------------------------------------ Состояние -- */

dlna_state_t dlna_hooks_get_state(void)
{
    if (!decoder_running()) {
        return s_uri_set ? DLNA_STOPPED : DLNA_NO_MEDIA;
    }
    return decoder_paused() ? DLNA_PAUSED : DLNA_PLAYING;
}
