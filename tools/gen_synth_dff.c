/* ============================================================================
 *  gen_synth_dsd.c — генератор synth_dsd64.dff (v3.12-p4i)
 *
 *  Автономный генератор DFF-фикстуры: код генерации один-в-один из
 *  bench_vu_dsd.c v4 (gen_sine + build_dff). Тихая половина 8 с
 *  (-17.5 dBFS, AMP_CAL) -> громкая 8 с (AMP_LOUD), 1 кГц, DSD64 (2.8224 МГц),
 *  2 канала, интерлив L/R, MSB-first, шапка FRM8/PROP(VERS/FS/CHNL/CMPR).
 *
 *  Сборка: cc -O2 -Wall -Wextra -o gen_synth_dff gen_synth_dsd.c -lm
 *  Запуск: ./gen_synth_dff    -> synth_dsd64.dff
 *  Контроль: 11 289 730 Б; md5 32550d5f71796ae7189759d1fd3c11bf
 * ========================================================================== */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#define PI      3.14159265358979323846
#define SQRT2   1.4142135623730951
#define DSD64_FS 2822400u
#define TONE_HZ 1000.0
#define AMP_CAL 0.13335   /* RMS -17.5 dBFS: 10^(-17.5/20) */
#define AMP_LOUD 0.3126   /* цель raw 0.296 (88.8%) */

static void put_be64(uint8_t **p, uint64_t v)
{ for (int i = 7; i >= 0; i--) *(*p)++ = (uint8_t)(v >> (8 * i)); }
static void put_be32(uint8_t **p, uint32_t v)
{ for (int i = 3; i >= 0; i--) *(*p)++ = (uint8_t)(v >> (8 * i)); }

/* ДС-модуляция: бит = (кумулятивная сумма уровня в Q32 >> 32) & 1;
   уровень сэмплируется на пару (8 бит), плотность точна по построению */
static void gen_sine(double amp_rms, uint32_t rate, uint32_t n_pairs, uint8_t *buf)
{
    double a = amp_rms * SQRT2 * 0.5;              /* отклонение плотности, пик */
    double w = 2.0 * PI * TONE_HZ / (double)rate;  /* фаза на бит */
    const double Q32 = 4294967296.0;
    int64_t acc = 0, prev = 0;
    for (uint32_t i = 0; i < n_pairs; i++) {
        double v = 0.5 + a * sin(w * 8.0 * (double)i);
        int64_t inc = (int64_t)(v * Q32);
        uint8_t byte = 0;
        for (int b = 0; b < 8; b++) {
            acc += inc;                       /* перенос-сохраняющая ДС-модуляция */
            int64_t f = acc >> 32;
            if (f - prev) byte |= (uint8_t)(0x80u >> b);   /* бит = разность floor'ов */
            prev = f;
        }
        buf[2 * i] = byte;
        buf[2 * i + 1] = byte;
    }
}

static int build_dff(uint32_t rate, int nch, const char *codec_str,
                     const uint8_t *data, uint64_t data_len, const char *path)
{
    /* PROP payload: VERS(16) + FS(16) + CHNL(12+2*nch... 2ch: 12+8) + CMPR */
    size_t chnl_pay = 2u + (size_t)nch * 3u;         /* u16 + 3-символьные имена */
    size_t cmpr_pay = 2u + strlen(codec_str);
    size_t prop_pay = 16 + 16 + (12 + chnl_pay) + (12 + cmpr_pay);
    uint64_t total = 12 + 4 + (12 + 4 + prop_pay) + (12 + data_len);  /* +4: тип формы */

    uint8_t *f = malloc(total);
    if (!f) return -1;
    uint8_t *p = f;
    memcpy(p, "FRM8", 4); p += 4;
    uint64_t fsz = total - 12;
    put_be64(&p, fsz);
    memcpy(p, "DSD ", 4); p += 4;
    memcpy(p, "PROP", 4); p += 4;
    uint64_t psz = 4 + prop_pay;
    put_be64(&p, psz);
    memcpy(p, "SND ", 4); p += 4;
    /* VERS */
    memcpy(p, "VERS", 4); p += 4;
    put_be64(&p, 4);
    put_be32(&p, 0x01050000u);
    /* FS */
    memcpy(p, "FS  ", 4); p += 4;
    put_be64(&p, 4);
    put_be32(&p, rate);
    /* CHNL */
    memcpy(p, "CHNL", 4); p += 4;
    put_be64(&p, chnl_pay);
    *p++ = (uint8_t)(nch >> 8); *p++ = (uint8_t)nch;
    const char *names[2] = { "SL ", "SR " };
    for (int c = 0; c < nch && c < 2; c++)
        for (int k = 0; k < 3; k++) *p++ = (uint8_t)names[c][k];
    /* CMPR */
    memcpy(p, "CMPR", 4); p += 4;
    put_be64(&p, cmpr_pay);
    *p++ = 0;                       /* version */
    *p++ = (uint8_t)strlen(codec_str);
    memcpy(p, codec_str, strlen(codec_str)); p += strlen(codec_str);
    /* DSD-чанк */
    memcpy(p, "DSD ", 4); p += 4;
    put_be64(&p, data_len);
    memcpy(p, data, data_len); p += data_len;

    FILE *fp = fopen(path, "wb");
    int ok = fp && fwrite(f, 1, total, fp) == total;
    if (fp) fclose(fp);
    free(f);
    return ok ? 0 : -1;
}

int main(void)
{
    uint32_t rate = DSD64_FS;
    uint32_t half = rate / 8u * 8u;            /* пар на 8 с */
    uint64_t data_len = (uint64_t)half * 2u * 2u;   /* 2 половины x 2 Б/пару */

    uint8_t *data = malloc(data_len);
    if (!data) { fprintf(stderr, "OOM\n"); return 1; }
    gen_sine(AMP_CAL, rate, half, data);                      /* тихая 8 с */
    gen_sine(AMP_LOUD, rate, half, data + (size_t)half * 2u); /* громкая 8 с */

    if (build_dff(rate, 2, "DSD coded (lossless)", data, data_len, "synth_dsd64.dff") != 0) {
        fprintf(stderr, "запись не удалась\n"); free(data); return 1;
    }
    free(data);
    printf("synth_dsd64.dff: %llu Б (данные @130, %llu Б)\n",
           (unsigned long long)(130 + data_len), (unsigned long long)data_len);
    return 0;
}
