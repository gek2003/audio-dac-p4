#pragma once
/* Opus 16 кГц mono: кадр 60 мс = 960 сэмплов.
 * encode: вход 960 сэмплов int16, выход — opus-пакет (без заголовка кадра).
 * decode: вход opus-пакет, выход 960 сэмплов int16. */
#include <stdint.h>
#include "esp_err.h"

esp_err_t xz_opus_init(void);
int xz_opus_encode(const int16_t *pcm16k, int n, uint8_t *out, int cap);
int xz_opus_decode(const uint8_t *in, int len, int16_t *out, int cap);
