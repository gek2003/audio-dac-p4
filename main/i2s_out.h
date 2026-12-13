#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t i2s_out_init(void);
esp_err_t i2s_out_apply_fs(uint32_t fs);
esp_err_t i2s_out_write(void *buf, size_t len);
esp_err_t i2s_out_deinit(void);
uint32_t  i2s_out_current_fs(void);
void      i2s_out_set_paused(bool paused);
void      i2s_out_meter_enable(bool enabled);   /* [P2-5] штатный VU-метр i2s on/off (PCM-тракт DSD ведёт свои уровни) */
bool      i2s_out_paused(void);

/* [P3-ROUTE] fallback-выход: если Hi-Fi DAC (ES9039Q2M) отсутствует,
 * поток декодера уходит на ES8311 (ИИ-тракт, I2S1). Регистрирует
 * es_ai_codec_init() при старте; main.c сообщает о наличии Hi-Fi DAC
 * через i2s_out_hifi_present(). */
typedef esp_err_t (*i2s_out_fallback_write_t)(void *pcm, size_t bytes);
typedef esp_err_t (*i2s_out_fallback_fs_t)(uint32_t fs);
void i2s_out_set_fallback(i2s_out_fallback_write_t wr, i2s_out_fallback_fs_t fs_cb);
void i2s_out_hifi_present(bool present);
bool i2s_out_hifi_present_state(void);
