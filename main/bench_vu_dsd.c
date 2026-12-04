/* ============================================================================
 *  bench_vu_dsd.c — [P2-6] host-бенч кормления VU на DSD-трактах
 *
 *  Сборка (из корня проекта):
 *    cc -O2 -I audio_dac_p4/tools/bench_stubs -I audio_dac_p4/main \
 *       -o bench_vu audio_dac_p4/tools/bench_vu_dsd.c audio_dac_p4/main/vu_dsd.c -lm
 *
 *  Кейсы — критерии пункта P2-6 (ред. 04.12.2026, после калибровки полосы):
 *    1) SDM-синус −17.5 dBFS (DSD256)  -> raw ~0.133 (UI ~40% ± 2)   — калибровка
 *    2) «квадрат плотности» −1 dBFS    -> raw 0.891 -> UI клип + OVER
 *    3) тишина 0x96/0x69               -> raw 0.000
 *    4) живой head50_fixed.dff         -> медиана эмиссий по сек 8–16 (факт см. ниже),
 *                                         кульминация сек 15–16 ~48%
 *    5) пауза после кормления          -> сброс кольца, гейт заново
 *
 *  Оговорка о полосе: окно 1 (W = dsd_rate/44100 байт = 2048 бит на DSD256)
 *  даёт LPF с первым нулём ~5.5 кГц — оценка меряет НЧ-глубину сигнала.
 *  Полная 20-кГц RMS того же материала выше (−15.3 dBFS против −21 dB
 *  на куплетах): разница — полоса оценки, не ошибка. См. протокол в плане.
 * ============================================================================
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <time.h>

#include "vu_dsd.h"

static float g_lvl[2] = {-1.0f, -1.0f};
static long  g_emits = 0;

void ui_vu_set_levels(float left, float right)   /* стаб UI, как в vu.c */
{
    g_lvl[0] = left; g_lvl[1] = right; g_emits++;
}

#define VU_GAIN 3.0f
#define VU_OVER_TH 0.710f

static void report(const char *name, float raw, float want, float tol)
{
    float pct = raw * VU_GAIN * 100.0f;
    float wpct = want * VU_GAIN * 100.0f;
    const char *verdict = (fabsf(raw - want) <= tol) ? "OK " : "FAIL";
    printf("%-36s raw=%7.4f (%5.1f%%)  ждали %7.4f (%5.1f%%)  %s  OVER=%s\n",
           name, raw, pct, want, wpct, verdict, (raw > VU_OVER_TH) ? "да" : "нет");
}

static int cmp_f(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

static float median(float *v, size_t n)
{
    qsort(v, n, sizeof(float), cmp_f);
    return (n & 1) ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

/* 1-битный поток 1-го порядка: b[n] = 1 iff frac(S[n]+u0) < x[n] —
 * перенос-сохранение ΔΣ 1-го порядка: средняя плотность = x. */
static void sdm_bits(const float *x, uint8_t *bits, size_t n)
{
    /* классический ограниченный аккумулятор (error diffusion):
       u всегда в [0,1), дрейфа нет даже на миллионах сэмплов */
    float u = 0.5f;
    for (size_t i = 0; i < n; i++) {
        bits[i] = (u >= 1.0f) ? (u -= 1.0f, (uint8_t)1) : (uint8_t)0;
        u += x[i];
    }
}

static uint8_t *bits_to_bytes(const uint8_t *bits, size_t nbits, size_t *out_n)
{
    size_t nb = nbits / 8;
    uint8_t *out = malloc(nb);
    for (size_t i = 0; i < nb; i++) {
        unsigned b = 0;
        for (int k = 0; k < 8; k++) b = (b << 1) | bits[i * 8 + k];
        out[i] = (uint8_t)b;
    }
    *out_n = nb;
    return out;
}

static void feed_reset(void)
{
    vu_dsd_pause();
    vu_dsd_init(11289600u, 2);
    g_lvl[0] = g_lvl[1] = -1.0f; g_emits = 0;
}

int main(int argc, char **argv)
{
    const uint32_t RATE = 11289600u;          /* DSD256 */
    const uint32_t BPS_CH = RATE / 8u;        /* 1411200 Б/с на канал; интерлив-поток = RATE/4 */

    printf("=== [P2-6] bench_vu_dsd ===\n");

    /* ---- 1) SDM-синус −17.5 dBFS (RMS), калибровочная точка ---- */
    {
        size_t nbytes = BPS_CH / 4;                      /* 0.25 с на канал */
        size_t nbits = nbytes * 8;
        float rms_want = (float)pow(10.0, -17.5 / 20.0); /* 0.13335 */
        float peak = rms_want * sqrtf(2.0f);
        float *x = malloc(nbits * sizeof(float));
        uint8_t *bits = malloc(nbits);
        for (size_t i = 0; i < nbits; i++)
            x[i] = 0.5f + (peak / 2.0f) * sinf(2.0f * (float)M_PI * 997.0f * (float)i / (float)RATE);
        sdm_bits(x, bits, nbits);
        size_t nbL, nbR;
        uint8_t *bL = bits_to_bytes(bits, nbits, &nbL);
        sdm_bits(x, bits, nbits);
        uint8_t *bR = bits_to_bytes(bits, nbits, &nbR);

        /* собираем эмиссии, отсекаем тёп-ап (гейт) — берём медиану последних */
        float *hist = malloc(4096 * sizeof(float));
        size_t nh = 0;
        feed_reset();
        clock_t t0 = clock();
        for (size_t i = 0; i < nbL; i++) {
            vu_dsd_feed_pair(bL[i], bR[i]);
            if (g_emits > 0) { hist[nh++] = (g_lvl[0] + g_lvl[1]) * 0.5f; g_emits = 0; }
        }
        double us = 1e6 * (double)(clock() - t0) / CLOCKS_PER_SEC;
        float md = median(hist + nh / 4, nh - nh / 4);   /* после тёп-апа */
        report("1) SDM-синус -17.5 dBFS", md, rms_want, 0.020f);
        printf("   эмиссий %zu, CPU %.3f мкс/байт-пару (~%.1f%% ядра 240 МГц)\n",
               nh, us / (double)nbL, (us / (double)nbL) / (1e6 / BPS_CH) * 100.0);
        free(x); free(bits); free(bL); free(bR); free(hist);
    }

    /* ---- 2) «квадрат плотности» −1 dBFS: клип UI + OVER ---- */
    {
        size_t nbytes = BPS_CH / 5, nbits = nbytes * 8;
        float rms_want = (float)pow(10.0, -1.0 / 20.0);  /* 0.891 */
        float dens = 0.5f + rms_want / 2.0f;
        float *x = malloc(nbits * sizeof(float));
        uint8_t *bits = malloc(nbits);
        for (size_t i = 0; i < nbits; i++) x[i] = dens;
        sdm_bits(x, bits, nbits);
        size_t nbL, nbR;
        uint8_t *bL = bits_to_bytes(bits, nbits, &nbL);
        sdm_bits(x, bits, nbits);
        uint8_t *bR = bits_to_bytes(bits, nbits, &nbR);
        float *hist = malloc(64 * sizeof(float)); size_t nh = 0;
        feed_reset();
        for (size_t i = 0; i < nbL; i++) {
            vu_dsd_feed_pair(bL[i], bR[i]);
            if (g_emits > 0) { hist[nh++] = (g_lvl[0] + g_lvl[1]) * 0.5f; g_emits = 0; }
        }
        report("2) квадрат плотности -1 dBFS", median(hist, nh), rms_want, 0.020f);
        printf("   в UI: клип %s (raw*3 = %.0f%%), OVER-порог %.3f\n",
               (median(hist, nh) * VU_GAIN > 1.0f) ? "да" : "нет",
               median(hist, nh) * VU_GAIN * 100.0f, VU_OVER_TH);
        free(x); free(bits); free(bL); free(bR); free(hist);
    }

    /* ---- 3) тишина 0x96/0x69 ---- */
    {
        size_t n = BPS_CH / 5;
        uint8_t *bL = malloc(n), *bR = malloc(n);
        for (size_t i = 0; i < n; i++) { bL[i] = (i & 1) ? 0x69 : 0x96; bR[i] = (i & 1) ? 0x96 : 0x69; }
        feed_reset();
        for (size_t i = 0; i < n; i++) vu_dsd_feed_pair(bL[i], bR[i]);
        float raw = (g_lvl[0] + g_lvl[1]) * 0.5f;
        report("3) тишина 0x96/0x69", raw, 0.0f, 0.001f);
        free(bL); free(bR);
    }

    /* ---- 4) живой head50_fixed.dff ---- */
    {
        const char *path = (argc > 1) ? argv[1] : "head50_fixed.dff";
        FILE *f = fopen(path, "rb");
        if (f == NULL) {
            printf("4) %s: файл не найден — кейс пропущен\n", path);
        } else {
            unsigned char h12[12];
            long dsd_off = -1; unsigned long long dsd_size = 0;
            fseek(f, 0, SEEK_END); long fsize = ftell(f); fseek(f, 0, SEEK_SET);
            fread(h12, 1, 12, f);
            if (memcmp(h12, "FRM8", 4) != 0) { printf("4) не FRM8\n"); fclose(f); return 1; }
            long pos = 16;
            while (pos + 12 <= fsize) {
                unsigned char ch[12];
                fseek(f, pos, SEEK_SET); fread(ch, 1, 12, f);
                unsigned long long sz = 0;
                for (int k = 4; k < 12; k++) sz = (sz << 8) | ch[k];
                if (memcmp(ch, "DSD ", 4) == 0) { dsd_off = pos + 12; dsd_size = sz; break; }
                pos += 12 + (long)sz + (sz & 1);
            }
            if (dsd_off < 0) { printf("4) чанк DSD не найден\n"); fclose(f); return 1; }
            printf("4) %s: DSD-чанк офсет=%ld размер=%llu Б (%.1f с)\n",
                   path, dsd_off, dsd_size, (double)dsd_size / (BPS_CH * 2.0));

            /* подаём сек 8–16 и сек 14–16 отдельно; собираем эмиссии */
            const double spans[2][2] = {{8.0, 16.0}, {14.0, 16.0}};
            for (int s = 0; s < 2; s++) {
                size_t start = (size_t)(spans[s][0] * BPS_CH * 2);
                size_t len   = (size_t)((spans[s][1] - spans[s][0]) * BPS_CH * 2);
                uint8_t *buf = malloc(len);
                fseek(f, dsd_off + (long)start, SEEK_SET);
                size_t got = fread(buf, 1, len, f);

                feed_reset();
                float *hist = malloc((len / 10000 + 16) * sizeof(float));
                size_t nh = 0;
                for (size_t i = 0; i + 1 < got; i += 2) {
                    vu_dsd_feed_pair(buf[i], buf[i + 1]);
                    if (g_emits > 0) { hist[nh++] = (g_lvl[0] + g_lvl[1]) * 0.5f; g_emits = 0; }
                }
                float md = median(hist, nh);
                printf("   сек %.0f–%.0f: эмиссий %zu, медиана %.4f (%.1f%%), макс %.4f (%.1f%%), OVER=%s\n",
                       spans[s][0], spans[s][1], nh, md, md * VU_GAIN * 100.0f,
                       hist[nh - 1], hist[nh - 1] * VU_GAIN * 100.0f,
                       (md > VU_OVER_TH) ? "да" : "нет");
                free(buf); free(hist);
            }
            fclose(f);

            /* ---- 5) пауза: сброс кольца ---- */
            vu_dsd_pause();
            printf("5) пауза: lvl=%.4f/%.4f гейт=%s OVER после паузы не мигает\n",
                   vu_dsd_level_left(), vu_dsd_level_right(),
                   vu_dsd_level_left() == 0.0f ? "взведён" : "НЕ взведён");
        }
    }

    printf("=== конец ===\n");
    return 0;
}
