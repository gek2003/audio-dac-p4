#pragma once

/* Обёртка esp-sr AFE: AFE_TYPE_VC, формат "MR" (mic+ref), 16 кГц.
 * Режим: CONFIG_XZ_AFE_HIGH_PERF -> AFE_MODE_HIGH_PERF, иначе AFE_MODE_LOW_COST.
 * WakeNet не используется — «будим» кнопкой (push-to-talk), раздел model не нужен. */
#include <stdint.h>
#include "esp_err.h"

/* out вызывается из контекста задачи mic (того же, что xz_mic_feed) */
esp_err_t xz_afe_start(void);
void xz_afe_set_out(void (*out)(const int16_t *pcm16k, int n));
void xz_afe_enable(bool en);
void xz_afe_stop(void);            /* остановка AFE с освобождением памяти */
void xz_afe_push_mic(const int16_t *mono48k, int n);
void xz_afe_push_ref(const int16_t *mono48k, int n);
