/* spectrum_fft.c — приём PCM из аудиотракта, FFT и полосы анализатора.
 *
 * Поток данных:
 *   i2s_out_write() -> spectrum_feed_pcm() -> FFT ->
 *   spectrum_log_bands() -> spectrum_update()
 *
 * Вход: 32-битный interleaved stereo (L, R). Окно FFT скользящее,
 * обновление не чаще UPDATE_INTERVAL_US. Для спектра используется
 * тот же блок сэмплов, что уходит в I2S.
 */

#include "spectrum.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---------- параметры обработки ---------- */
#define FFT_SIZE           4096    /* окно FFT: ~85 мс при 48 кГц */
#define FFT_HALF           (FFT_SIZE / 2)
#define FFT_BITS           12      /* log2(FFT_SIZE) */
#define UPDATE_INTERVAL_US 20000   /* не чаще 50 раз в секунду */
#define PCM_CHANNELS_IN    2       /* вход: стерео, interleaved L/R */
#define REL_FLOOR_DB      -45.0f   /* нижняя граница шкалы относительно пика, дБ */

#define SP_PI 3.14159265358979f

/* ---------- таблицы (заполняются один раз) ---------- */
static float    s_hann[FFT_SIZE];   /* окно Ханна */
static uint16_t s_rev[FFT_SIZE];    /* bit-reversal для FFT */
static float    s_tw_re[FFT_HALF];  /* поворачивающие множители */
static float    s_tw_im[FFT_HALF];
static bool     s_tables_ready = false;

/* ---------- рабочие буферы ---------- */
static float s_re[FFT_SIZE];
static float s_im[FFT_SIZE];
static float s_mag[FFT_HALF];

/* кольцевой буфер последних сэмплов */
static float  s_ring_l[FFT_SIZE];
static float  s_ring_r[FFT_SIZE];
static size_t s_wr  = 0;
static size_t s_cnt = 0;

/* результат для spectrum_update */
static float s_bands_l[SP_MONO_BANDS];
static float s_bands_r[SP_MONO_BANDS];

static int64_t s_last_fft_us = INT64_MIN;

/* ---------- инициализация таблиц ---------- */
static void tables_init(void)
{
    for (int i = 0; i < FFT_SIZE; i++) {
        s_hann[i] = 0.5f - 0.5f * cosf(2.0f * SP_PI * i / FFT_SIZE);

        unsigned r = 0;
        for (int b = 0; b < FFT_BITS; b++)
            if (i & (1u << b))
                r |= 1u << (FFT_BITS - 1 - b);
        s_rev[i] = (uint16_t)r;
    }

    for (int k = 0; k < FFT_HALF; k++) {
        float a = -2.0f * SP_PI * k / FFT_SIZE;
        s_tw_re[k] = cosf(a);
        s_tw_im[k] = sinf(a);
    }

    s_tables_ready = true;
}

/* ---------- итеративный radix-2 FFT (in-place) ---------- */
static void fft_run(void)
{
    for (int i = 0; i < FFT_SIZE; i++) {
        int j = s_rev[i];
        if (j > i) {
            float t = s_re[i]; s_re[i] = s_re[j]; s_re[j] = t;
            t = s_im[i]; s_im[i] = s_im[j]; s_im[j] = t;
        }
    }

    for (int len = 2; len <= FFT_SIZE; len <<= 1) {
        int step = FFT_SIZE / len;
        int half = len / 2;
        for (int i = 0; i < FFT_SIZE; i += len) {
            for (int k = 0; k < half; k++) {
                float wr = s_tw_re[k * step];
                float wi = s_tw_im[k * step];
                int a = i + k;
                int b = a + half;
                float tr = s_re[b] * wr - s_im[b] * wi;
                float ti = s_re[b] * wi + s_im[b] * wr;
                s_re[b] = s_re[a] - tr;
                s_im[b] = s_im[a] - ti;
                s_re[a] += tr;
                s_im[a] += ti;
            }
        }
    }
}

/* ---------- окно -> FFT -> модули ---------- */
static void fft_from_ring(int start, const float *a, const float *b)
{
    /* b != NULL -> микс двух каналов (mono-режим при стереовходе) */
    for (int i = 0; i < FFT_SIZE; i++) {
        int idx = (start + i) % FFT_SIZE;
        float x = a[idx];
        if (b)
            x = 0.5f * (x + b[idx]);
        s_re[i] = x * s_hann[i];
    }

    memset(s_im, 0, sizeof(s_im));
    fft_run();

    for (int i = 0; i < FFT_HALF; i++)
        s_mag[i] = sqrtf(s_re[i] * s_re[i] + s_im[i] * s_im[i]);
}

/* ---------- нормировка полос: дБ относительно пика кадра ---------- */
static void scale_bands(float *bands, int n, float peak)
{
    for (int i = 0; i < n; i++) {
        float db  = 20.0f * log10f(bands[i] / peak + 1e-12f);
        float lvl = (db - REL_FLOOR_DB) / (-REL_FLOOR_DB);
        if (lvl < 0.0f) lvl = 0.0f;
        if (lvl > 1.0f) lvl = 1.0f;
        bands[i] = lvl;
    }
}

/* ---------- главный вход: PCM от аудиотракта ---------- */
void spectrum_feed_pcm(const int32_t *pcm, size_t bytes, int fs_hz)
{
    if (pcm == NULL || bytes == 0 || fs_hz <= 0)
        return;
    if (!s_tables_ready)
        tables_init();

#if PCM_CHANNELS_IN == 2
    size_t frames = bytes / (2 * sizeof(int32_t));
#else
    size_t frames = bytes / sizeof(int32_t);
#endif
    if (frames == 0)
        return;

    const float scale = 1.0f / 2147483648.0f;   /* int32 -> float -1..1 */
    for (size_t i = 0; i < frames; i++) {
#if PCM_CHANNELS_IN == 2
        s_ring_l[s_wr] = (float)pcm[2 * i]     * scale;
        s_ring_r[s_wr] = (float)pcm[2 * i + 1] * scale;
#else
        s_ring_l[s_wr] = (float)pcm[i] * scale;
        s_ring_r[s_wr] = 0.0f;
#endif
        s_wr = (s_wr + 1) % FFT_SIZE;
        if (s_cnt < FFT_SIZE)
            s_cnt++;
    }

    if (s_cnt < FFT_SIZE)               /* окно ещё не набрано */
        return;

    int64_t now = esp_timer_get_time();
    if (now - s_last_fft_us < UPDATE_INTERVAL_US)
        return;                         /* окно скользящее — ничего не теряем */
    s_last_fft_us = now;

    const sp_mode_t mode = spectrum_get_mode();
    const int nb     = spectrum_bands_per_channel();
    const bool stereo = (mode == SP_MODE_STEREO);
    const int start   = (int)s_wr;      /* старейший сэмпл полного кольца */

    /* левый канал (или микс L+R в режиме mono) */
    fft_from_ring(start, s_ring_l, stereo ? NULL : s_ring_r);
    spectrum_log_bands(s_mag, FFT_SIZE, fs_hz, s_bands_l, nb);

    float peak = 0.0f;
    for (int i = 0; i < nb; i++)
        if (s_bands_l[i] > peak) peak = s_bands_l[i];

    if (stereo) {
        fft_from_ring(start, s_ring_r, NULL);
        spectrum_log_bands(s_mag, FFT_SIZE, fs_hz, s_bands_r, nb);
        for (int i = 0; i < nb; i++)
            if (s_bands_r[i] > peak) peak = s_bands_r[i];
    }

    if (peak <= 1e-9f) {
        /* тишина: новых данных нет — столбики плавно спадут */
        spectrum_update(NULL, NULL, NULL);
        return;
    }

    scale_bands(s_bands_l, nb, peak);
    if (stereo)
        scale_bands(s_bands_r, nb, peak);

    if (stereo)
        spectrum_update(NULL, s_bands_l, s_bands_r);
    else
        spectrum_update(s_bands_l, NULL, NULL);
}
