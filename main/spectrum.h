#pragma once
#include <stdint.h>
#include "lvgl.h"

typedef enum {
    SP_MODE_MONO   = 0,   /* 248 полос на всю ширину (моно или один канал) */
    SP_MODE_STEREO = 1,   /* 2 x 122 полосы: левый и правый каналы */
} sp_mode_t;

#define SP_MONO_BANDS    248
#define SP_STEREO_BANDS  122
#define SP_MAX_BANDS     SP_MONO_BANDS

void	  spectrum_teardown(void);
void      spectrum_create(lv_obj_t *parent);
void      spectrum_set_mode(sp_mode_t mode);
sp_mode_t spectrum_get_mode(void);

int       spectrum_bands_per_channel(void);

/* Уровни полос 0..1. mono: mono[248]; stereo: left[122], right[122].
 * Передавать NULL = "новых данных нет" (столбики плавно спадут). */
void spectrum_update(const float *mono, const float *left, const float *right);

void spectrum_feed_pcm(const int32_t *pcm, size_t bytes, int fs_hz);

/* Лог-раскладка FFT-спектра по полосам: 16 Гц ... 16 кГц.
 * mag — модули спектра (n_fft/2 значений), out — уровни полос 0..1 после
 * нормировки вызывающей стороной (здесь выдаётся линейная величина). */
void spectrum_log_bands(const float *mag, int n_fft, int fs_hz,
                        float *out, int n_bands);
