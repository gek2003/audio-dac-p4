/* ============================================================================
 *  bench_vu_dsd.c — хост-бенч vu_dsd.c  [P2-6]
 *  v4 (05.12.2026, v3.12-p4i)
 *
 *  Две батареи:
 *    SYNTH (15 чеков) — внутренний генератор ДС-модуляции (перенос-сохраняющий,
 *      Q32-кумулятив): калибровка -17.5 dBFS, квадрат плотности, тишина,
 *      громкая половина (медиана/честный МАКС), ratio, эмиссии 241 на 8 с,
 *      гейт-"призрак" (fill-1 -> 0 эмиссий), пауза-сброс, моно |L-R|=0,
 *      LSB-first (инвариант popcount), матрица DSD64..512.
 *    FILE (13 чеков) — разбор DFF: FRM8/PROP(VERS/FS/CHNL/CMPR), обход чанков,
 *      FRTE/DSTF для DST (структурно, без декодирования); кормление
 *      vu_dsd данными DSD-чанка с контролем медиан/эмиссий.
 *
 *  Сборка: cc -O2 -Wall -Wextra -Imain -Itools/bench_stubs \
 *            -o bench_vu main/bench_vu_dsd.c main/vu_dsd.c -lm
 *  Запуск: ./bench_vu            — selftest (SYNTH + FILE на само-сгенерированном DFF)
 *          ./bench_vu file.dff   — FILE-батарея на файле (DSD — полный прогон,
 *                                  DST — структурные чеки + SKIP-вердикты)
 * ========================================================================== */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <stdarg.h>

#include "vu_dsd.h"

#define PI 3.14159265358979323846
#define SQRT2 1.4142135623730951

#define DSD64_FS      2822400u
#define EMIT_MS       33u
#define RING_MS       46u
#define TONE_HZ       1000.0

#define AMP_CAL       0.13335    /* RMS -17.5 dBFS: 10^(-17.5/20) */
#define AMP_LOUD      0.3126     /* цель raw 0.296 (88.8%) */
#define DENS_SQUARE   0.94565    /* цель x = 0.8913 (267.4%) */

/* ---- стаб приёмника уровней: счёт эмиссий ---- */
static int    g_emits;
static float  g_lvl[2];
void ui_vu_set_levels(float left, float right) { g_lvl[0] = left; g_lvl[1] = right; g_emits++; }
static void emits_reset(void) { g_emits = 0; g_lvl[0] = g_lvl[1] = 0.0f; }

/* ---- каркас чеков ---- */
static int g_pass, g_fail;
static void ck(const char *name, int ok, const char *fmt, ...)
{
    va_list ap;
    char info[192];
    va_start(ap, fmt);
    vsnprintf(info, sizeof(info), fmt, ap);
    va_end(ap);
    printf("%s %-14s %s\n", ok ? "PASS" : "FAIL", name, info);
    if (ok) g_pass++; else g_fail++;
}

static int cmpf(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x < y) ? -1 : (x > y);
}
static float medianf(float *v, int n)
{
    qsort(v, (size_t)n, sizeof(float), cmpf);
    return (n & 1) ? v[n / 2] : 0.5f * (v[n / 2 - 1] + v[n / 2]);
}

/* ---- кормление ---- */
static uint32_t g_pairs;
static void feed(const uint8_t *d, uint32_t n_pairs)
{
    for (uint32_t i = 0; i < n_pairs; i++) {
        vu_dsd_feed_pair(d[2 * i], d[2 * i + 1]);
        g_pairs++;
    }
}
static uint32_t pairs_per_sec(uint32_t rate) { return rate / 8u; }
static uint32_t sec_pairs(uint32_t rate, uint32_t sec) { return pairs_per_sec(rate) * sec; }

/* ---- сбор уровней ---- */
#define LVL_CAP 1024
static float g_seq[LVL_CAP];
static int   g_seq_n;
static void seq_reset(void) { g_seq_n = 0; }
static void seq_add(void) { if (g_seq_n < LVL_CAP) g_seq[g_seq_n++] = g_lvl[0]; }

/* кормление с записью эмиссий */
static void feed_seq(const uint8_t *d, uint32_t n_pairs)
{
    uint32_t before = (uint32_t)g_emits;
    for (uint32_t i = 0; i < n_pairs; i++) {
        vu_dsd_feed_pair(d[2 * i], d[2 * i + 1]);
        g_pairs++;
        if ((uint32_t)g_emits != before) {
            before = (uint32_t)g_emits;
            seq_add();
        }
    }
}

/* ---- генераторы ---- */
static uint8_t revbyte(uint8_t b)
{
    b = (uint8_t)((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = (uint8_t)((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = (uint8_t)((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

/* ДС-модуляция: бит = (кумулятивная сумма уровня в Q32 >> 32) & 1;
   уровень сэмплируется на пару (8 бит), плотность точна по построению */
static void gen_sine(double amp_rms, uint32_t rate, uint32_t n_pairs, uint8_t *buf, int lsb_first)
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
    if (lsb_first)
        for (uint32_t i = 0; i < n_pairs * 2u; i++) buf[i] = revbyte(buf[i]);
}

static void gen_dc(double dens, uint32_t n_pairs, uint8_t *buf)
{
    const double Q32 = 4294967296.0;
    int64_t inc = (int64_t)(dens * Q32);
    int64_t acc = 0, prev = 0;
    for (uint32_t i = 0; i < n_pairs; i++) {
        uint8_t byte = 0;
        for (int b = 0; b < 8; b++) {
            acc += inc;
            int64_t f = acc >> 32;
            if (f - prev) byte |= (uint8_t)(0x80u >> b);
            prev = f;
        }
        buf[2 * i] = byte;
        buf[2 * i + 1] = byte;
    }
}

/* ---- парсер DFF ---- */
typedef struct {
    uint32_t fs;
    int      nch;
    char     codec[8];
    uint64_t data_off, data_len;  /* DSD-чанк */
    int      is_dst;
    uint32_t frte_frames, dstf_frames;
    int      form_ok, prop_ok;
} dff_t;

static int rd_be32(const uint8_t *p)
{ return (int)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]); }
static uint64_t rd_be64(const uint8_t *p)
{ uint64_t v = 0; for (int i = 0; i < 8; i++) v = (v << 8) | p[i]; return v; }
static int tag4(const uint8_t *p, const char *t) { return memcmp(p, t, 4) == 0; }

static void put_be64(uint8_t **p, uint64_t v)
{ for (int i = 7; i >= 0; i--) *(*p)++ = (uint8_t)(v >> (8 * i)); }
static void put_be32(uint8_t **p, uint32_t v)
{ for (int i = 3; i >= 0; i--) *(*p)++ = (uint8_t)(v >> (8 * i)); }

static int parse_dff(const uint8_t *f, size_t n, dff_t *d)
{
    memset(d, 0, sizeof *d);
    d->nch = -1;
    strcpy(d->codec, "?");
    if (n < 16 || !tag4(f, "FRM8")) return -1;
    d->form_ok = tag4(f + 12, "DSD ");
    uint64_t formsz = rd_be64(f + 4);
    uint64_t end = 12 + formsz;
    if (end > n) end = n;
    uint64_t pos = 16;
    while (pos + 12 <= end) {
        const uint8_t *id = f + pos;
        uint64_t sz = rd_be64(f + pos + 4);
        if (pos + 12 + sz > end) break;               /* усечённый чанк */
        if (tag4(id, "PROP")) {
            d->prop_ok = 1;
            uint64_t p = pos + 16, pend = pos + 12 + sz;  /* пропустить "SND " */
            while (p + 12 <= pend) {
                const uint8_t *m = f + p;
                uint64_t msz = rd_be64(f + p + 4);
                if (p + 12 + msz > pend) break;
                if (tag4(m, "FS  ")) {
                    d->fs = (msz == 4) ? (uint32_t)rd_be32(f + p + 12)
                                       : (uint32_t)rd_be64(f + p + 12);
                } else if (tag4(m, "CHNL")) {
                    d->nch = (f[p + 12] << 8) | f[p + 13];
                } else if (tag4(m, "CMPR")) {
                    uint8_t cnt = f[p + 13];
                    char s[64];
                    size_t k = cnt < 63u ? cnt : 63u;
                    memcpy(s, f + p + 14, k);
                    s[k] = 0;
                    strcpy(d->codec, strstr(s, "DST") ? "DST " : "DSD ");
                }
                p += 12 + msz;
            }
        } else if (tag4(id, "DSD ")) {
            d->data_off = pos + 12;
            d->data_len = sz;
        } else if (tag4(id, "DST ")) {
            d->is_dst = 1;
            uint64_t q = pos + 12, qe = pos + 8 + sz;
            while (q + 12 <= qe) {
                uint64_t qsz = rd_be64(f + q + 4);
                if (q + 12 + qsz > qe) break;
                if (tag4(f + q, "FRTE") && qsz == 4)
                    d->frte_frames = (uint32_t)rd_be32(f + q + 12);
                else if (tag4(f + q, "DSTF"))
                    d->dstf_frames++;
                else break;
                q += 12 + qsz;
            }
        }
        pos += 12 + sz;
    }
    return 0;
}

/* ---- писатель DFF (DSD-данные, интерлив 2ch) ---- */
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

/* ============================ SYNTH-батарея ============================ */
static int synth_battery(void)
{
    g_pass = g_fail = 0;
    uint32_t rate = DSD64_FS;
    uint32_t pps = pairs_per_sec(rate);
    uint8_t *buf = malloc(sec_pairs(22579200u, 2) * 2u);   /* макс: 2 с на DSD512 */
    if (!buf) { printf("OOM\n"); return 1; }

    /* 1-2: калибровка -17.5 dBFS */
    vu_dsd_init(rate, 2);
    emits_reset(); seq_reset(); g_pairs = 0;
    gen_sine(AMP_CAL, rate, sec_pairs(rate, 2), buf, 0);
    feed_seq(buf, sec_pairs(rate, 2));
    float cal = medianf(g_seq, g_seq_n);
    ck("S1 cal.raw", fabsf(cal - 0.1263f) <= 0.002f, "медиана %.4f (цель 0.1263)", cal);
    ck("S2 cal.pct", fabs(cal * 300.0f - 37.9f) <= 0.6f, "%.1f%% (цель 37.9%%)", cal * 300.0f);

    /* 3-4: квадрат плотности 0.9457 -> x=0.8913, клип+OVER */
    vu_dsd_init(rate, 2);
    emits_reset(); seq_reset();
    gen_dc(DENS_SQUARE, sec_pairs(rate, 1), buf);
    feed_seq(buf, sec_pairs(rate, 1));
    float sq = medianf(g_seq, g_seq_n);
    ck("S3 denssq.raw", fabsf(sq - 0.8913f) <= 0.004f, "медиана %.4f (цель 0.8913)", sq);
    ck("S4 denssq.clip", sq > 0.710f && sq * 300.0f > 200.0f,
       "%.1f%% — клип да, OVER да (порог 0.710)", sq * 300.0f);

    /* 5: тишина (плотность 0.5) */
    vu_dsd_init(rate, 2);
    emits_reset(); seq_reset();
    gen_dc(0.5, sec_pairs(rate, 1), buf);
    feed_seq(buf, sec_pairs(rate, 1));
    float sil = g_seq_n ? medianf(g_seq, g_seq_n) : -1.0f;
    ck("S5 silence", g_seq_n > 0 && fabsf(sil) <= 0.0005f, "%.4f (цель 0.0000)", sil);

    /* 6-9: громкая половина 8 с */
    vu_dsd_init(rate, 2);
    emits_reset(); seq_reset(); g_pairs = 0;
    gen_sine(AMP_LOUD, rate, sec_pairs(rate, 8), buf, 0);
    feed_seq(buf, sec_pairs(rate, 8));
    float loud_med = medianf(g_seq, g_seq_n);
    float loud_max = -1.0f;
    for (int i = 0; i < g_seq_n; i++) if (g_seq[i] > loud_max) loud_max = g_seq[i];
    ck("S6 loud.med", fabsf(loud_med - 0.2960f) <= 0.003f, "медиана %.4f (цель 0.2960 / 88.8%%)", loud_med);
    ck("S7 loud.max", fabsf(loud_max - 0.2968f) <= 0.005f, "честный МАКС %.4f (цель 0.2968 / 89.0%%)", loud_max);
    float ratio = loud_med / cal;
    ck("S8 ratio", fabsf(ratio - 2.344f) <= 0.05f, "%.3f (цель 2.344)", ratio);
    ck("S9 emits241", g_emits == 241, "%d эмиссий на 8 с (цель 241)", g_emits);

    /* 10-11: гейт-"призрак" — fill-1 окон: 0 эмиссий, fill-е: >=1 */
    vu_dsd_init(rate, 2);
    emits_reset(); seq_reset();
    uint32_t W = rate / 44100u;
    uint32_t ring = (pps * RING_MS / 1000u) / W;      /* 253 */
    gen_sine(AMP_CAL, rate, sec_pairs(rate, 1), buf, 0);
    feed(buf, (ring - 1) * W);
    ck("S10 ghost.off", g_emits == 0, "%d эмиссий при fill-1 (%u окон), кольцо %u", g_emits, ring - 1, ring);
    uint32_t emit_step = (pps * EMIT_MS) / 1000u;     /* 11642 */
    uint32_t need = (ring * W) + (emit_step - (ring * W) % emit_step) + W;
    feed(buf, need - (ring - 1) * W);
    ck("S11 ghost.on", g_emits >= 1, "%d эмиссий после заполнения гейта", g_emits);

    /* 12: пауза — сброс и повторное взведение */
    vu_dsd_init(rate, 2);
    emits_reset();
    gen_sine(AMP_CAL, rate, sec_pairs(rate, 1), buf, 0);
    feed(buf, sec_pairs(rate, 1));
    float pre = vu_dsd_level_left();
    vu_dsd_pause();
    float post = vu_dsd_level_left();
    emits_reset();
    feed(buf, sec_pairs(rate, 1));
    ck("S12 pause", pre > 0.05f && post == 0.0f && g_emits >= 1,
       "до %.4f -> после %.4f, эмиссий после паузы %d", pre, post, g_emits);

    /* 13: моно — |L-R| = 0 при R-мусоре */
    vu_dsd_init(rate, 1);
    emits_reset(); seq_reset();
    gen_sine(AMP_CAL, rate, sec_pairs(rate, 2), buf, 0);
    for (uint32_t i = 0; i < sec_pairs(rate, 2); i++)
        buf[2 * i + 1] = (uint8_t)((i & 1) ? 0xFF : 0x55);
    feed_seq(buf, sec_pairs(rate, 2));
    float mono_l = medianf(g_seq, g_seq_n);
    float dLR = fabsf(vu_dsd_level_left() - vu_dsd_level_right());
    ck("S13 mono", dLR == 0.0f && fabsf(mono_l - 0.1263f) <= 0.003f,
       "|L-R|=%.7f при R-мусоре, L=%.4f", dLR, mono_l);

    /* 14: LSB-first — popcount инвариантен к реверсу байта */
    {
        vu_dsd_init(rate, 2);
        emits_reset(); seq_reset();
        gen_sine(AMP_CAL, rate, sec_pairs(rate, 1), buf, 0);
        feed_seq(buf, sec_pairs(rate, 1));
        int n_msb = g_seq_n;
        float *seq_msb = malloc((size_t)n_msb * sizeof(float));
        memcpy(seq_msb, g_seq, (size_t)n_msb * sizeof(float));
        vu_dsd_init(rate, 2);
        emits_reset(); seq_reset();
        gen_sine(AMP_CAL, rate, sec_pairs(rate, 1), buf, 1);
        feed_seq(buf, sec_pairs(rate, 1));
        float dmax = 0.0f;
        for (int i = 0; i < g_seq_n && i < n_msb; i++) {
            float d = fabsf(g_seq[i] - seq_msb[i]);
            if (d > dmax) dmax = d;
        }
        ck("S14 lsb", dmax == 0.0f, "макс расхождение %.7f (MSB %.4f = LSB %.4f)",
           dmax, seq_msb[0], g_seq[0]);
        free(seq_msb);
    }

    /* 15: матрица DSD64..512 — raw инвариантен (окно 181.4 мкс на всех ставках) */
    {
        const uint32_t rates[4] = { 2822400u, 5644800u, 11289600u, 22579200u };
        int ok = 1;
        char det[256] = "";
        for (int i = 0; i < 4; i++) {
            uint32_t r = rates[i];
            vu_dsd_init(r, 2);
            emits_reset(); seq_reset(); g_pairs = 0;
            gen_sine(AMP_CAL, r, sec_pairs(r, 2), buf, 0);
            feed_seq(buf, sec_pairs(r, 2));
            float m = g_seq_n ? medianf(g_seq, g_seq_n) : -1.0f;
            if (g_seq_n < 40 || fabsf(m - 0.1263f) > 0.002f) ok = 0;
            snprintf(det + strlen(det), sizeof(det) - strlen(det), "%u:%.4f ", r, m);
        }
        ck("S15 matrix", ok, "%s", det);
    }

    free(buf);
    printf("SYNTH: PASS=%d FAIL=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

/* ============================ FILE-батарея ============================ */
static int file_battery(const char *path)
{
    g_pass = g_fail = 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) { printf("FAIL открыть %s\n", path); return 1; }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *f = malloc((size_t)sz);
    if (!f || fread(f, 1, (size_t)sz, fp) != (size_t)sz) { free(f); fclose(fp); return 1; }
    fclose(fp);

    dff_t d;
    parse_dff(f, (size_t)sz, &d);
    printf("файл: %s (%ld Б) fs=%u ch=%d codec=%s dst=%d FRTE=%u DSTF=%u data@%llu+%llu\n",
           path, sz, d.fs, d.nch, d.codec, d.is_dst, d.frte_frames, d.dstf_frames,
           (unsigned long long)d.data_off, (unsigned long long)d.data_len);

    ck("F1 FRM8", sz >= 16 && tag4(f, "FRM8"), "магик на месте");
    ck("F2 form", d.form_ok, "тип формы DSD");
    ck("F3 PROP", d.prop_ok, "PROP/SND найден");
    ck("F4 FS", d.fs == DSD64_FS, "%u из PROP (цель 2822400)", d.fs);
    ck("F5 CHNL", d.nch == 2, "%d канала", d.nch);

    if (d.is_dst) {
        ck("F6 CMPR", strcmp(d.codec, "DST ") == 0, "кодек DST обнаружен");
        ck("F7 walk", d.dstf_frames > 0, "обход чанков чистый, DSTF=%u", d.dstf_frames);
        ck("F8 FRTE", d.frte_frames == d.dstf_frames, "FRTE=%u == DSTF=%u", d.frte_frames, d.dstf_frames);
        /* SKIP-вердикты: данные не подаются в vu_dsd напрямую */
        vu_dsd_init(d.fs ? d.fs : DSD64_FS, 2);
        emits_reset();
        ck("F9 skip.gate", g_emits == 0 && vu_dsd_active(), "гейт взведён, эмиссий 0 — SKIP корректный");
        float l0 = vu_dsd_level_left(), r0 = vu_dsd_level_right();
        ck("F10 skip.lvl", l0 == 0.0f && r0 == 0.0f, "уровни 0.0000/0.0000 до декода");
        ck("F11 win", (d.fs / 44100u) == 64u, "окно1 %u Б (DSD64)", d.fs / 44100u);
        uint32_t pps = pairs_per_sec(d.fs);
        ck("F12 ring", (pps * RING_MS / 1000u) / (d.fs / 44100u) == 253u, "кольцо 253 окон (~45.9 мс)");
        ck("F13 emit", (pps * EMIT_MS) / 1000u == 11642u, "шаг эмиссии 11642 пар (33 мс)");
        free(f);
        printf("FILE: PASS=%d FAIL=%d\n", g_pass, g_fail);
        return g_fail ? 1 : 0;
    }

    ck("F6 CMPR", strcmp(d.codec, "DSD ") == 0, "кодек DSD (несжатый)");
    ck("F7 walk", d.data_off > 0 && d.data_off + d.data_len <= (uint64_t)sz,
       "обход чанков чистый, данные @%llu+%llu",
       (unsigned long long)d.data_off, (unsigned long long)d.data_len);

    uint32_t rate = d.fs, pps = pairs_per_sec(rate);
    uint32_t half = sec_pairs(rate, 8);
    ck("F8 size", d.data_len == (uint64_t)half * 4u,
       "данные %llu Б == 16 с (2x8 с)", (unsigned long long)d.data_len);

    /* кормление файла: тихая половина -> громкая */
    const uint8_t *data = f + d.data_off;
    vu_dsd_init(rate, 2);
    emits_reset(); seq_reset(); g_pairs = 0;
    int first_seen = 0;
    uint32_t first_ms = 0;
    for (uint32_t i = 0; i < half * 2u; i++) {
        vu_dsd_feed_pair(data[2 * i], data[2 * i + 1]);
        g_pairs++;
        if (!first_seen && g_emits) { first_seen = 1; first_ms = g_pairs * 1000u / pps; }
        if (g_emits != g_seq_n) seq_add();
    }
    /* g_seq: первые 241 — тихая половина, остальные — громкая */
    int nq = g_emits / 2;
    float mq = medianf(g_seq, nq);
    float ml = medianf(g_seq + nq, g_seq_n - nq);
    ck("F9 medians", fabsf(mq - 0.1263f) <= 0.003f && fabsf(ml - 0.2960f) <= 0.003f,
       "медианы %.4f / %.4f (цели 0.1263 / 0.2960)", mq, ml);
    ck("F10 first+emits", first_seen && first_ms >= 60u && first_ms <= 72u && g_emits == 483,
       "первая эмиссия %u мс (цель 66), эмиссий %d (цель 483)", first_ms, g_emits);

    vu_dsd_pause();
    ck("F11 pause", vu_dsd_level_left() == 0.0f && vu_dsd_level_right() == 0.0f,
       "сброс по паузе 0.0000/0.0000");

    ck("F12 win", rate / 44100u == 64u, "окно1 64 Б");
    ck("F13 emitstep", (pps * EMIT_MS) / 1000u == 11642u, "шаг эмиссии 11642 пар");

    free(f);
    printf("FILE: PASS=%d FAIL=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}

/* CPU-чек: мкс/пару на 2М парах */
static void cpu_check(void)
{
    uint32_t rate = DSD64_FS;
    uint32_t n = 2000000u;
    uint8_t *buf = malloc(n * 2u);
    if (!buf) return;
    gen_sine(AMP_CAL, rate, n, buf, 0);
    vu_dsd_init(rate, 2);
    clock_t t0 = clock();
    for (uint32_t i = 0; i < n; i++) vu_dsd_feed_pair(buf[2 * i], buf[2 * i + 1]);
    double us = (double)(clock() - t0) / CLOCKS_PER_SEC * 1e6 / (double)n;
    printf("CPU: %.4f мкс/пару (%.1f%% ядра на 2.82 Мпар/с)\n", us, us * 2.8224);
    free(buf);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--selftest") != 0)
        return file_battery(argv[1]);

    int rc = 0;
    rc |= synth_battery();
    cpu_check();
    /* FILE-батарея на само-сгенерированном DFF */
    uint8_t *buf = malloc(sec_pairs(DSD64_FS, 16) * 2u);
    if (buf) {
        uint8_t *q = buf;
        gen_sine(AMP_CAL, DSD64_FS, sec_pairs(DSD64_FS, 8), q, 0);
        q += sec_pairs(DSD64_FS, 8) * 2u;
        gen_sine(AMP_LOUD, DSD64_FS, sec_pairs(DSD64_FS, 8), q, 0);
        if (build_dff(DSD64_FS, 2, "DSD coded (lossless)", buf,
                      (uint64_t)sec_pairs(DSD64_FS, 16) * 2u, "/tmp/synth_selftest.dff") == 0)
            rc |= file_battery("/tmp/synth_selftest.dff");
        free(buf);
    } else {
        printf("OOM на selftest-файле\n");
        rc = 1;
    }
    return rc;
}
