/*
 * ============================================================================
 *  dsd_dec.c — потоковый DSD-парсер (DSF/DFF) и упаковка в DoP
 *
 *  Подробности форматов и маркера — см. dsd_dec.h.
 * ============================================================================
 */

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>

#include "esp_log.h"

#include "dsd_dec.h"
#include "dst_dec.h"
#include "vu_dsd.h"
#include <math.h>
#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

/* [P2-5] VU-уровни мультиканального тракта (прототип здесь — без включения
 * ui.h, чтобы файл собирался и в host-бенче tools/bench_stubs). */
extern void ui_vu_set_levels(float left, float right);

static const char *TAG = "dsd_dec";

#define DSD_BLOCK_SIZE_DSF   4096   /* блок данных на канал в DSF */
#define DSD_MAX_CHANNELS     6      /* [P2-5] до 6 каналов (5.1); DoP/native остаются стерео */
#define DSD_CHUNK_DFF        16384  /* чанк чтения DFF */

/* ---- [P2-5] параметры конверсии DSD->PCM (порт tools/dsd2pcm.py) ---- */
#define PCM_HTAPS_N   48              /* половина симметричного 96-tap FIR */
#define PCM_CTABLES   6               /* (HTAPS_N + 7) / 8 */
#define PCM_FIFO      16              /* FIFO байтов фильтра */
#define PCM_FIFOMASK  (PCM_FIFO - 1)
#define PCM_NORM      3.0f            /* нормировка даунмикса: пик 2.714/3 = 0.905 */
#define PCM_TARGET_FS 352800u         /* целевая частота PCM (<= 384 кГц тракта) */

typedef enum { DSD_FMT_DSF = 0, DSD_FMT_DFF = 1 } dsd_format_t;

struct dsd_ctx_s {
    FILE     *f;
    dsd_format_t fmt;
    uint32_t dsd_rate;             /* Гц DSD-сэмплов */
    uint8_t  channels;
    bool     msb_first;            /* порядок DSD-бит внутри байта */
    uint8_t  bits_per_sample;      /* DSF: 1 или 8 */
    uint64_t bytes_left_per_ch;    /* сколько валидных байтов данных осталось (на канал) */
    uint64_t bytes_total_per_ch;   /* всего валидных байтов данных (на канал) */
    uint64_t samples_per_ch;       /* DSD-сэмплов на канал (для длительности) */
    uint64_t data_off;             /* офсет данных в файле (DSF) */
    uint64_t id3_off;              /* офсет ID3-метаданных (DSF: metadata ptr; DFF: 0) */

    /* DSF: channel-blocked данные (супергруппа = block_size байт на канал) */
    uint8_t *super;                /* channels * block_size */
    uint32_t block_size;
    uint32_t super_pos;            /* индекс байта внутри супергруппы */
    uint32_t super_valid;          /* валидных байтов в супергруппе (min по каналам) */

    /* DFF: потоковые данные (интерливированы по байтам) */
    uint8_t *stream_buf;
    size_t   stream_len, stream_pos;
    uint64_t stream_left;          /* байт данных, оставшихся в "DSD " chunk */

    uint8_t  rev8[256];            /* таблица bit-reverse (для LSB-first DSF) */

    /* DoP-состояние */
    uint32_t frame_cnt;

    /* DST-сжатые DFF: под-чанки FRTE/DSTF/DSTC внутри чанка "DST " */
    bool      is_dst;
    uint64_t  dst_num_frames;
    uint64_t  dst_start_off;
    uint64_t  dst_dsd_left_per_ch;
    uint64_t  dst_frame_idx;
    dst_handle_t dst_dec;
    uint8_t  *dst_fbuf;
    size_t    dst_fcap;
    uint8_t  *dst_out;
    size_t    dst_out_pos, dst_out_len;
    uint8_t  *dst_prev;

    /* [P2-5] мультиканал: конверсия DSD->PCM и даунмикс */
    uint8_t   ch_map[DSD_MAX_CHANNELS];  /* слот DSF -> индекс канала файла */
    bool      ch_map_valid;              /* порядок взят из CHNL (DFF) */
    uint32_t  pcm_dec;                   /* децимация 1/2/4 к <=352.8 кГц */
    float     pcm_wL[DSD_MAX_CHANNELS];  /* веса даунмикса по каналам файла */
    float     pcm_wR[DSD_MAX_CHANNELS];
    uint8_t   pcm_fifo[DSD_MAX_CHANNELS][PCM_FIFO];  /* FIFO фильтра, байты */
    uint8_t   pcm_pos[DSD_MAX_CHANNELS];
    double   *pcm_ms;                    /* ctables MSB-first: 6 x 256 (12 КБ) */
    double   *pcm_ls;                    /* ctables LSB-first: 6 x 256 */
};

typedef struct dsd_ctx_s dsd_ctx_t;

static esp_err_t parse_dst_container(dsd_ctx_t *ctx, uint64_t chunk_size);


/* --------------------------- DSF ------------------------------------------ */

/* Все поля DSF — little-endian */
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t le64(const uint8_t *p) { return le32(p) | ((uint64_t)le32(p + 4) << 32); }

static esp_err_t parse_dsf(dsd_ctx_t *ctx)
{
    /* Заголовок DSF до данных всегда = "DSD " (28) + "fmt " (52) + "data " (24)
     * — читаем буфером с запасом (ID3-метаданные в DSF лежат В КОНЦЕ файла). */
    uint8_t hdr[512];
    size_t n = fread(hdr, 1, sizeof(hdr), ctx->f);
    if (n < 128 || memcmp(hdr, "DSD ", 4) != 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    /* DSD chunk: id(4) + size(8) + total_file_size(8) + metadata_ptr(8 LE) */
    uint64_t id3_ptr = le64(hdr + 16);

    /* fmt chunk: ищем по маркеру "fmt " (не полагаемся на точные офсеты) */
    int fmt_off = -1, data_off = -1;
    for (size_t i = 12; i + 8 <= n; i++) {
        if (fmt_off < 0 && memcmp(&hdr[i], "fmt ", 4) == 0) fmt_off = (int)i;
        if (data_off < 0 && memcmp(&hdr[i], "data", 4) == 0) data_off = (int)i;
        if (fmt_off >= 0 && data_off >= 0) break;
    }
    if (fmt_off < 0 || data_off < 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    const uint8_t *fm = &hdr[fmt_off];
    /* DSF format id: 0 = DSD, 1 = DST (в DSF встречается — не поддерживаем) */
    if (le32(fm + 16) != 0) {
        ESP_LOGE(TAG, "DSF: format id=%lu (DST в DSF) — не поддерживается, используйте DFF",
                 (unsigned long)le32(fm + 16));
        return ESP_ERR_NOT_SUPPORTED;
    }
    /* Структура fmt DSF (сверено с ffmpeg libavformat/dsfdec.c, chunk size = 52):
     *  0..3 "fmt ", 4..11 size, 12..15 version (=1), 16..19 format id (=0),
     *  20..23 channel type (u32), 24..27 channel num (u32),
     *  28..31 sampling frequency (u32, Гц DSD-бит), 32..35 bits per sample
     *  (u32: 1 = LSB first, 8 = MSB first — это И порядок, и ширина),
     *  36..43 sample count (u64, сэмплов/бит на канал), 44..47 block size (u32),
     *  48..51 reserved. Отдельного поля bits order в DSF нет. */
    ctx->channels        = (uint8_t)le32(fm + 24);
    ctx->dsd_rate        = le32(fm + 28);
    uint32_t bits_field  = le32(fm + 32);
    uint64_t sample_cnt  = le64(fm + 36);
    ctx->block_size      = le32(fm + 44);

    /* bits=1: сэмпл = 1 бит, LSB first (практически все DSF-файлы);
     * bits=8: сэмпл = 1 байт, MSB first (редкий формат, файл в 8 раз больше). */
    ctx->bits_per_sample = (bits_field == 8) ? 8 : 1;
    ctx->msb_first       = (bits_field == 8);

    /* [P2-5] channel type по спеке DSF (fm+20): 0=mono, 1=stereo, 2=3ch,
     * 3=quad, 4=4ch, 5=5ch, 6=5.1. Расхождение — warning (часть рипов пишет
     * тип 3 для 3.0), файл принимается по фактическому числу каналов. */
    {
        static const uint8_t type_ch[7] = {1, 2, 3, 4, 4, 5, 6};
        uint32_t ch_type = le32(fm + 20);
        if (ch_type < 7 && ctx->channels != type_ch[ch_type])
            ESP_LOGW(TAG, "DSF: channel type=%lu, каналов=%u — расхождение, играем по факту",
                     (unsigned long)ch_type, ctx->channels);
    }
    if (ctx->channels == 0 || ctx->channels > DSD_MAX_CHANNELS) {
        ESP_LOGE(TAG, "DSF: каналов=%u — поддерживается 1..6", ctx->channels);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (ctx->block_size == 0 || ctx->block_size > DSD_BLOCK_SIZE_DSF) {
        ESP_LOGW(TAG, "DSF: block_size=%u — берём %u", (unsigned)ctx->block_size, DSD_BLOCK_SIZE_DSF);
        ctx->block_size = DSD_BLOCK_SIZE_DSF;
    }
    if (ctx->dsd_rate < 2822400 || ctx->dsd_rate % 16 != 0) {
        ESP_LOGE(TAG, "DSF: частота %lu Гц не поддерживается (кратность 16 обязательна)",
                 (unsigned long)ctx->dsd_rate);
        return ESP_ERR_NOT_SUPPORTED;
    }

    /* data chunk: id(4) + size(8) + reserved(12) -> данные */
    ctx->data_off = (uint64_t)data_off + 24;
    ctx->id3_off = id3_ptr;
    uint64_t data_size = le64(hdr + data_off + 4);

    /* валидные байты на канал: при bits=1 сэмпл=бит (байтов = ceil(n/8)),
     * при bits=8 сэмпл=байт (байтов = n) */
    uint64_t bytes_per_ch = (ctx->bits_per_sample == 1) ? ((sample_cnt + 7) / 8) : sample_cnt;
    ctx->bytes_left_per_ch = bytes_per_ch;
    ctx->bytes_total_per_ch = ctx->bytes_left_per_ch;
    ctx->samples_per_ch = sample_cnt;

    /* ограничение данных размером chunk'а (защита от кривых заголовков) */
    if (data_size / ctx->channels < bytes_per_ch) {
        ctx->bytes_left_per_ch = data_size / ctx->channels;
    }

    ctx->super = malloc((size_t)ctx->channels * ctx->block_size);
    if (ctx->super == NULL) return ESP_ERR_NO_MEM;
    ctx->super_pos = 0;
    ctx->super_valid = 0;

    if (fseek(ctx->f, (long)ctx->data_off, SEEK_SET) != 0) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

/* Прочитать следующую супергруппу DSF: channels * block_size байт.
 * Возврат: валидных байтов на канал (0 = EOF). */
static uint32_t dsf_read_super(dsd_ctx_t *ctx)
{
    if (ctx->bytes_left_per_ch == 0) return 0;
    uint32_t want = (ctx->bytes_left_per_ch < ctx->block_size)
                        ? (uint32_t)ctx->bytes_left_per_ch
                        : ctx->block_size;
    size_t got = fread(ctx->super, 1, (size_t)ctx->channels * ctx->block_size, ctx->f);
    uint32_t per_ch = (uint32_t)(got / ctx->channels);
    if (per_ch > ctx->block_size) per_ch = ctx->block_size;
    uint32_t valid = (per_ch < want) ? per_ch : want;   /* паддинг не читаем как данные */
    ctx->bytes_left_per_ch -= valid;
    ctx->super_pos = 0;
    ctx->super_valid = valid;
    return valid;
}

/* --------------------------- DFF ------------------------------------------ */

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static uint64_t be64(const uint8_t *p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }

static esp_err_t parse_dff(dsd_ctx_t *ctx)
{
    /* FRM8: id(4) + size(8 BE) + form type(4) — далее чанки id(4)+size(8 BE) */
    uint8_t head[16];
    if (fread(head, 1, 16, ctx->f) != 16) return ESP_ERR_NOT_SUPPORTED;
    if (memcmp(head, "FRM8", 4) != 0) return ESP_ERR_NOT_SUPPORTED;

    bool rate_ok = false, chnl_ok = false, cmpr_ok = false;
    bool have_dsd = false;
    uint64_t dsd_size = 0;

    while (!have_dsd) {
        uint8_t ch[12];
        if (fread(ch, 1, 12, ctx->f) != 12) break;
        uint64_t sz = be64(ch + 4);
        if (memcmp(ch, "FS ", 3) == 0 && sz >= 4) {
            uint8_t b[4];
            if (fread(b, 1, 4, ctx->f) != 4) break;
            ctx->dsd_rate = be32(b);
            rate_ok = true;
            if (sz > 4 && fseek(ctx->f, (long)((sz - 4) + (sz & 1)), SEEK_CUR) != 0) break;
        } else if (memcmp(ch, "CHNL", 4) == 0 && sz >= 2) {
            /* [P2-5] numChannels по спеке DSDIFF — u16 BE; часть рипов пишет
             * u32. Различаем по данным: у u32 старшие 2 байта нулевые.
             * Далее — ID каналов по 4 ASCII-байта (порядок для даунмикса). */
            uint8_t b[4];
            if (fread(b, 1, 2, ctx->f) != 2) break;
            uint32_t n = ((uint32_t)b[0] << 8) | b[1];
            uint64_t head = 2;                    /* прочитано байтов заголовка */
            if (sz >= 4) {
                uint8_t b2[2];
                if (fread(b2, 1, 2, ctx->f) != 2) break;
                if (b[0] == 0 && b[1] == 0) {     /* u32-кодировка (не по спеке) */
                    n = ((uint32_t)b2[0] << 8) | b2[1];
                    head = 4;
                } else {                          /* u16 по спеке: b2 — начало ID[0] */
                    if (fseek(ctx->f, -2, SEEK_CUR) != 0) break;
                    head = 2;
                }
            }
            ctx->channels = (uint8_t)n;
            chnl_ok = true;
            ctx->ch_map_valid = false;
            if (ctx->channels >= 1 && ctx->channels <= DSD_MAX_CHANNELS) {
                for (int c = 0; c < ctx->channels; c++) ctx->ch_map[c] = (uint8_t)c;
                uint64_t ids_need = (uint64_t)ctx->channels * 4;
                if (sz - head >= ids_need) {
                    static const char *ID[]  = {"FL  ","FR  ","C   ","LFE ","SL  ","SR  ",
                                                "BL  ","BR  ","ML  ","MR  "};
                    static const uint8_t SLOT[] = {0,1,2,3,4,5,4,5,0,1};
                    static const float WL[] = {1,0,0.70710678f,0.3f,0.70710678f,0.70710678f,
                                               0.70710678f,0.70710678f,1,0};
                    static const float WR[] = {0,1,0.70710678f,0.3f,0,0.70710678f,
                                               0,0.70710678f,0,1};
                    bool ok = true;
                    for (int c = 0; c < (int)ctx->channels; c++) {
                        uint8_t id[4];
                        if (fread(id, 1, 4, ctx->f) != 4) { ok = false; break; }
                        head += 4;
                        int k;
                        for (k = 0; k < (int)(sizeof(ID)/sizeof(ID[0])); k++)
                            if (memcmp(id, ID[k], 4) == 0) break;
                        if (k < (int)(sizeof(ID)/sizeof(ID[0]))) {
                            ctx->ch_map[c] = SLOT[k];
                            ctx->pcm_wL[c] = WL[k];
                            ctx->pcm_wR[c] = WR[k];
                        } else { ok = false; break; }
                    }
                    ctx->ch_map_valid = ok;
                }
            }
            /* [P2-5/P4-3] ID не распознаны или отсутствуют — порядок берём по DSF */
            if (!ctx->ch_map_valid)
                ESP_LOGW(TAG, "CHNL: ID каналов не распознаны (%u кан.) — порядок по DSF",
                         (unsigned)ctx->channels);
            if (sz > head && fseek(ctx->f, (long)((sz - head) + (sz & 1)), SEEK_CUR) != 0) break;
        } else if (memcmp(ch, "CMPR", 4) == 0 && sz >= 4) {
            uint8_t b[4];
            if (fread(b, 1, 4, ctx->f) != 4) break;
            if (memcmp(b, "DSD ", 4) == 0) {
                cmpr_ok = true;
            } else if (memcmp(b, "DST ", 4) == 0) {
                ctx->is_dst = true;
                cmpr_ok = true;
            } else {
                ESP_LOGE(TAG, "DFF: неизвестная компрессия %.4s", (const char *)b);
                return ESP_ERR_NOT_SUPPORTED;
            }
            if (sz > 4 && fseek(ctx->f, (long)((sz - 4) + (sz & 1)), SEEK_CUR) != 0) break;
        } else if (memcmp(ch, "DST ", 4) == 0 && ctx->is_dst) {
            esp_err_t e = parse_dst_container(ctx, sz);
            if (e != ESP_OK) return e;
            have_dsd = true;
            break;
        } else if (memcmp(ch, "DSD ", 4) == 0) {
            dsd_size = sz;
            have_dsd = true;
        } else if (sz == 0) {
            /* чанк без тела при нулевом размере: иначе цикл зациклится */
            break;
        } else {
            /* прочие чанки (ABSS, COMT, ...) — пропускаем с pad-байтом (IFF) */
            if (fseek(ctx->f, (long)(sz + (sz & 1)), SEEK_CUR) != 0) break;
        }
        if (sz > (1ULL << 40)) return ESP_ERR_NOT_SUPPORTED;   /* защита от кривого файла */
    }

    if (!have_dsd) return ESP_ERR_NOT_SUPPORTED;
    if (!chnl_ok || ctx->channels == 0 || ctx->channels > DSD_MAX_CHANNELS) {
        ESP_LOGE(TAG, "DFF: каналов=%u — поддерживается 1..6", ctx->channels);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!rate_ok || ctx->dsd_rate < 2822400 || ctx->dsd_rate % 16 != 0) {
        ESP_LOGE(TAG, "DFF: частота %lu Гц не поддерживается", (unsigned long)ctx->dsd_rate);
        return ESP_ERR_NOT_SUPPORTED;
    }
    (void)cmpr_ok;

    ctx->msb_first = true;    /* DSDIFF — MSB first */
    ctx->samples_per_ch = dsd_size * 8 / ctx->channels;
    ctx->stream_buf = malloc(DSD_CHUNK_DFF);
    if (ctx->stream_buf == NULL) return ESP_ERR_NO_MEM;
    ctx->stream_len = 0;
    ctx->stream_pos = 0;
    ctx->stream_left = dsd_size;
    ctx->bytes_total_per_ch = dsd_size / ctx->channels;
    return ESP_OK;
}

/* --------------------------- DST-контейнер (DFF) --------------------------- */

static esp_err_t parse_dst_container(dsd_ctx_t *ctx, uint64_t chunk_size)
{
    uint8_t h12[12];
    uint64_t pos = 0;

    if (fread(h12, 1, 12, ctx->f) != 12) return ESP_ERR_NOT_SUPPORTED;
    pos += 12;
    if (memcmp(h12, "FRTE", 4) != 0) {
        ESP_LOGE(TAG, "DST: первый под-чанк не FRTE");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (pos + 6 > chunk_size) return ESP_ERR_NOT_SUPPORTED;
    uint8_t fr[6];
    if (fread(fr, 1, 6, ctx->f) != 6) return ESP_ERR_NOT_SUPPORTED;
    pos += 6;
    ctx->dst_num_frames = be32(fr);
    uint16_t frate = (uint16_t)((fr[4] << 8) | fr[5]);
    if (frate != 75) {
        ESP_LOGE(TAG, "DST: frameRate=%u — поддерживается только 75 Гц", frate);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (pos & 1) {
        /* pad-байт после нечётных данных FRTE (6 байт) — правило IFF */
        pos++;
        if (fseek(ctx->f, 1, SEEK_CUR) != 0) return ESP_ERR_INVALID_STATE;
    }

    long cur = ftell(ctx->f);
    if (cur < 0) return ESP_ERR_INVALID_STATE;
    ctx->dst_start_off = (uint64_t)cur;

    uint64_t frames_seen = 0;
    while (pos < chunk_size) {
        if (fread(h12, 1, 12, ctx->f) != 12) break;
        pos += 12;
        uint64_t sz = be64(h12 + 4);
        if (memcmp(h12, "DSTF", 4) == 0) frames_seen++;
        if (sz > (1ULL << 40)) return ESP_ERR_NOT_SUPPORTED;
        if (fseek(ctx->f, (long)(sz + (sz & 1)), SEEK_CUR) != 0) break;
        pos += sz + (sz & 1);
    }
    if (frames_seen == 0 || ctx->dst_num_frames == 0) {
        ESP_LOGE(TAG, "DST: DSTF-фреймов не найдено");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (frames_seen != ctx->dst_num_frames) {
        ESP_LOGW(TAG, "DST: FRTE=%llu фреймов, фактически %llu",
                 (unsigned long long)ctx->dst_num_frames, (unsigned long long)frames_seen);
        ctx->dst_num_frames = frames_seen;
    }

    uint32_t frame_dsd_bits = ctx->dsd_rate / 75;
    ctx->samples_per_ch = (uint64_t)ctx->dst_num_frames * frame_dsd_bits;
    ctx->bytes_total_per_ch = (uint64_t)ctx->dst_num_frames * (frame_dsd_bits / 8);
    ctx->bytes_left_per_ch = ctx->bytes_total_per_ch;
    ctx->dst_dsd_left_per_ch = ctx->bytes_total_per_ch;

    size_t fb_total = (size_t)(frame_dsd_bits / 8) * ctx->channels;
    ctx->dst_fcap = (size_t)(frame_dsd_bits / 8) * ctx->channels + 4096;
    ctx->dst_fbuf = malloc(ctx->dst_fcap);
    ctx->dst_out = malloc(fb_total);
    ctx->dst_prev = malloc(fb_total);
    if (!ctx->dst_fbuf || !ctx->dst_out || !ctx->dst_prev) return ESP_ERR_NO_MEM;
    memset(ctx->dst_prev, 0x69, fb_total);
    ctx->dst_out_pos = 0; ctx->dst_out_len = 0;
    return ESP_OK;
}

/* Диагностика DST: сколько фреймов не декодировалось (вместо них —
 * повтор предыдущего). Лог: первая ошибка и далее каждые 16-ю. */
static uint32_t s_dst_err_frames = 0;

static esp_err_t dsd_dst_next_frame(dsd_ctx_t *ctx)
{
    while (1) {
        uint8_t h12[12];
        if (fread(h12, 1, 12, ctx->f) != 12) return ESP_ERR_NOT_FOUND;
        uint64_t sz = be64(h12 + 4);
        if (memcmp(h12, "DSTF", 4) == 0) {
            if (sz > ctx->dst_fcap) return ESP_ERR_NO_MEM;
            if (fread(ctx->dst_fbuf, 1, (size_t)sz, ctx->f) != (size_t)sz) return ESP_ERR_NOT_FOUND;
            if (sz & 1) {
                if (fseek(ctx->f, 1, SEEK_CUR) != 0) return ESP_ERR_NOT_FOUND;   /* P4c-3/P1-7: проверка позиционирования */
            }
            size_t fb_total = (size_t)(ctx->dsd_rate / 75 / 8) * ctx->channels;
            esp_err_t e = dst_decode_frame(ctx->dst_dec, ctx->dst_fbuf, (size_t)sz, ctx->dst_out);
            if (e != ESP_OK) {
                s_dst_err_frames++;
                if (s_dst_err_frames == 1 || (s_dst_err_frames % 16) == 0) {
                    ESP_LOGW(TAG, "DST: повреждённых фреймов %lu — повтор предыдущего",
                             (unsigned long)s_dst_err_frames);
                }
                memcpy(ctx->dst_out, ctx->dst_prev, fb_total);
            } else {
                memcpy(ctx->dst_prev, ctx->dst_out, fb_total);
            }
            ctx->dst_out_pos = 0;
            ctx->dst_out_len = fb_total;
            ctx->dst_frame_idx++;
            if (ctx->dst_dsd_left_per_ch >= fb_total / ctx->channels) {
                ctx->dst_dsd_left_per_ch -= fb_total / ctx->channels;
            } else {
                ctx->dst_dsd_left_per_ch = 0;
            }
            return ESP_OK;
        }
        if (sz > (1ULL << 40)) return ESP_ERR_NOT_SUPPORTED;
        if (fseek(ctx->f, (long)(sz + (sz & 1)), SEEK_CUR) != 0) return ESP_ERR_NOT_FOUND;
    }
}

static bool dsd_next_interleaved(dsd_ctx_t *h, uint8_t *bl, uint8_t *br)
{
    if (h->fmt == DSD_FMT_DSF) {
        if (h->super_pos >= h->super_valid) {
            if (dsf_read_super(h) == 0) return false;
        }
        uint8_t blv = h->super[h->super_pos];
        uint8_t brv = (h->channels >= 2) ? h->super[h->block_size + h->super_pos] : blv;
        *bl = h->msb_first ? blv : h->rev8[blv];
        *br = h->msb_first ? brv : h->rev8[brv];
        h->super_pos++;
        return true;
    }
    if (h->is_dst) {
        if (h->dst_out_pos >= h->dst_out_len) {
            if (dsd_dst_next_frame(h) != ESP_OK) return false;
        }
        *bl = h->dst_out[h->dst_out_pos];
        *br = (h->channels >= 2) ? h->dst_out[h->dst_out_pos + 1] : *bl;
        h->dst_out_pos += h->channels;
        return true;
    }
    if (h->stream_pos >= h->stream_len) {
        if (h->stream_left == 0) return false;
        size_t want = DSD_CHUNK_DFF;
        if (h->stream_left < want) want = (size_t)h->stream_left;
        size_t got = fread(h->stream_buf, 1, want, h->f);
        if (got == 0) return false;
        h->stream_len = got;
        h->stream_pos = 0;
        h->stream_left -= got;
    }
    *bl = h->stream_buf[h->stream_pos];
    *br = (h->channels >= 2) ? h->stream_buf[h->stream_pos + 1] : *bl;
    h->stream_pos += h->channels;
    return true;
}


/* ================= [P2-5] DSD->PCM (мультиканал) ===========================
 * Порт tools/dsd2pcm.py (FFmpeg libavcodec/dsd.c; фильтр dsd2pcm С. Геземанна):
 * 96 тапов = 2 x 48 симметричных, CTABLES = 6, FIFO 16 байт, double.
 * 8 DSD-бит -> один выходной сэмпл (fs = dsd_rate/8). Диапазон ~[-1..1]. */

static const float PCM_HTAPS[PCM_HTAPS_N] = {
 0.09950731974056658, 0.09562845727714668, 0.08819647126516944,
 0.07782552527068175, 0.06534876523171299, 0.05172629311427257,
 0.0379429484910187, 0.02490921351762261, 0.0133774746265897,
 0.003883043418804416, -0.003284703416210726, -0.008080250212687497,
 -0.01067241812471033, -0.01139427235000863, -0.0106813877974587,
 -0.009007905078766049, -0.006828859761015335, -0.004535184322001496,
 -0.002425035959059578, -0.0006922187080790708, 0.0005700762133516592,
 0.001353838005269448, 0.001713709169690937, 0.001742046839472948,
 0.001545601648013235, 0.001226696225277855, 0.0008704322683580222,
 0.0005381636200535649, 0.000266446345425276, 7.002968738383528e-05,
 -5.279407053811266e-05, -0.0001140625650874684, -0.0001304796361231895,
 -0.0001189970287491285, -9.396247155265073e-05, -6.577634378272832e-05,
 -4.07492895872535e-05, -2.17407957554587e-05, -9.163058931391722e-06,
 -2.017460145032201e-06, 1.249721855219005e-06, 2.166655190537392e-06,
 1.930520892991082e-06, 1.319400334374195e-06, 7.410039764949091e-07,
 3.423230509967409e-07, 1.244182214744588e-07, 3.130441005359396e-08
};

/* Построение ctables — дословный порт _tableinit() эталона. */
static void pcm_tables_build(dsd_ctx_t *h)
{
    for (int e = 0; e < 256; e++) {
        double acc[PCM_CTABLES] = {0};
        for (int m = 0; m < 8; m++) {
            double sign = (double)(((e >> (7 - m)) & 1) * 2 - 1);
            for (int t = 0; t < PCM_CTABLES; t++)
                acc[t] += sign * (double)PCM_HTAPS[t * 8 + m];
        }
        for (int t = 0; t < PCM_CTABLES; t++) {
            h->pcm_ms[(PCM_CTABLES - 1 - t) * 256 + e]       = acc[t];
            h->pcm_ls[(PCM_CTABLES - 1 - t) * 256 + h->rev8[e]] = acc[t];
        }
    }
}

static esp_err_t pcm_tables_init(dsd_ctx_t *h)
{
    if (h->pcm_ms != NULL) return ESP_OK;
    h->pcm_ms = malloc(sizeof(double) * PCM_CTABLES * 256);
    h->pcm_ls = malloc(sizeof(double) * PCM_CTABLES * 256);
    if (h->pcm_ms == NULL || h->pcm_ls == NULL) return ESP_ERR_NO_MEM;
    pcm_tables_build(h);
    return ESP_OK;
}

/* Сброс FIFO фильтра (после перемотки данные в FIFO невалидны). */
static void pcm_reset(dsd_ctx_t *h)
{
    ESP_LOGD(TAG, "PCM-конверсия: FIFO сброшен после перемотки");
    for (int c = 0; c < DSD_MAX_CHANNELS; c++) {
        memset(h->pcm_fifo[c], 0, PCM_FIFO);
        h->pcm_pos[c] = 0;
    }
}

/* Один байт DSD -> один фильтрованный сэмпл канала (дословный порт
 * Dsd2Pcm.translate эталона, в т.ч. реверс уходящего байта). */
static float pcm_translate_ch(dsd_ctx_t *h, int ch, uint8_t byte)
{
    const double *ct = h->msb_first ? h->pcm_ms : h->pcm_ls;
    uint8_t *buf = h->pcm_fifo[ch];
    uint8_t  pos = h->pcm_pos[ch];
    double   s;
    int j;

    buf[pos] = h->msb_first ? byte : h->rev8[byte];
    buf[(pos - PCM_CTABLES) & PCM_FIFOMASK] =
        h->rev8[buf[(pos - PCM_CTABLES) & PCM_FIFOMASK]];   /* реверс уходящего байта */
    s = 0.0;
    for (j = 0; j < PCM_CTABLES; j++) {
        s += ct[j * 256 + buf[(pos - j) & PCM_FIFOMASK]]
           + ct[j * 256 + buf[(pos - (PCM_CTABLES * 2 - 1) + j) & PCM_FIFOMASK]];
    }
    h->pcm_pos[ch] = (uint8_t)((pos + 1) & PCM_FIFOMASK);
    return (float)s;
}

/* Один байт DSD на КАЖДЫЙ канал (в порядке файла).
 * Возврат false = данные кончились. */
static bool dsd_next_multich(dsd_ctx_t *h, uint8_t *out)
{
    if (h->fmt == DSD_FMT_DSF) {
        if (h->super_pos >= h->super_valid) {
            if (dsf_read_super(h) == 0) return false;
        }
        for (int c = 0; c < h->channels; c++) {
            uint8_t v = h->super[(uint32_t)c * h->block_size + h->super_pos];
            out[c] = h->msb_first ? v : h->rev8[v];
        }
        h->super_pos++;
        return true;
    }
    if (h->is_dst) {
        if (h->dst_out_pos >= h->dst_out_len) {
            if (dsd_dst_next_frame(h) != ESP_OK) return false;
        }
        for (int c = 0; c < h->channels; c++)
            out[c] = h->dst_out[h->dst_out_pos + c];
        h->dst_out_pos += h->channels;
        return true;
    }
    /* DFF: интерлив-поток. Чанк выравнивается по полному кадру каналов —
     * на 6 каналах 16384 не делился нацело, читали за границей буфера. */
    if (h->stream_pos + h->channels > h->stream_len) {
        if (h->stream_left == 0) return false;
        size_t want = DSD_CHUNK_DFF;
        want -= want % (size_t)h->channels;
        if (h->stream_left < want) want = (size_t)h->stream_left;
        size_t got = fread(h->stream_buf, 1, want, h->f);
        if (got == 0) return false;
        h->stream_len = got;
        h->stream_pos = 0;
        h->stream_left -= got;
    }
    for (int c = 0; c < h->channels; c++)
        out[c] = h->stream_buf[h->stream_pos + c];
    h->stream_pos += h->channels;
    return true;
}

/* Веса даунмикса по порядку DSF (когда порядок из CHNL не определён):
 * 1:L; 2:L,R; 3:L,R,C; 4:quad L,R,LS,RS; 5:L,R,C,LS,RS; 6:FL,FR,C,LFE,SL,SR */
static void dsd_pcm_weights(dsd_ctx_t *h)
{
    float *L = h->pcm_wL, *R = h->pcm_wR;
    const float S = 0.70710678f, F = 0.3f;
    for (int c = 0; c < DSD_MAX_CHANNELS; c++) { L[c] = R[c] = 0.0f; }
    switch (h->channels) {
    case 1: L[0] = R[0] = 1.0f; break;
    case 2: L[0] = R[1] = 1.0f; break;
    case 3: L[0] = R[1] = 1.0f; L[2] = R[2] = S; break;
    case 4: L[0] = R[1] = 1.0f; L[2] = S; R[3] = S; break;
    case 5: L[0] = R[1] = 1.0f; L[2] = R[2] = S; L[3] = S; R[4] = S; break;
    default: /* 6 */
        L[0] = R[1] = 1.0f; L[2] = R[2] = S; L[3] = R[3] = F; L[4] = S; R[5] = S; break;
    }
}

/* Мультиканальное чтение: конверсия + даунмикс N.1 -> 2.0.
 * VU — до нормировки: RMS суммы по сторонам в единицах полной шкалы. */
/* [D3b] Кольцо RMS-интеграции мультиканального DSD->PCM тракта: 14 вызовов
 * (блок до 8192 сэмплов = 23.2 мс на 352.8 кГц) ~ 325 мс = ~13 периодов
 * рябящей компоненты тона 20 Гц. Гейт заполнения и сброс по паузе — как
 * в i2s_out.c [D3]. Уровни — до нормировки даунмикса (полная шкала). */
#define VU_RING_DSD_N 14
static double s_dsd_sq[2][VU_RING_DSD_N];
static size_t s_dsd_fr[VU_RING_DSD_N];
static int    s_dsd_n = 0, s_dsd_pos = 0;

size_t dsd_read_pcm(dsd_handle_t h, int32_t *out, size_t max_samples, bool *eof)
{
    if (h == NULL || out == NULL || max_samples < 2) {
        if (eof) *eof = true;
        return 0;
    }
    if (eof) *eof = false;
    if (h->channels <= 2) return 0;              /* мультиканал не нужен */
    if (h->pcm_ms == NULL) {                     /* ленивая инициализация */
        if (pcm_tables_init(h) != ESP_OK) { if (eof) *eof = true; return 0; }
        if (!h->ch_map_valid) dsd_pcm_weights(h);
    }

    size_t max_frames = max_samples / 2;
    size_t produced = 0;
    double sumL = 0.0, sumR = 0.0;               /* для VU: до нормировки */
    size_t  vu_n = 0;

    while (produced < max_frames) {
        float acc[DSD_MAX_CHANNELS] = {0};
        bool  got = true;

        for (uint32_t d = 0; d < h->pcm_dec && got; d++) {
            uint8_t bytes[DSD_MAX_CHANNELS];
            if (!dsd_next_multich(h, bytes)) { got = false; break; }
            for (int c = 0; c < h->channels; c++)
                acc[c] += pcm_translate_ch(h, c, bytes[c]);
        }
        if (!got) { if (eof) *eof = true; break; }

        float L = 0.0f, R = 0.0f;
        for (int c = 0; c < h->channels; c++) {
            float s = acc[c] / (float)h->pcm_dec;   /* усредняющая децимация */
            L += h->pcm_wL[c] * s;
            R += h->pcm_wR[c] * s;
        }
        sumL += (double)L * L;
        sumR += (double)R * R;
        vu_n++;

        float Ln = L / PCM_NORM, Rn = R / PCM_NORM;   /* пик 0.905 — без клиппинга */
        if (Ln >  1.0f) Ln =  1.0f;
        if (Ln < -1.0f) Ln = -1.0f;

        if (Rn >  1.0f) Rn =  1.0f;
        if (Rn < -1.0f) Rn = -1.0f;
        out[produced * 2]     = lrintf(Ln * 8388607.0f) << 8;
        out[produced * 2 + 1] = lrintf(Rn * 8388607.0f) << 8;
        produced++;
    }

    if (vu_n > 0) {
#if defined(ESP_PLATFORM)
        static TickType_t s_dsd_last = 0;
        static bool s_dsd_init = false;
        TickType_t now = xTaskGetTickCount();
        if (!s_dsd_init || (now - s_dsd_last) > pdMS_TO_TICKS(250)) {
            s_dsd_n = 0; s_dsd_pos = 0; s_dsd_init = true;
        }
        s_dsd_last = now;
#endif
        s_dsd_sq[0][s_dsd_pos] = sumL; s_dsd_sq[1][s_dsd_pos] = sumR;
        s_dsd_fr[s_dsd_pos] = vu_n;
        if (s_dsd_n < VU_RING_DSD_N) s_dsd_n++;
        s_dsd_pos = (s_dsd_pos + 1) % VU_RING_DSD_N;
        if (s_dsd_n >= VU_RING_DSD_N) {   /* гейт заполнения кольца */
            double tl = 0.0, tr = 0.0, tn = 0.0;
            for (int k = 0; k < VU_RING_DSD_N; k++) {
                tl += s_dsd_sq[0][k]; tr += s_dsd_sq[1][k];
                tn  += (double)s_dsd_fr[k];
            }
            ui_vu_set_levels((float)sqrt(tl / tn), (float)sqrt(tr / tn));
        }
    }
    return produced * 2;
}

/* --------------------------- Открытие -------------------------------------- */

esp_err_t dsd_open(const char *path, dsd_info_t *out, dsd_handle_t *h)
{
    if (path == NULL || out == NULL || h == NULL) return ESP_ERR_INVALID_ARG;
    *h = NULL;

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "Не открыть файл: %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    dsd_ctx_t *ctx = calloc(1, sizeof(dsd_ctx_t));
    if (ctx == NULL) { fclose(f); return ESP_ERR_NO_MEM; }
    ctx->f = f;

    esp_err_t err;
    uint8_t sig[4];
    if (fread(sig, 1, 4, f) != 4) { err = ESP_ERR_NOT_SUPPORTED; goto fail; }
    if (fseek(f, 0, SEEK_SET) != 0) { err = ESP_ERR_INVALID_STATE; goto fail; }

    if (memcmp(sig, "DSD ", 4) == 0) {
        ctx->fmt = DSD_FMT_DSF;
        err = parse_dsf(ctx);
    } else if (memcmp(sig, "FRM8", 4) == 0) {
        ctx->fmt = DSD_FMT_DFF;
        err = parse_dff(ctx);
    } else {
        err = ESP_ERR_NOT_SUPPORTED;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Заголовок DSD не распознан (%s)", path);
        goto fail;
    }

    /* bit-reverse таблица для LSB-first DSF */
    for (int i = 0; i < 256; i++) {
        uint8_t r = 0, v = (uint8_t)i;
        for (int b = 0; b < 8; b++) r = (uint8_t)((r << 1) | (v & 1)), v >>= 1;
        ctx->rev8[i] = r;
    }

    out->dsd_rate = ctx->dsd_rate;
    out->channels = ctx->channels;
    out->dop_fs = ctx->dsd_rate / 16;

    /* [P2-6] VU-DSD: интегратор уровня на сырых байтах (DoP/native).
     * Каналы > 2 не активирует — их метер кормит dsd_read_pcm сам. */
    vu_dsd_init(ctx->dsd_rate, ctx->channels);
    out->fmt_name = (ctx->fmt == DSD_FMT_DSF) ? "DSF" : "DFF";
    out->samples_per_ch = ctx->samples_per_ch;
    out->seconds = (uint32_t)(ctx->samples_per_ch / (ctx->dsd_rate ? ctx->dsd_rate : 1));

    /* [P2-5] мультиканал: конверсия DSD->PCM (DoP/native — только стерео) */
    out->pcm_fs = 0;
    if (ctx->channels > 2) {
        ctx->pcm_dec = (ctx->dsd_rate / 8 + PCM_TARGET_FS - 1) / PCM_TARGET_FS;
        if (ctx->pcm_dec < 1) ctx->pcm_dec = 1;
        out->pcm_fs = (ctx->dsd_rate / 8) / ctx->pcm_dec;
        if (pcm_tables_init(ctx) != ESP_OK) { err = ESP_ERR_NO_MEM; goto fail; }
        if (!ctx->ch_map_valid) dsd_pcm_weights(ctx);
        ESP_LOGI(TAG, " -> мультиканал %u ch: DSD->PCM %lu Гц (децимация x%u)",
                 ctx->channels, (unsigned long)out->pcm_fs, (unsigned)ctx->pcm_dec);
    }

    if (ctx->is_dst) {
        ctx->dst_dec = dst_open(ctx->dsd_rate, ctx->channels);
        if (ctx->dst_dec == NULL) {
            ESP_LOGE(TAG, "DST: декодер не создан (rate %lu, ch %u)",
                     (unsigned long)ctx->dsd_rate, ctx->channels);
            goto fail;
        }
    }

    ESP_LOGI(TAG, "%s: DSD %lu Гц, %d кан., ~%lu с%s",
             out->fmt_name, (unsigned long)ctx->dsd_rate, ctx->channels,
             (unsigned long)out->seconds,
             ctx->is_dst ? ", DST-сжатие (75 фрейм/с)" : "");
    if (!ctx->is_dst) {
        ESP_LOGI(TAG, " -> DoP %lu Гц", (unsigned long)out->dop_fs);
    }
    *h = ctx;
    return ESP_OK;

fail:
    fclose(f);
    free(ctx->pcm_ms);
    free(ctx->pcm_ls);
    free(ctx->super);
    free(ctx->stream_buf);
    free(ctx);
    return err;
}

void dsd_close(dsd_handle_t h)
{
    if (h == NULL) return;
    if (h->f) fclose(h->f);
    vu_dsd_pause();   /* сброс кольца VU: без него после перемотки ~46 мс «призрак» уровня */
    if (h->dst_dec) dst_close(h->dst_dec);
    free(h->dst_fbuf);
    free(h->dst_out);
    free(h->dst_prev);
    free(h->pcm_ms);
    free(h->pcm_ls);
    free(h->super);
    free(h->stream_buf);
    free(h);
}

/* --------------------------- Чтение DoP ------------------------------------ */

size_t dsd_read_dop(dsd_handle_t h, int32_t *out, size_t max_samples, bool *eof)
{
    if (h == NULL || out == NULL || max_samples < 2) {
        if (eof) *eof = true;
        return 0;
    }
    size_t max_frames = max_samples / 2;
    size_t produced = 0;

    while (produced < max_frames) {
        uint8_t dl, dr;
        if (!dsd_next_interleaved(h, &dl, &dr)) break;
        vu_dsd_feed_pair(dl, dr);   /* [P2-6] VU ДО упаковки DoP-маркеров */
        uint8_t marker = ((h->frame_cnt / 256) & 1) ? 0xFA : 0x05;
        h->frame_cnt++;
        out[produced * 2]     = ((int32_t)marker << 24) | ((int32_t)dl << 16);
        out[produced * 2 + 1] = ((int32_t)marker << 24) | ((int32_t)dr << 16);
        produced++;
    }

    if (eof) *eof = (produced < max_frames);
    return produced * 2;
}

/* Режим DSD (DoP / Native) */
static dsd_play_mode_t s_dsd_mode = DSD_MODE_DOP;

void dsd_play_mode_set(dsd_play_mode_t m)
{
    s_dsd_mode = m;
}

dsd_play_mode_t dsd_play_mode_get(void)
{
    return s_dsd_mode;
}

/* Сырой DSD-поток (интерлив L,R, MSB-first) — для native DSD (без DoP-маркеров). */
size_t dsd_read_raw(dsd_handle_t h, uint8_t *out, size_t max_bytes, bool *eof)
{
    if (h == NULL || out == NULL || max_bytes < 2) {
        if (eof) *eof = true;
        return 0;
    }
    size_t produced = 0;
    while (produced + 2 <= max_bytes) {
        uint8_t bl, br;
        if (!dsd_next_interleaved(h, &bl, &br)) break;
        vu_dsd_feed_pair(bl, br);   /* [P2-6] тот же интегратор на native */
        out[produced++] = bl;
        out[produced++] = br;
    }
    if (eof) *eof = (produced < max_bytes);
    return produced;
}

/* --------------------------- Помощник -------------------------------------- */

bool dsd_is_dsd_path(const char *url)
{
    if (url == NULL) return false;
    const char *dot = strrchr(url, '.');
    if (dot == NULL) return false;
    return strncasecmp(dot, ".dsf", 4) == 0 || strncasecmp(dot, ".dff", 4) == 0;
}

void dsd_get_progress(dsd_handle_t h, uint64_t *pos, uint64_t *total)
{
    if (pos)   *pos = 0;
    if (total) *total = 0;
    if (h == NULL) return;
    uint64_t t = h->bytes_total_per_ch;
    uint64_t left = h->dst_dsd_left_per_ch;
    if (h->fmt == DSD_FMT_DSF) left = h->bytes_left_per_ch;
    else if (!h->is_dst) left = h->stream_left / h->channels;
    if (t < left) left = t;   /* защита от кривых заголовков */
    if (pos)   *pos = t - left;
    if (total) *total = t;
}

/* Частота DSD-сэмплов файла (для перевода байтов прогресса в мс). */
uint32_t dsd_get_rate(dsd_handle_t h)
{
    return (h == NULL) ? 0 : h->dsd_rate;
}

/* Перемотка: миллисекунды -> байтовый офсет данных на канал.
 * DSF: кратен block_size (супергруппа читается блоками по каналам);
 * DFF: интерливированные байты — офсет умножается на каналы.
 * DoP-маркер сбрасывается на 0x05 (фаза начинается заново). */
esp_err_t dsd_seek_ms(dsd_handle_t h, uint32_t ms)
{
    if (h == NULL || h->f == NULL) return ESP_ERR_INVALID_STATE;
    if (h->bytes_total_per_ch == 0) return ESP_ERR_NOT_SUPPORTED;

    uint64_t bytes_per_sec = (uint64_t)h->dsd_rate / 8;
    uint64_t want = (bytes_per_sec * (uint64_t)ms) / 1000;
    if (want >= h->bytes_total_per_ch) {
        want = (h->bytes_total_per_ch > 0) ? h->bytes_total_per_ch - 1 : 0;
    }

    if (h->is_dst) {
        uint64_t target = (uint64_t)ms * 75 / 1000;
        if (target >= h->dst_num_frames) target = h->dst_num_frames - 1;
        if (fseek(h->f, (long)h->dst_start_off, SEEK_SET) != 0) return ESP_FAIL;
        uint64_t skip = target;
        while (skip > 0) {
            uint8_t h12[12];
            if (fread(h12, 1, 12, h->f) != 12) return ESP_FAIL;
            uint64_t sz = be64(h12 + 4);
            if (memcmp(h12, "DSTF", 4) == 0) {
                skip--;
                if (fseek(h->f, (long)(sz + (sz & 1)), SEEK_CUR) != 0) return ESP_FAIL;
            } else {
                if (sz > (1ULL << 40)) return ESP_ERR_NOT_SUPPORTED;
                if (fseek(h->f, (long)(sz + (sz & 1)), SEEK_CUR) != 0) return ESP_FAIL;
            }
        }
        h->dst_frame_idx = target;
        h->dst_dsd_left_per_ch = h->bytes_total_per_ch - (uint64_t)target * (h->dsd_rate / 75 / 8);
        h->dst_out_pos = h->dst_out_len = 0;
        h->frame_cnt = 0;
        pcm_reset(h);                       /* [P2-5] FIFO конверсии невалиден после seek */
        ESP_LOGI(TAG, "DST seek: %lu мс -> фрейм %llu из %llu",
                 (unsigned long)ms, (unsigned long long)target,
                 (unsigned long long)h->dst_num_frames);
        return ESP_OK;
    }

    uint64_t file_off;
    if (h->fmt == DSD_FMT_DSF) {
        want -= want % h->block_size;                 /* начало супергруппы */
        file_off = h->data_off + want;
        h->bytes_left_per_ch = h->bytes_total_per_ch - want;
        h->super_pos = 0;
        h->super_valid = 0;
    } else {
        uint64_t want_int = want * h->channels;       /* интерливированные байты */
        file_off = h->data_off + want_int;
        h->stream_left = (h->bytes_total_per_ch * h->channels) - want_int;
        h->stream_pos = h->stream_len = 0;
    }
    if (fseek(h->f, (long)file_off, SEEK_SET) != 0) {
        return ESP_FAIL;
    }
    h->frame_cnt = 0;                                  /* маркер DoP с начала фазы */
    pcm_reset(h);                                      /* [P2-5] FIFO конверсии невалиден после seek */
    ESP_LOGI("dsd", "seek: %lu мс -> офсет %llu (на канал)",
             (unsigned long)ms, (unsigned long long)(file_off - h->data_off));
    return ESP_OK;
}

/* Офсет ID3-метаданных (0 = нет; DFF пока без тегов — см. README). */
uint64_t dsd_get_id3_offset(dsd_handle_t h)
{
    return (h == NULL) ? 0 : h->id3_off;
}

/* Прочитать ID3-блок в buf (до cap байт). Возврат: прочитано байт (0 = нет). */
size_t dsd_read_id3(dsd_handle_t h, uint8_t *buf, size_t cap)
{
    if (h == NULL || buf == NULL || cap == 0 || h->id3_off == 0 || h->f == NULL) return 0;
    long cur = ftell(h->f);
    if (fseek(h->f, (long)h->id3_off, SEEK_SET) != 0) return 0;
    size_t got = fread(buf, 1, cap, h->f);
    if (cur >= 0) fseek(h->f, cur, SEEK_SET);
    return got;
}
