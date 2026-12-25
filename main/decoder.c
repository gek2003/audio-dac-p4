/*
 * ============================================================================
 *  decoder.c — конвейер воспроизведения: HTTP-поток -> декодер -> I²S
 *  ESP-IDF v6.1, компонент espressif/esp_audio_codec (v2.6.x)
 *
 *  Пайплайн:
 *    http_source (task) --ringbuf 256 КБ (PSRAM)--> decoder (task)
 *      --esp_audio_simple_dec_process--> PCM --конверсия в 32 бит-->
 *      i2s_out_write --> I²S-мастер --> ES9039Q2M (I²S-slave)
 *
 *  Формат источника определяется по расширению URL: .mp3 -> MP3,
 *  .flac -> FLAC, .wav -> WAV; если расширения нет (интернет-радио) —
 *  по умолчанию MP3 (типичный формат Icecast-потоков). Тип можно задать
 *  вручную через decoder_set_type().
 *
 *  DSD-файлы (.dsf/.dff с SD) идут своим пайплайном: dsd_dec.c читает их
 *  напрямую (fopen/fread, без ringbuf) и упаковывает в DoP (маркер 0x05/0xFA
 *  в старших битах, см. dsd_dec.h); DAC переводится на вход DoP через
 *  es9039_set_input(ES9039_INPUT_DOP), по завершении — обратно на PCM.
 *
 *  Связка с DAC (es9039q2m_esp32p4_driver.c):
 *    DAC работает в ASYNC slave — MCLK идёт от локального генератора
 *    NDK NZ2520SDA 49,152 МГц на плате, P4 подаёт только BCLK/LRCK/DATA.
 *    При первом декодированном кадре читаются sample_rate/bits_per_sample/
 *    channel, при смене частоты вызывается es9039_switch_frequency() с
 *    колбэком i2s_out_apply_fs(): DAC сначала mute, затем пересборка
 *    BCLK/LRCK (MCLK не меняется), ожидание SRC lock, затем unmute — без щелчков.
 *
 *  Данные декодера всегда приводятся к 32-битным сэмплам (старшие разряды
 *  впереди, стандарт I²S): 16 бит <<16, 24 бит <<8, 32 бит без изменений.
 *  Mono-каналы дублируются в оба слота.
 *
 *  [P2-23] Fallback-тракт ES8311 всегда играет 48000 Гц: входные частоты,
 *  отличные от 48к (44,1к и прочие), ресемплируются (rs_resample, линейная
 *  интерполяция) ПЕРЕД конверсией в 32-битные слоты. Без ресемпла декодер
 *  выдаёт 44100 сэмплов/с, DMA канала 48000 съедает их с дефицитом ~81 мс/с —
 *  гарантированный underrun (прерывистое тремоло) и сдвиг высоты ~9%.
 *
 *  [P2-23] Декодер закреплён за CPU1 (xTaskCreatePinnedToCore): при плавающем
 *  размещении задача могла попасть на CPU0 (LVGL, esp-hosted) и вытесняться —
 *  подача в тракт падала до ~64%, звучала морзянка, экран голодал.
 *
 *  Память (README esp_audio_codec): MP3 ~28 КБ heap, FLAC ~89 КБ heap,
 *  стек задачи декодера ~20 КБ.
 * ============================================================================
 */

#include <string.h>
#include <strings.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "audio_pipeline.h"

#include "esp_audio_dec_default.h"
#include "esp_audio_dec_reg.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "dsd_dec.h"
#include "dsd_native.h"
#include "phono_adc.h"
#include "meta.h"
#include "es9039q2m_esp32p4_driver.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

/* Прототип из es9039q2m_esp32p4_driver.c (файл без отдельного .h) */
extern esp_err_t es9039_switch_frequency(void (*apply_cb)(void *), void *arg,
                                          uint32_t lock_timeout_ms, uint32_t fs_hz);

/* Прототипы i2s_out — в i2s_out.h (P4b: паузу использует и dec_req) */

// Определения глобальных переменных
static volatile bool     s_seek_pending = false;
static volatile uint32_t s_seek_ms;
static const char *TAG = "decoder";

#define DEC_RING_SIZE        (256 * 1024)   /* буфер между HTTP-читателем и декодером */
#define DEC_READ_CHUNK       8192           /* чанк чтения из ringbuf */
#define DEC_OUT_BUF_MIN      (64 * 1024)    /* стартовый выходной буфер PCM */
#define DEC_TASK_STACK       20480          /* ~20 КБ по рекомендации README компонента */
#define DEC_TASK_PRIO        11
#define DEC_TASK_CORE        1              /* [P2-23] CPU1: CPU0 занят LVGL/esp-hosted */
#define DEC_STOP_DRAIN_MS    2000
#define DEC_ACC_SIZE         (DEC_READ_CHUNK + 16 * 1024)  /* [P3-EOS] carry + чанк */

#include "i2s_out.h"

/* ====================== [P2-19] Xing/Info/VBRI-сканер ======================
 * MP3 VBR: заголовки Xing/Info (первый кадр: FRAMES/BYTES/TOC) и VBRI
 * (Fraunhofer) дают точную длительность и таблицу для seek. Сканируем голову
 * файла: ID3v2 пропускаем без накопления, затем до 8 КБ под пробу тега.
 * Состояние живёт внутри decoder_ctx_t (head 8 КБ) — без heap. */

typedef struct {
    /* вход */
    bool        enabled;        /* сканер активен (MP3-файл, не радио) */
    bool        restored;       /* состояние восстановлено из снапшота */
    /* ID3v2 */
    uint8_t     id3_state;      /* 0 нет данных, 1 идёт пропуск ID3v2,
                                   2 ID3v2 нет, 3 ID3v2 пропущен */
    uint8_t     id3_hdr[16];    /* мини-буфер заголовка ID3v2 (10 байт) */
    uint8_t     id3_have;
    uint32_t    id3_left;       /* байт тела ID3v2 осталось пропустить */
    uint32_t    id3_skipped;    /* всего пропущено (для data_off) */
    bool        id3_flushed;    /* префикс-буфер отдан в head */
    /* найденный тег */
    int         kind;           /* 0 нет, 1 Xing/Info, 2 VBRI */
    bool        info_flag;      /* тег Info (CBR) */
    uint32_t    fs;             /* sample rate кадра с тегом */
    uint32_t    spf;            /* samples per frame */
    uint32_t    frames;         /* frames из тега */
    uint32_t    tbytes;         /* bytes из тега */
    uint32_t    data_off;       /* офсет первого аудио-кадра от начала файла */
    uint32_t    first_len;      /* длина кадра с тегом */
    bool        toc_ok;         /* таблица валидна */
    uint8_t     toc[100];       /* Xing: позиции, 0..255 */
    /* VBRI */
    uint16_t    vbr[64];        /* записи, нормализованы в 0..255 */
    uint8_t     vbr_cnt;
    uint8_t     vbr_fpe;        /* frames per entry */
    uint32_t    vbr_scale;      /* делитель записи (0 => 1) */
    /* конвейер */
    bool        tag_pending;    /* тег разобран, ждём вторую синхронизацию */
    bool        done;           /* сканирование завершено */
    uint32_t    head_len;       /* байт в буфере головы */
    uint32_t    scan;           /* позиция разбора в head */
    uint8_t     head[8192];     /* буфер головы (статически в контексте) */
} xing_scan_t;

int         mp3_hdr_parse(const uint8_t *p, uint32_t *fs, uint32_t *spf, uint32_t *len);
void        mp3_xing_init(xing_scan_t *x, bool enabled);
void        mp3_xing_feed(xing_scan_t *x, const uint8_t *data, size_t len);
void        mp3_xing_finish(xing_scan_t *x);
uint32_t    mp3_xing_total_ms(const xing_scan_t *x);
uint64_t    mp3_xing_seek_offset(const xing_scan_t *x, uint32_t ms);

typedef struct {
    char                       url[512];
    bool                       is_stream;
    bool                       stop_requested;
    bool                       registered;
    bool                       paused;
    TaskHandle_t               task;
    RingbufHandle_t            ring;
    esp_audio_simple_dec_handle_t dec;
    decoder_type_t             type_override;
    uint8_t                   *read_buf;
    uint8_t                   *out_buf;
    uint32_t                   out_buf_size;
    uint8_t                   *pcm_buf;      /* [P3-PCM] выход декодера (до конверсии) */
    uint32_t                   pcm_buf_size;
    uint8_t                   *acc_buf;      /* [P3-EOS] накопитель входа (carry+чанк) */
    size_t                     carry_len;    /* [P3-EOS] необработанный хвост входа */
    xing_scan_t                xing;         /* [P2-19] Xing/Info/VBRI-сканер */
    uint32_t                   current_fs;
    uint8_t                    current_bits;
    uint8_t                    current_channel;
    dsd_handle_t               dsd;          /* активный DSD-файл (для прогресса) */
    uint64_t                   samples;      /* декодированных сэмплов на канал (позиция) */
    uint64_t                   consumed;     /* сжатых байт потреблено из источника */
    uint32_t                   info_bitrate; /* битрейт от декодера, бит/с (0 = нет) */
} decoder_ctx_t;

/* Колбэк конца трека — вне ctx, чтобы decoder_start (memset) его не затирал */
static void (*s_on_finish_cb)(void) = NULL;

static decoder_ctx_t s_dec = { .stop_requested = true };

/* Дефолт типа декодера, задаваемый decoder_set_type(); не сбрасывается в decoder_start */
static decoder_type_t s_type_default = DEC_TYPE_AUTO;

/* --------------------- Регистрация декодеров ----------------------------- */

static esp_err_t register_decoders_once(void)
{
    if (s_dec.registered) {
        return ESP_OK;
    }
    esp_audio_err_t err1 = esp_audio_dec_register_default();
    esp_audio_err_t err2 = esp_audio_simple_dec_register_default();
    if (err1 != ESP_AUDIO_ERR_OK || err2 != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Регистрация декодеров: frame=0x%x simple=0x%x", err1, err2);
        return ESP_FAIL;
    }
    s_dec.registered = true;
    return ESP_OK;
}

static esp_audio_simple_dec_type_t detect_type(const char *url, decoder_type_t override)
{
    if (override == DEC_TYPE_MP3)  return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    if (override == DEC_TYPE_FLAC) return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
    if (override == DEC_TYPE_WAV)  return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;

    /* AUTO: по расширению URL */
    const char *path_end = strstr(url, "?");
    const char *dot = strrchr(url, '.');
    if (dot != NULL && (path_end == NULL || dot < path_end)) {
        if (strncasecmp(dot, ".mp3", 4) == 0)  return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
        if (strncasecmp(dot, ".flac", 5) == 0) return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
        if (strncasecmp(dot, ".wav", 4) == 0)  return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
        if (strncasecmp(dot, ".aac", 4) == 0)  return ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    }
    /* Радиопоток без расширения: типичный Icecast — MP3 */
    return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
}

/* ====================== [P2-19] Xing/Info/VBRI-сканер ====================== */

static const uint16_t mp3_br_l3_m1[15] =   /* MPEG1 Layer III, кбит/с */
    {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320};
static const uint16_t mp3_br_l3_m2[15] =   /* MPEG2/2.5 Layer III, кбит/с */
    {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160};
static const uint16_t mp3_fs_tab[3] = {44100, 48000, 32000};
static const uint16_t mp3_fs_tab2[3] = {22050, 24000, 16000};

int mp3_hdr_parse(const uint8_t *p, uint32_t *fs, uint32_t *spf, uint32_t *len)
{
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return -1;
    int version = (p[1] >> 3) & 3;      /* 0 = 2.5, 1 = resv, 2 = 2, 3 = 1 */
    int layer   = (p[1] >> 1) & 3;      /* 1 = Layer III */
    if (version == 1 || layer != 1) return -1;
    int bidx = (p[2] >> 4) & 15;
    int sfi  = (p[2] >> 2) & 3;
    if (bidx == 0 || bidx == 15 || sfi == 3) return -1;
    int pad = (p[2] >> 1) & 1;
    /* [FIX6] локальная spf конфликтовала с параметром uint32_t *spf —
     * не компилировалось; переименована в spf_val */
    uint32_t br, f, spf_val;
    if (version == 3) {
        br = (uint32_t)mp3_br_l3_m1[bidx] * 1000;
        f  = mp3_fs_tab[sfi];
        spf_val = 1152;
    } else {
        br = (uint32_t)mp3_br_l3_m2[bidx] * 1000;
        f  = (version == 2) ? mp3_fs_tab2[sfi] : (mp3_fs_tab2[sfi] / 2);
        spf_val = 576;
    }
    uint32_t l = ((version == 3) ? (144u * br) / f : (72u * br) / f) + pad;
    if (fs)   *fs  = f;
    if (spf)  *spf = spf_val;
    if (len)  *len = l;
    return version;                     /* 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5 */
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static uint32_t rd_be16(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | (uint32_t)p[1];
}

/* Xing/Info: "Xing"(4) flags(4) [frames(4)] [bytes(4)] [toc(100)] [quality(4)] */
static int xing_tag_parse(xing_scan_t *x, const uint8_t *p, uint32_t avail)
{
    if (avail < 8) return -1;
    uint32_t flags = rd_be32(p + 4);
    uint32_t off = 8;
    if (flags & 1) {
        if (avail < off + 4) return -1;
        x->frames = rd_be32(p + off); off += 4;
    }
    if (flags & 2) {
        if (avail < off + 4) return -1;
        x->tbytes = rd_be32(p + off); off += 4;
    }
    if (flags & 4) {
        if (avail < off + 100) return -1;
        memcpy(x->toc, p + off, 100);
        x->toc_ok = true;
        off += 100;
    }
    return 0;
}

/* VBRI после "VBRI"(4): version(2) delay(2) quality(2) bytes(4) frames(4)
 * entries(2) scale(2) esize(2) fpe(2) toc(entries*esize). */
static int vbri_tag_parse(xing_scan_t *x, const uint8_t *p, uint32_t avail)
{
    if (avail < 22) return -1;
    x->tbytes = rd_be32(p + 6);
    x->frames = rd_be32(p + 10);
    uint32_t entries = rd_be16(p + 14);
    uint32_t scale   = rd_be16(p + 16);
    uint32_t esize   = rd_be16(p + 18);
    uint32_t fpe     = rd_be16(p + 20);
    if (entries == 0 || entries > 64 || esize == 0 || esize > 4) return -1;
    if (scale == 0) scale = 1;
    if (avail < 22 + entries * esize) return -1;
    x->vbr_cnt  = (uint8_t)entries;
    x->vbr_fpe  = (uint8_t)(fpe ? fpe : 1);
    x->vbr_scale = scale;
    const uint8_t *t = p + 22;
    for (uint32_t i = 0; i < entries; i++) {
        uint32_t v = 0;
        for (uint32_t b = 0; b < esize; b++) v = (v << 8) | t[i * esize + b];
        /* [FIX3] запись VBRI — байтовый офсет entry*scale (спецификация
         * Fraunhofer), а не доля 0..255; старый >>8 давал мусор при любом
         * scale != tbytes/256. Нормализуем в долю файла через tbytes */
        uint64_t off_bytes = (uint64_t)v * scale;
        if (x->tbytes > 0) {
            v = (uint32_t)((off_bytes * 256) / x->tbytes);
            if (v > 256) v = 256;
        } else {
            v = (off_bytes > 256) ? 256 : (uint32_t)off_bytes;
        }
        x->vbr[i] = (uint16_t)v;
    }
    x->toc_ok = true;
    return 0;
}

void mp3_xing_init(xing_scan_t *x, bool enabled)
{
    memset(x, 0, sizeof(*x));
    x->enabled = enabled;
}

static void xing_head_push(xing_scan_t *x, const uint8_t *data, size_t len)
{
    size_t space = sizeof(x->head) - x->head_len;
    size_t cp = (len < space) ? len : space;
    memcpy(x->head + x->head_len, data, cp);
    x->head_len += (uint32_t)cp;
}

void mp3_xing_feed(xing_scan_t *x, const uint8_t *data, size_t len)
{
    if (!x->enabled || x->done) return;
    const uint8_t *p = data;
    size_t n = len;

    /* --- ID3v2: заголовок копим в мини-буфере, тело пропускаем без накопления --- */
    if (x->id3_state == 0) {
        while (x->id3_have < 10 && n > 0) { x->id3_hdr[x->id3_have++] = *p++; n--; }
        if (x->id3_have < 10) return;
        if (x->id3_hdr[0] == 'I' && x->id3_hdr[1] == 'D' && x->id3_hdr[2] == '3') {
            uint32_t sz = ((uint32_t)(x->id3_hdr[6] & 0x7F) << 21)
                        | ((uint32_t)(x->id3_hdr[7] & 0x7F) << 14)
                        | ((uint32_t)(x->id3_hdr[8] & 0x7F) << 7)
                        |  (uint32_t)(x->id3_hdr[9] & 0x7F);
            /* [FIX4] sz — тело после 10-байтного заголовка: эти 10 байт уже
             * съедены в id3_hdr и в skipped не входили; старый код пропускал
             * их второй раз, data_off уходил на 10 байт вперёд */
            x->id3_skipped += 10;
            x->id3_left = sz;
            x->id3_state = 1;
        } else {
            x->id3_state = 2;
        }
    }
    if (x->id3_state == 1) {
        while (x->id3_left > 0 && n > 0) {
            size_t skip = (n < x->id3_left) ? n : x->id3_left;
            p += skip; n -= skip; x->id3_left -= skip; x->id3_skipped += skip;
        }
        if (x->id3_left > 0) return;
        x->id3_state = 3;
    }
    if (x->id3_state == 2 && !x->id3_flushed && x->id3_have > 0) {
        xing_head_push(x, x->id3_hdr, x->id3_have);
        x->id3_flushed = true;
    }

    /* [FIX1] аудио-байты подаём в голову сканера: раньше единственный
     * xing_head_push был для ID3-хедера, в head попадали только 10 байт,
     * и сканер не находил ни первого кадра, ни тега — при любом фиде */
    if (n > 0 && x->head_len < sizeof(x->head)) {
        size_t cp = sizeof(x->head) - x->head_len;
        if (n < cp) cp = n;
        memcpy(x->head + x->head_len, p, cp);
        x->head_len += (uint32_t)cp;
    }

    for (;;) {
        if (!x->tag_pending) {
            /* фаза 1: ищем кадр с тегом */
            int found = 0;
            uint32_t flen = 0, ffs = 0, fspf = 0;
            while (x->scan + 4 <= x->head_len) {
                if (mp3_hdr_parse(x->head + x->scan, &ffs, &fspf, &flen) >= 0) {
                    found = 1;
                    break;
                }
                x->scan++;
            }
            if (!found) {
                if (x->head_len >= sizeof(x->head)) x->done = true;
                return;
            }
            /* офсет тега внутри кадра: 4 hdr + CRC + side info */
            uint32_t toff = 4;
            if ((x->head[x->scan + 1] & 1) == 0) toff += 2;      /* protection=0 => CRC */
            if (((x->head[x->scan + 1] >> 3) & 3) == 3)          /* MPEG1 */
                toff += (((x->head[x->scan + 3] >> 6) & 3) == 3) ? 17 : 32;
            else                                                 /* MPEG2/2.5 */
                toff += (((x->head[x->scan + 3] >> 6) & 3) == 3) ? 9 : 17;

            uint32_t tag_pos = x->scan + toff;
            if (x->head_len < tag_pos + 4) {
                if (x->head_len >= sizeof(x->head)) { x->kind = 0; x->done = true; return; }
                return;
            }
            const uint8_t *tp = x->head + tag_pos;
            uint32_t avail = x->head_len - tag_pos;
            x->fs = ffs;
            x->spf = fspf;
            x->first_len = flen;
            x->data_off = x->id3_skipped + x->scan;
            /* [FIX5] голову сканера пополняют читаемые куски: если тег пришёл
             * половиной (кусочная подача), ждать остатка, а не отбрасывать кадр.
             * Reject — только когда голова полна (8192) и тег реально битый.
             * Один и тот же кадр может разбираться повторно — все присвоения
             * (fs/spf/first_len/data_off) идемпотентны. */
            int k = 1;
            int need_more = 0;
            if (memcmp(tp, "Xing", 4) == 0 || memcmp(tp, "Info", 4) == 0) {
                x->kind = 1;
                x->info_flag = (tp[1] == 'n');   /* "Xing" -> i, "Info" -> n */
                if (avail < 8) {
                    need_more = 1;               /* флаги ещё не дочитаны */
                } else {
                    uint32_t flags = rd_be32(tp + 4);
                    uint32_t need = 8 + ((flags & 1) ? 4u : 0u)
                                      + ((flags & 2) ? 4u : 0u)
                                      + ((flags & 4) ? 104u : 0u);
                    if (avail < need) {
                        need_more = 1;           /* ждём остаток тега */
                    } else {
                        k = xing_tag_parse(x, tp, avail);
                    }
                }
            } else if (x->head_len >= x->scan + 40 &&
                       memcmp(x->head + x->scan + 36, "VBRI", 4) == 0) {
                /* [FIX2] VBRI по спецификации Fraunhofer лежит на фиксированных
                 * 36 байтах от начала заголовка кадра, а не после side info —
                 * на MPEG1-mono старая проба в принципе не находила тег */
                if (x->head_len < x->scan + 62) {
                    need_more = 1;               /* шапка VBRI не дочитана */
                } else {
                    uint32_t entries = rd_be16(x->head + x->scan + 54);
                    uint32_t esize   = rd_be16(x->head + x->scan + 58);
                    if (entries == 0 || entries > 64 || esize == 0 || esize > 4) {
                        x->kind = 0; x->done = true; return;
                    }
                    if (x->head_len < x->scan + 62 + entries * esize) {
                        need_more = 1;           /* таблица VBRI не дочитана */
                    } else {
                        x->kind = 2;
                        k = vbri_tag_parse(x, x->head + x->scan + 40,
                                           x->head_len - (x->scan + 40));
                    }
                }
            } else if (x->head_len < x->scan + 40) {
                need_more = 1;                   /* VBRI-проба (36) ещё не читаема */
            }
            if (need_more) {
                if (x->head_len >= sizeof(x->head)) { x->kind = 0; x->done = true; return; }
                return;
            }
            if (k != 0) { x->kind = 0; x->done = true; return; }
            if (x->kind == 0) { x->done = true; return; }   /* тега в первом кадре нет */
            x->tag_pending = true;
            continue;
        }

        /* фаза 2: подтверждение второй синхронизацией (тот же fs/spf) */
        uint32_t npos = x->scan + x->first_len;
        if (x->head_len < npos + 4) return;
        uint32_t fs2 = 0, spf2 = 0, len2 = 0;
        if (mp3_hdr_parse(x->head + npos, &fs2, &spf2, &len2) >= 0 &&
            fs2 == x->fs && spf2 == x->spf) {
            x->done = true;
            return;
        }
        /* ложная синхронизация: тег не принимаем */
        x->kind = 0;
        x->frames = 0;
        x->tbytes = 0;
        x->toc_ok = false;
        x->done = true;
        return;
    }
}

void mp3_xing_finish(xing_scan_t *x)
{
    if (!x->enabled || x->done) return;
    /* EOS: тег без второй синхронизации принимаем как есть — у коротких файлов
     * второй кадр может не уместиться в голову 8 КБ */
    x->done = true;
}

uint32_t mp3_xing_total_ms(const xing_scan_t *x)
{
    if (x->fs == 0 || x->frames == 0) return 0;
    return (uint32_t)(((uint64_t)x->frames * x->spf * 1000) / x->fs);
}

uint64_t mp3_xing_seek_offset(const xing_scan_t *x, uint32_t ms)
{
    uint64_t total = mp3_xing_total_ms(x);
    if (total == 0 || x->tbytes == 0) return 0;
    if (ms > total) ms = (uint32_t)total;
    uint64_t frac_x256 = ((uint64_t)ms * 256) / total;   /* 0..256 */

    if (x->kind == 2 && x->vbr_cnt > 0) {
        /* VBRI: таблица записей с якорем (0,0) */
        uint32_t n = x->vbr_cnt;
        uint64_t t = (uint64_t)n * frac_x256;            /* 0..n*256 */
        uint32_t i = (uint32_t)(t / 256);
        uint32_t rem = (uint32_t)(t - (uint64_t)i * 256);
        if (i >= n) { i = n - 1; rem = 256; }
        uint32_t a = x->vbr[i];
        uint32_t b = (i + 1 < n) ? x->vbr[i + 1] : 256;
        uint32_t v = a + ((b - a) * rem) / 256;
        return x->data_off + ((uint64_t)x->tbytes * v) / 256;
    }
    if (x->toc_ok) {
        uint64_t th = frac_x256 * 100;                   /* 0..25600 */
        uint32_t idx = (uint32_t)(th / 256);
        uint32_t rem = (uint32_t)(th - idx * 256);
        if (idx >= 99) { idx = 99; rem = 256; }
        uint32_t a = x->toc[idx];
        uint32_t b = (idx < 99) ? x->toc[idx + 1] : 256;
        uint32_t v = a + ((b - a) * rem) / 256;
        return x->data_off + ((uint64_t)x->tbytes * v) / 256;
    }
    /* без таблицы: интерполяция по bytes из тега */
    return x->data_off + ((uint64_t)x->tbytes * frac_x256) / 256;
}

/* ---------------- Снапшот тега для seek-рестарта (вне s_dec) -------------- */

typedef struct {
    bool     valid;
    int      kind;
    bool     info_flag;
    uint32_t fs, spf, frames, tbytes, data_off;
    bool     toc_ok;
    uint8_t  toc[100];
    uint16_t vbr[64];
    uint8_t  vbr_cnt, vbr_fpe;
    uint32_t vbr_scale;
    char     url[512];
} xing_snap_t;

static xing_snap_t s_xing_snap;

static void xing_snap_save(const xing_scan_t *x, const char *url)
{
    memset(&s_xing_snap, 0, sizeof(s_xing_snap));
    if (x->kind == 0 || x->frames == 0) return;   /* осмысленный тег — только он */
    s_xing_snap.valid = true;
    s_xing_snap.kind = x->kind;
    s_xing_snap.info_flag = x->info_flag;
    s_xing_snap.fs = x->fs;
    s_xing_snap.spf = x->spf;
    s_xing_snap.frames = x->frames;
    s_xing_snap.tbytes = x->tbytes;
    s_xing_snap.data_off = x->data_off;
    s_xing_snap.toc_ok = x->toc_ok;
    memcpy(s_xing_snap.toc, x->toc, 100);
    memcpy(s_xing_snap.vbr, x->vbr, sizeof(x->vbr));
    s_xing_snap.vbr_cnt = x->vbr_cnt;
    s_xing_snap.vbr_fpe = x->vbr_fpe;
    s_xing_snap.vbr_scale = x->vbr_scale;
    snprintf(s_xing_snap.url, sizeof(s_xing_snap.url), "%s", url);
}

static bool xing_snap_restore(xing_scan_t *x, const char *url)
{
    bool ok = s_xing_snap.valid && url != NULL && strcmp(s_xing_snap.url, url) == 0;
    if (ok) {
        x->enabled = true;
        x->restored = true;
        x->done = true;
        x->kind = s_xing_snap.kind;
        x->info_flag = s_xing_snap.info_flag;
        x->fs = s_xing_snap.fs;
        x->spf = s_xing_snap.spf;
        x->frames = s_xing_snap.frames;
        x->tbytes = s_xing_snap.tbytes;
        x->data_off = s_xing_snap.data_off;
        x->toc_ok = s_xing_snap.toc_ok;
        memcpy(x->toc, s_xing_snap.toc, 100);
        memcpy(x->vbr, s_xing_snap.vbr, sizeof(x->vbr));
        x->vbr_cnt = s_xing_snap.vbr_cnt;
        x->vbr_fpe = s_xing_snap.vbr_fpe;
        x->vbr_scale = s_xing_snap.vbr_scale;
    }
    memset(&s_xing_snap, 0, sizeof(s_xing_snap));   /* снапшот одноразовый */
    return ok;
}

/* ====================== [P2-23] Ресемплинг fallback-тракта =================
 * Канал ES8311 всегда играет 48000 Гц; входные частоты, отличные от 48к,
 * ресемплируются линейной интерполяцией ПЕРЕД конверсией в 32-битные слоты.
 * Без ресемпла декодер выдаёт 44100 сэмплов/с, DMA съедает 48000 —
 * гарантированный underrun (тремоло) и сдвиг высоты ~9%. */

static uint32_t s_rs_in_fs  = 44100;      /* исходная частота источника */
static bool     s_rs_active = false;     /* ресемпл включён */
static float    s_rs_frac   = 0.0f;      /* дробная позиция во входном кадре */
static int16_t  s_rs_prev[2] = {0, 0};   /* последний пройденный кадр */

static uint8_t *s_rs_buf = NULL;          /* выход ресемпла (int16 interleaved) */
static uint32_t s_rs_buf_size = 0;

/* Сброс состояния ресемплира на новом источнике (из decoder_start) */
static void rs_reset(void)
{
    s_rs_in_fs  = 44100;
    s_rs_active = false;
    s_rs_frac   = 0.0f;
    s_rs_prev[0] = s_rs_prev[1] = 0;
}

/* Линейная интерполяция in_fs -> 48000. in: int16 interleaved (n_in кадров),
 * out: int16 interleaved ёмкостью out_frames кадров. ch: 1 или 2.
 * Возврат: число записанных кадров на 48000. */
static int rs_resample(const int16_t *in, int n_in, int16_t *out,
                       int out_frames, int ch)
{
    const float step = (float)s_rs_in_fs / 48000.0f;
    int w = 0, r = 0;
    while (w < out_frames) {
        while (s_rs_frac >= 1.0f) {
            s_rs_frac -= 1.0f;
            if (r >= n_in) return w;
            s_rs_prev[0] = in[(size_t)r * ch];
            if (ch > 1) s_rs_prev[1] = in[(size_t)r * ch + 1];
            r++;
        }
        if (r >= n_in) return w;
        float a = s_rs_frac;
        for (int c = 0; c < ch; c++) {
            float nxt = in[(size_t)r * ch + c];
            float v = (1.0f - a) * (float)s_rs_prev[c] + a * nxt;
            out[(size_t)w * ch + c] = (int16_t)v;
        }
        w++;
        s_rs_frac += step;
    }
    return w;
}

/* ---------------------- Переключение частоты ------------------------------ */

static uint32_t s_pending_fs;

static void apply_rate_cb(void *arg)
{
    (void)arg;
    i2s_out_apply_fs(s_pending_fs);
}

static void apply_rate_with_dac(uint32_t fs)
{
    if (fs == s_dec.current_fs) {
        return;
    }
    s_pending_fs = fs;
    /* [P3-ROUTE] Hi-Fi DAC отсутствует — частоту ведём через fallback
     * (ES8311), без SRC lock и mute ES9039. Канал ES8311 всегда 48000:
     * прочие частоты ресемплируем (P2-23) — без срыва тактов, тремоло
     * и сдвига высоты. */
    if (!i2s_out_hifi_present_state()) {
        if (s_dec.current_fs != 48000) {
            (void)i2s_out_apply_fs(48000);
            ESP_LOGW(TAG, "Fallback: тракт 48000, вход %lu Гц%s",
                     (unsigned long)fs,
                     (fs != 48000) ? " — ресемплинг в 48000" : "");
        }
        s_rs_in_fs = fs;
        s_rs_active = (fs != 48000);
        s_rs_frac = 0.0f;
        s_rs_prev[0] = s_rs_prev[1] = 0;
        /* current_fs оставляем ИСХОДНЫМ: прогресс и seek считаются в
         * единицах источника, канал при этом играет 48000. */
        return;
    }
    esp_err_t err = es9039_switch_frequency(apply_rate_cb, NULL, 500, fs);
    if (err == ESP_OK) {
        s_dec.current_fs = fs;
        ESP_LOGI(TAG, "Частота воспроизведения: %lu Гц", (unsigned long)fs);
    } else {
        ESP_LOGW(TAG, "SRC lock не получен для %lu Гц — продолжаем на прежней частоте",
                 (unsigned long)fs);
    }
}

/* ------------------- Конверсия PCM к 32-битным слотам --------------------- */

/* [P3-EOS] Флаг «источник закончился» — взводится колбэком http_source
 * (EOF или ошибка). Раньше он не передавался вовсе, и декодер физически
 * не мог узнать о конце файла — отсюда «вечное» воспроизведение. */
static volatile bool s_src_ended = false;

static void src_evt_cb(http_source_evt_t evt, void *user)
{
    (void)user;
    if (evt == HTTP_SRC_EOF || evt == HTTP_SRC_ERROR) {
        s_src_ended = true;
    }
}

/* buf: PCM на выходе декодера (16/24/32 бит), out: массив int32 (L,R) */
static size_t convert_to_32bit(const uint8_t *src, size_t src_len, uint8_t bits,
                               uint8_t channel, uint8_t *dst, size_t dst_cap)
{
    size_t out_used = 0;
    int32_t *d = (int32_t *)dst;

    if (bits == 16) {
        size_t n_samples = src_len / 2;                 /* int16 сэмплы */
        for (size_t i = 0; i < n_samples; i++) {
            if (out_used + sizeof(int32_t) > dst_cap) break;
            int16_t s = (int16_t)(src[2*i] | (src[2*i+1] << 8));
            if (channel == 1) {
                d[out_used/4] = (int32_t)s << 16;       /* mono: левый слот */
                d[out_used/4 + 1] = (int32_t)s << 16;   /* дублируем в правый */
                out_used += 2 * sizeof(int32_t);
            } else {
                d[out_used/4] = (int32_t)s << 16;
                out_used += sizeof(int32_t);
            }
        }
    } else if (bits == 24) {
        size_t n_samples = src_len / 3;                 /* packed 3 байта */
        for (size_t i = 0; i < n_samples; i++) {
            if (out_used + sizeof(int32_t) > dst_cap) break;
            int32_t v = (int32_t)(src[3*i] | (src[3*i+1] << 8) | (src[3*i+2] << 16));
            /* sign-extend до 32 бит, затем выравнивание в старшие разряды слота */
            if (v & 0x800000) v -= 0x1000000;
            v <<= 8;
            if (channel == 1) {
                d[out_used/4] = v;
                d[out_used/4 + 1] = v;
                out_used += 2 * sizeof(int32_t);
            } else {
                d[out_used/4] = v;
                out_used += sizeof(int32_t);
            }
        }
    } else { /* bits == 32 */
        size_t n_samples = src_len / 4;                 /* int32 сэмплы */
        for (size_t i = 0; i < n_samples; i++) {
            if (out_used + sizeof(int32_t) > dst_cap) break;
            int32_t v = (int32_t)((uint32_t)src[4*i] | ((uint32_t)src[4*i+1] << 8) |
                                  ((uint32_t)src[4*i+2] << 16) | ((uint32_t)src[4*i+3] << 24));
            if (channel == 1) {
                d[out_used/4] = v;
                d[out_used/4 + 1] = v;
                out_used += 2 * sizeof(int32_t);
            } else {
                d[out_used/4] = v;
                out_used += sizeof(int32_t);
            }
        }
    }
    return out_used;
}

/* [P2-23] Точка входа конверсии: при активном ресемпле PCM (16 бит)
 * сначала приводится к 48000 Гц, затем к 32-битным слотам. Прочие
 * битности (24/32) идут напрямую — ресемпл для них не требуется. */
static size_t decoder_convert(const uint8_t *src, size_t src_len, uint8_t bits,
                              uint8_t channel, uint8_t *dst, size_t dst_cap)
{
    if (!s_rs_active || bits != 16) {
        return convert_to_32bit(src, src_len, bits, channel, dst, dst_cap);
    }
    size_t need = (size_t)(((uint64_t)src_len * 48000) / s_rs_in_fs) + 64;
    if (need > s_rs_buf_size) {
        uint8_t *b = heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b == NULL) b = malloc(need);
        if (b == NULL) return convert_to_32bit(src, src_len, bits, channel, dst, dst_cap);
        free(s_rs_buf);
        s_rs_buf = b;
        s_rs_buf_size = (uint32_t)need;
    }
    int ch = channel ? channel : 2;
    int n_in = (int)(src_len / (2 * ch));
    int cap  = (int)(s_rs_buf_size / (2 * ch));
    int w = rs_resample((const int16_t *)src, n_in, (int16_t *)s_rs_buf, cap, ch);
    if (w <= 0) return 0;
    return convert_to_32bit(s_rs_buf, (size_t)w * 2 * ch, 16, channel, dst, dst_cap);
}

/* [P3-EOS] Прогон входного пакета через декодер. Ключевой фикс: декодер НЕ
 * сдвигает raw.buffer сам — байты, съеденные за вызов, возвращает в
 * raw.consumed, и продвигать вход обязан вызывающий. Старый код скармливал
 * один и тот же пакет бесконечно (отсюда «вечный трек» и тремоло из
 * повторяющегося фрейма). Функция сама продвигает raw по raw.consumed,
 * пишет фреймы в I²S и обновляет info/прогресс/статистику.
 * Возврат: true — пакет отработан (или не осталось прогресса: сохранить
 * хвост), false — ошибка декодирования или стоп. */
static bool decode_run(esp_audio_simple_dec_raw_t *raw, bool *info_known)
{
    const bool empty_flush = (raw->len == 0);   /* финальный флаш (eos, len=0) */

    for (;;) {
        if (s_dec.stop_requested) return false;
        if (raw->len == 0 && !raw->eos) return true;    /* вход исчерпан — норма */

        esp_audio_simple_dec_out_t frame = {
            .buffer = s_dec.pcm_buf,
            .len    = s_dec.pcm_buf_size,
        };
        esp_audio_err_t r = esp_audio_simple_dec_process(s_dec.dec, raw, &frame);

        if (r == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            uint32_t need = frame.needed_size ? frame.needed_size
                                              : (s_dec.pcm_buf_size * 2);
            uint8_t *b_out = heap_caps_realloc(s_dec.out_buf, need,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (b_out == NULL) b_out = realloc(s_dec.out_buf, need);
            uint8_t *b_pcm = heap_caps_realloc(s_dec.pcm_buf, need,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (b_pcm == NULL) b_pcm = realloc(s_dec.pcm_buf, need);
            if (b_out == NULL || b_pcm == NULL) {
                ESP_LOGE(TAG, "Не удалось расширить выходные буферы до %lu байт",
                         (unsigned long)need);
                return false;
            }
            s_dec.out_buf = b_out;      s_dec.out_buf_size = need;
            s_dec.pcm_buf = b_pcm;      s_dec.pcm_buf_size = need;
            continue;
        }
        if (r != ESP_AUDIO_ERR_OK) {
            ESP_LOGW(TAG, "Декодирование вернуло 0x%x", r);
            return false;
        }

        if (empty_flush) {
            /* флаш сделан: выписали (если было что) — и хватит */
            if (frame.decoded_size > 0) {
                size_t out_len = decoder_convert(s_dec.pcm_buf, frame.decoded_size,
                                                 s_dec.current_bits ? s_dec.current_bits : 16,
                                                 s_dec.current_channel ? s_dec.current_channel : 2,
                                                 s_dec.out_buf, s_dec.out_buf_size);
                if (out_len > 0) i2s_out_write(s_dec.out_buf, out_len);
            }
            return true;
        }

        /* продвигаем вход сами: декодер не сдвигает raw */
        uint32_t ate = raw->consumed;
        if (ate > 0) {
            if (ate > raw->len) ate = raw->len;   /* защита от завышения consumed */
            raw->buffer += ate;
            raw->len    -= ate;
            s_dec.consumed += ate;
        }

        if (frame.decoded_size == 0) {
            if (ate == 0) {
                return true;
            }
            continue;                         /* данные съедены, фрейм ещё собирается */
        }

        if (!(*info_known)) {
            esp_audio_simple_dec_info_t info = { 0 };
            if (esp_audio_simple_dec_get_info(s_dec.dec, &info) == ESP_AUDIO_ERR_OK
                && info.sample_rate > 0) {
                ESP_LOGI(TAG, "Аудио: %lu Гц, %d бит, %d кан., %lu кбит/с",
                         (unsigned long)info.sample_rate,
                         info.bits_per_sample, info.channel,
                         (unsigned long)(info.bitrate / 1000));
                apply_rate_with_dac(info.sample_rate);
                s_dec.current_bits = info.bits_per_sample;
                s_dec.current_channel = info.channel;
                s_dec.info_bitrate = info.bitrate;
                *info_known = true;
            }
        }

        /* точный прогресс: сэмплы до конверсии (байт PCM / (кан * ширина)) */
        uint32_t ch = s_dec.current_channel ? s_dec.current_channel : 2;
        uint32_t by = (s_dec.current_bits ? s_dec.current_bits : 16) / 8;
        if (by > 0) s_dec.samples += frame.decoded_size / (ch * by);

        /* [P3-PCM] конверсия из ОТДЕЛЬНОГО буфера декодера (без алиасинга) */
        size_t out_len = decoder_convert(s_dec.pcm_buf, frame.decoded_size,
                                         s_dec.current_bits ? s_dec.current_bits : 16,
                                         ch, s_dec.out_buf, s_dec.out_buf_size);
        if (out_len > 0) {
            i2s_out_write(s_dec.out_buf, out_len);
        }
    }
}

/* ---------------- Мягкая пауза файлов: fade громкостью ЦАПа (P4b/P4-20) ---
 * Затухание и разгон делает задача декодера на переходе паузы — httpd/UI не
 * блокируются. Пол -120 дБ, 20 шагов по 10 мс (около 200 мс). В нижней точке
 * DAC мьютится (гасит клик на стыке и DC-протечку), регистр громкости сразу
 * возвращается к пользовательскому — тишину держит mute. Ручной mute
 * пользователя fade не сносит (audio_user_muted()). */
#define DSD_FADE_STEPS    20
#define DSD_FADE_STEP_MS  10
#define DSD_FADE_FLOOR_DB (-120.0f)

static float s_fade_level_db = 0.0f;  /* текущее затухание регистра, дБ (0 = нет) */
static bool  s_fade_muted    = false; /* mute наложен fade-механикой, не пользователем */

/* Страховка: снять наш mute и восстановить громкость пользователя. */
static void dsd_fade_restore(void)
{
    if (s_fade_muted) {
        if (!audio_user_muted()) {
            (void)es9039_mute(false);
        }
        s_fade_muted = false;
    }
    if (s_fade_level_db != 0.0f) {
        (void)es9039_set_volume_db(audio_user_volume_db());
        s_fade_level_db = 0.0f;
    }
}

/* Затухание: true — дошли до mute; false — отменено (стоп/снятая пауза). */
static bool dsd_fade_down(void)
{
    float user_db = audio_user_volume_db();
    float from = (s_fade_level_db != 0.0f) ? s_fade_level_db : user_db;
    if (from > user_db) from = user_db;   /* повторная пауза посреди разгона */
    for (int step = 1; step <= DSD_FADE_STEPS; step++) {
        if (s_dec.stop_requested || !s_dec.paused) {
            dsd_fade_restore();           /* отмена: громкость не «застревает» */
            return false;
        }
        float db = from + (DSD_FADE_FLOOR_DB - from) * step / DSD_FADE_STEPS;
        (void)es9039_set_volume_db(db);
        s_fade_level_db = db;
        vTaskDelay(pdMS_TO_TICKS(DSD_FADE_STEP_MS));
    }
    (void)es9039_mute(true);              /* нижняя точка: гасим клик и DC */
    s_fade_muted = true;
    (void)es9039_set_volume_db(user_db);  /* регистр сразу к пользовательскому */
    s_fade_level_db = 0.0f;
    return true;
}

/* Разгон: пол -> (наш) unmute -> наполнение DMA -> громкость пользователя. */
static void dsd_fade_up(void)
{
    float user_db = audio_user_volume_db();
    if (s_fade_muted) {
        (void)es9039_set_volume_db(DSD_FADE_FLOOR_DB);
        s_fade_level_db = DSD_FADE_FLOOR_DB;
        if (!audio_user_muted()) {
            (void)es9039_mute(false);
        }
        s_fade_muted = false;
    }
    vTaskDelay(pdMS_TO_TICKS(80));        /* наполнение DMA до подачи звука */
    float from = (s_fade_level_db != 0.0f) ? s_fade_level_db : DSD_FADE_FLOOR_DB;
    if (from > user_db) from = user_db;
    for (int step = 1; step <= DSD_FADE_STEPS; step++) {
        if (s_dec.stop_requested) {
            dsd_fade_restore();
            return;
        }
        float db = from + (user_db - from) * step / DSD_FADE_STEPS;
        (void)es9039_set_volume_db(db);
        s_fade_level_db = db;
        vTaskDelay(pdMS_TO_TICKS(DSD_FADE_STEP_MS));
    }
    (void)es9039_set_volume_db(user_db);
    s_fade_level_db = 0.0f;
}

/* P4d/D20: затухание до пола БЕЗ отмены по stop_requested — конец трека
 * и есть случай «затухать». Mute не накладывает: громкость вернёт
 * dsd_fade_restore() после смены входа на PCM. */
static void dsd_fade_to_floor(void)
{
    float from = (s_fade_level_db != 0.0f) ? s_fade_level_db : audio_user_volume_db();
    for (int step = 1; step <= DSD_FADE_STEPS; step++) {
        float db = from + (DSD_FADE_FLOOR_DB - from) * step / DSD_FADE_STEPS;
        (void)es9039_set_volume_db(db);
        s_fade_level_db = db;
        vTaskDelay(pdMS_TO_TICKS(DSD_FADE_STEP_MS));
    }
    /* s_fade_level_db остаётся на полу — restore вернёт громкость. */
}

/* ------------------- ADC passthrough (adc://) -----------------------------
 * Живой вход: phono_adc.c пишет в ringbuf готовые 32-битные стерео-фреймы
 * (24 бита в старших разрядах, 192 кГц), decoder льёт их без изменений в
 * i2s_out_write. Декодирование/метаданные/перемотка не применяются.
 * Остановка: только decoder_stop() (s_dec.stop_requested) либо авария
 * phono_adc — тогда «конец источника» даст авто-восстановление из main.c. */
static void adc_playback_loop(void)
{
    apply_rate_with_dac(192000);   /* BCLK/LRCK 192к на DAC (mute->unmute внутри) */

    bool adc_paused = false;
    while (!s_dec.stop_requested) {
        /* Пауза фоно: мгновенная, без fade (живой вход). При паузе буфер
         * дренируем с возвратом item — задача phono_adc не блокируется. */
        if (s_dec.paused != adc_paused) {
            i2s_out_set_paused(s_dec.paused);
            adc_paused = s_dec.paused;
        }
        size_t chunk = 0;
        uint8_t *data = (uint8_t *)xRingbufferReceiveUpTo(s_dec.ring, &chunk,
                                                          pdMS_TO_TICKS(500),
                                                          DEC_READ_CHUNK);
        if (data == NULL) {
            if (!phono_adc_running()) {
                ESP_LOGW(TAG, "ADC-источник остановился");
                break;
            }
            continue;
        }
        if (s_dec.paused) {
            vRingbufferReturnItem(s_dec.ring, (void *)data);
            continue;
        }
        if (chunk > 0) {
            i2s_out_write(data, chunk);
            s_dec.samples += chunk / (2 * sizeof(int32_t));
        }
        vRingbufferReturnItem(s_dec.ring, (void *)data);
    }
}

/* ------------------------- Задача декодера -------------------------------- */

/* ------------------------- DSD-файлы (DoP) -------------------------------- */

/* .dsf/.dff — свой пайплайн: файл читается напрямую (без ringbuf/http),
 * упаковка в DoP идёт в dsd_read_dop(); DAC переводится на DoP-вход. */
static void dsd_playback_loop(void)
{
    const char *path = s_dec.url + strlen("file://");
    dsd_info_t info;
    dsd_handle_t dsd = NULL;
    if (dsd_open(path, &info, &dsd) != ESP_OK) {
        ESP_LOGE(TAG, "DSD-файл не открыт: %s", path);
        return;
    }
    s_dec.dsd = dsd;

    /* ID3-теги DSF лежат в конце файла (metadata pointer из заголовка) */
    {
        uint8_t id3buf[8192];
        size_t got = dsd_read_id3(dsd, id3buf, sizeof(id3buf));
        if (got > 0) {
            meta_reset();
            meta_parse_id3_buffer(id3buf, got);
        }
    }

    /* [P2-5] мультиканал (3..6 каналов) — честный DSD->PCM с даунмиксом:
     * DoP/native несут 1 бит на канал, арифметический даунмикс в них не влезает. */
    const bool pcm_mc = (info.channels > 2);

    bool native = (dsd_play_mode_get() == DSD_MODE_NATIVE);

    if (native && !pcm_mc) {
        esp_err_t nerr = dsd_native_start(info.dsd_rate);
        if (nerr != ESP_OK) {
            ESP_LOGW(TAG, "Native DSD недоступен (%s) — откат на DoP",
                     esp_err_to_name(nerr));
            dsd_play_mode_set(DSD_MODE_DOP);
            native = false;
        }
    }

    if (native) {
        ESP_LOGI(TAG, "DSD: %s, %lu Гц (%d кан.) -> Native DSD (DSD%lu)",
                 info.fmt_name, (unsigned long)info.dsd_rate, info.channels,
                 (unsigned long)(info.dsd_rate / 2822400));
        bool nat_paused = false;
        while (!s_dec.stop_requested) {
        if (s_seek_pending && dsd != NULL) {   /* [P2-2 R8] seek между блоками */
            s_seek_pending = false;
            dsd_seek_ms(dsd, s_seek_ms);
        }
            if (s_dec.paused != nat_paused) {
                dsd_native_pause(s_dec.paused);
                nat_paused = s_dec.paused;
            }
            if (s_dec.paused) {
                vTaskDelay(pdMS_TO_TICKS(20));   /* файл не читаем — позиция не растёт */
                continue;
            }
            bool eof = false;
            size_t n = dsd_read_raw(dsd, s_dec.out_buf, s_dec.out_buf_size, &eof);
            if (n == 0) break;
            if (dsd_native_write((const uint8_t *)s_dec.out_buf, n) != ESP_OK) break;
            s_dec.samples += n / 2;   /* позиция для UI: n = байтов интерлива L,R (по байту на канал); P4c/P1-3: счётчик подтверждён */
            if (eof) break;
        }
        if (nat_paused && !s_dec.stop_requested) dsd_native_pause(false);   /* P4c/P1-2: стоп из паузы — поток не возобновляем */
        dsd_close(dsd);
        s_dec.dsd = NULL;
        dsd_native_stop();
        ESP_LOGI(TAG, "Native DSD завершён, DAC вернулся в PCM");
        return;
    }

    /* [P2-5] мультиканал: конверсия DSD->PCM (порт tools/dsd2pcm, 96-tap FIR)
     * + даунмикс N.1->2.0 в dsd_read_pcm(). Вход ЦАПа — PCM, частота —
     * info.pcm_fs (352.8 кГц при DSD64..256 после децимации). VU-уровни
     * отдаёт сам dsd_read_pcm (до нормировки даунмикса) — штатный метр i2s
     * на это время глушится. */
    if (pcm_mc) {
        dsd_fade_to_floor();
        es9039_set_input(ES9039_INPUT_PCM);
        apply_rate_with_dac(info.pcm_fs);
        es9039_mute(false);
        i2s_out_meter_enable(false);
        ESP_LOGI(TAG, "DSD: %s, %lu Гц (%d кан.) -> PCM %lu Гц (downmix)",
                 info.fmt_name, (unsigned long)info.dsd_rate, info.channels,
                 (unsigned long)info.pcm_fs);

        bool pcm_paused = false;
        bool first_block = true;   /* P4d/D20: разгон после первого записанного блока */
        if (s_seek_pending && dsd != NULL) {   /* [P2-2 R8] seek между блоками */
            s_seek_pending = false;
            dsd_seek_ms(dsd, s_seek_ms);
        }
        while (!s_dec.stop_requested) {
            if (s_dec.paused != pcm_paused) {
                if (s_dec.paused) {
                    dsd_fade_down();            /* затухание громкостью ЦАПа */
                    i2s_out_set_paused(true);
                    pcm_paused = true;
                } else {
                    i2s_out_set_paused(false);  /* пуск подачи */
                    dsd_fade_up();              /* наполнение DMA + разгон */
                    pcm_paused = false;
                }
            }
            if (s_dec.paused) {
                vTaskDelay(pdMS_TO_TICKS(20));  /* файл не читаем — позиция не растёт */
                continue;
            }
            bool eof = false;
            size_t n = dsd_read_pcm(dsd, (int32_t *)s_dec.out_buf,
                                    s_dec.out_buf_size / 4, &eof);
            if (n == 0) break;
            i2s_out_write(s_dec.out_buf, n * sizeof(int32_t));
            if (first_block) { first_block = false; dsd_fade_up(); }  /* P4d/D20 */
            if (eof) break;
        }
        /* P4d/D20: конец трека/стоп — затухание, а не клик. */
        if (!s_fade_muted) dsd_fade_to_floor();
        dsd_fade_restore();   /* страховка: вышли в паузе — вернуть DAC в строй */
        dsd_close(dsd);
        s_dec.dsd = NULL;
        i2s_out_meter_enable(true);   /* вернуть штатный метр i2s */
        /* вернём DAC на PCM-вход — иначе следующий PCM-файл не воспроизведётся. */
        es9039_set_input(ES9039_INPUT_PCM);
        dsd_fade_restore();
        ESP_LOGI(TAG, "DSD-воспроизведение завершено, DAC вернулся в PCM");
        return;
    }

    /* вход DAC -> DoP: mute, смена Reg 1/57, ожидание lock, unmute.
     * Lock при DoP может не подняться так же, как при PCM (детекция иная),
     * поэтому после переключения частоты принудительно снимаем mute —
     * иначе поток замучен навсегда. */
    /* P4d/D20: смена Reg 1/57 на приглушённом DAC — затухание до пола. */
    dsd_fade_to_floor();
    es9039_set_input(ES9039_INPUT_DOP);
    apply_rate_with_dac(info.dop_fs);
    es9039_mute(false);
    ESP_LOGI(TAG, "DSD: %s, %lu Гц (%d кан.) -> DoP %lu Гц",
             info.fmt_name, (unsigned long)info.dsd_rate, info.channels,
             (unsigned long)info.dop_fs);

    bool dop_paused = false;
    bool first_block = true;   /* P4d/D20: разгон после первого записанного блока */
    if (s_seek_pending && dsd != NULL) {   /* [P2-2 R8] seek между блоками */
        s_seek_pending = false;
        dsd_seek_ms(dsd, s_seek_ms);
    }
    while (!s_dec.stop_requested) {
        if (s_dec.paused != dop_paused) {
            if (s_dec.paused) {
                dsd_fade_down();            /* затухание громкостью ЦАПа */
                i2s_out_set_paused(true);
                dop_paused = true;
            } else {
                i2s_out_set_paused(false);  /* пуск подачи */
                dsd_fade_up();              /* наполнение DMA + разгон */
                dop_paused = false;
            }
        }
        if (s_dec.paused) {
            vTaskDelay(pdMS_TO_TICKS(20));  /* файл не читаем — позиция не растёт */
            continue;
        }
        bool eof = false;
        size_t n = dsd_read_dop(dsd, (int32_t *)s_dec.out_buf,
                                s_dec.out_buf_size / 4, &eof);
        if (n == 0) break;
        i2s_out_write(s_dec.out_buf, n * sizeof(int32_t));
        if (first_block) { first_block = false; dsd_fade_up(); }  /* P4d/D20 */
        if (eof) break;
    }
    /* P4d/D20: конец трека/стоп — затухание, а не клик. Из паузы не
     * выходим: пол и mute уже наложены fade-механикой. */
    if (!s_fade_muted) dsd_fade_to_floor();
    dsd_fade_restore();   /* страховка: вышли в паузе — вернуть DAC в строй */
    dsd_close(dsd);
    s_dec.dsd = NULL;

    /* вернём DAC на PCM-вход — иначе следующий PCM-файл не воспроизведётся.
     * P4d/D20: смена входа идёт на приглушённом DAC — restore ПОСЛЕ
     * возврата на PCM, иначе unmute щёлкнул бы на DoP-хвосте. */
    es9039_set_input(ES9039_INPUT_PCM);
    dsd_fade_restore();
    ESP_LOGI(TAG, "DSD-воспроизведение завершено, DAC вернулся в PCM");
}

static void decoder_task(void *arg)
{
    (void)arg;

    /* ADC-вход (adc://): passthrough без esp_audio_codec и метаданных */
    if (strncmp(s_dec.url, "adc://", 6) == 0) {
        adc_playback_loop();
        goto cleanup;
    }

    /* DSD-файлы (.dsf/.dff): свой пайплайн, без esp_audio_codec и без ringbuf */
    if (strncmp(s_dec.url, "file://", 7) == 0 && dsd_is_dsd_path(s_dec.url)) {
        if (s_dec.out_buf == NULL) {
            s_dec.out_buf_size = DEC_OUT_BUF_MIN;
            s_dec.out_buf = heap_caps_malloc(s_dec.out_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_dec.out_buf == NULL) {
                s_dec.out_buf = malloc(s_dec.out_buf_size);
            }
        }
        if (s_dec.out_buf != NULL) {
            dsd_playback_loop();
        } else {
            ESP_LOGE(TAG, "Нет памяти под буфер DoP");
        }
        goto cleanup;
    }

    esp_err_t err = register_decoders_once();
    if (err != ESP_OK) {
        goto cleanup;
    }

    /* Метаданные: для файлов с SD — прямое чтение заголовка; для HTTP —
     * потоковое накопление в цикле ниже (meta_feed перед подачей чанка). */
    meta_reset();
    if (strncmp(s_dec.url, "file://", 7) == 0) {
        meta_probe_file(s_dec.url + 7);
    }

    esp_audio_simple_dec_cfg_t cfg = {
        .dec_type = detect_type(s_dec.url, s_dec.type_override),
        .dec_cfg  = NULL,
        .cfg_size = 0,
        .use_frame_dec = false,     /* ввод произвольной длины: парсер собирает фреймы */
    };
    esp_audio_err_t derr = esp_audio_simple_dec_open(&cfg, &s_dec.dec);
    if (derr != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "esp_audio_simple_dec_open: 0x%x", derr);
        goto cleanup;
    }
    ESP_LOGI(TAG, "Декодер открыт, тип = %s", esp_audio_simple_dec_get_name(cfg.dec_type));

    bool info_known = false;
    bool is_stream = http_source_is_stream();   /* радио: mute из decoder_pause */
    bool pcm_paused = false;
    bool flushed = false;                       /* [P3-EOS] EOS уже подан декодеру */
    /* [P2-19] Xing/Info-сканер: только файлы, только MP3.
     * decoder_start уже восстановил снапшот после seek-рестарта — не затираем. */
    if (!is_stream && cfg.dec_type == ESP_AUDIO_SIMPLE_DEC_TYPE_MP3) {
        if (!s_dec.xing.enabled) {
            mp3_xing_init(&s_dec.xing, true);
        }
    }

    while (!s_dec.stop_requested) {
        /* Переход паузы: файлы — fade (как в DoP); радио не трогаем —
         * mute/паузу DMA делает decoder_pause/resume. */
        if (!is_stream && s_dec.paused != pcm_paused) {
            if (s_dec.paused) {
                dsd_fade_down();
                i2s_out_set_paused(true);
                pcm_paused = true;
            } else {
                i2s_out_set_paused(false);
                dsd_fade_up();
                pcm_paused = false;
            }
        }
        if (!is_stream && s_dec.paused) {
            vTaskDelay(pdMS_TO_TICKS(20));  /* ringbuf не читаем — источник затормозит */
            continue;
        }
        if (s_dec.out_buf == NULL) {
            s_dec.out_buf_size = DEC_OUT_BUF_MIN;
            s_dec.out_buf = heap_caps_malloc(s_dec.out_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_dec.out_buf == NULL) {
                s_dec.out_buf_size = DEC_OUT_BUF_MIN;
                s_dec.out_buf = malloc(s_dec.out_buf_size);
            }
            /* [P3-PCM] отдельный буфер под выход декодера: конверсия читает
             * из pcm_buf и пишет в out_buf — алиасинг src==dst запрещён */
            s_dec.pcm_buf_size = DEC_OUT_BUF_MIN;
            s_dec.pcm_buf = heap_caps_malloc(s_dec.pcm_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_dec.pcm_buf == NULL) {
                s_dec.pcm_buf_size = DEC_OUT_BUF_MIN;
                s_dec.pcm_buf = malloc(s_dec.pcm_buf_size);
            }
            /* [P3-EOS] накопитель входа: хвост, недоеденный декодером (carry),
             * плюс свежий чанк из ringbuf — без него хвосты фреймов терялись */
            s_dec.acc_buf = heap_caps_malloc(DEC_ACC_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_dec.acc_buf == NULL) s_dec.acc_buf = malloc(DEC_ACC_SIZE);
            if (s_dec.out_buf == NULL || s_dec.pcm_buf == NULL || s_dec.acc_buf == NULL) {
                ESP_LOGE(TAG, "Нет памяти под буферы PCM/входа");
                break;
            }
        }

        /* читаем чанк из ringbuf */
        size_t chunk = 0;
        uint8_t *data = (uint8_t *)xRingbufferReceiveUpTo(s_dec.ring, &chunk,
                                                          pdMS_TO_TICKS(500), DEC_READ_CHUNK);
        if (data == NULL) {
            /* кольцо пусто. [P3-EOS] Файл: если источник закончился —
             * дочитываем хвост с EOS и завершаемся. Радио: ждём дальше. */
            if (!is_stream && (s_src_ended || !http_source_running())) {
                if (!flushed) {
                    flushed = true;
                    esp_audio_simple_dec_raw_t raw = {
                        .buffer = s_dec.acc_buf,
                        .len = (uint32_t)s_dec.carry_len,
                        .eos = true,
                    };
                    /* [P2-19] EOS: незавершённый тег принимаем как есть */
                    mp3_xing_finish(&s_dec.xing);   /* [FIX7] закрываем скан: короткий файл без второго sync */
                    (void)decode_run(&raw, &info_known);
                    s_dec.carry_len = 0;
                    ESP_LOGI(TAG, "Входной поток завершён");
                }
                break;
            }
            continue;   /* ждём новые данные от http_source */
        }

        /* HTTP: теги MP3/FLAC извлекаем из потока до передачи декодеру;
         * радио-потоки без тегов meta_feed завершит сам (MPEG-sync/лимит) */
        if (strncmp(s_dec.url, "file://", 7) != 0 && !meta_done()) {
            meta_feed(data, chunk);
        }

        /* [P3-EOS] сборка пакета: carry (хвост с прошлой итерации) + чанк */
        size_t feed_len = s_dec.carry_len;
        size_t space = DEC_ACC_SIZE - feed_len;
        size_t take = (chunk < space) ? chunk : space;
        if (take < chunk) {
            ESP_LOGW(TAG, "Переполнение входного буфера, потеряно %u байт",
                     (unsigned)(chunk - take));
        }
        memcpy(s_dec.acc_buf + feed_len, data, take);
        feed_len += take;
        /* [P2-19] сканеру — только свежие байты (carry уже съеден) */
        mp3_xing_feed(&s_dec.xing, data, take);
        vRingbufferReturnItem(s_dec.ring, (void *)data);

        esp_audio_simple_dec_raw_t raw = {
            .buffer = s_dec.acc_buf,
            .len = (uint32_t)feed_len,
            .eos = false,
        };
        if (!decode_run(&raw, &info_known)) {
            /* ошибка декодирования или стоп: остаток входа не спасаем */
            s_dec.carry_len = 0;
            if (s_dec.stop_requested) break;
            continue;
        }
        /* [P3-EOS] необработанный хвост — в carry (он уже в начале acc_buf) */
        s_dec.carry_len = raw.len;
        if (raw.len > 0) {
            memmove(s_dec.acc_buf, raw.buffer, raw.len);
        }
    }

    if (!is_stream) {
        dsd_fade_restore();   /* страховка: вышли в паузе — вернуть DAC в строй */
    }

cleanup:
    if (s_dec.dec != NULL) {
        esp_audio_simple_dec_close(s_dec.dec);
        s_dec.dec = NULL;
    }
    if (s_dec.out_buf != NULL) {
        free(s_dec.out_buf);
        s_dec.out_buf = NULL;
        s_dec.out_buf_size = 0;
    }
    if (s_dec.pcm_buf != NULL) {
        free(s_dec.pcm_buf);
        s_dec.pcm_buf = NULL;
        s_dec.pcm_buf_size = 0;
    }
    if (s_dec.acc_buf != NULL) {
        free(s_dec.acc_buf);
        s_dec.acc_buf = NULL;
        s_dec.carry_len = 0;
    }
    /* [P2-23] буфер выхода ресемпла */
    if (s_rs_buf != NULL) {
        free(s_rs_buf);
        s_rs_buf = NULL;
        s_rs_buf_size = 0;
    }
    if (s_dec.read_buf != NULL) {
        free(s_dec.read_buf);
        s_dec.read_buf = NULL;
    }
    if (s_dec.ring != NULL) {
        vRingbufferDelete(s_dec.ring);
        s_dec.ring = NULL;
    }
    s_dec.task = NULL;
    ESP_LOGI(TAG, "Задача декодера завершена");
    /* конец трека: авто-переход (колбэк ставит main.c до старта декодера) */
    if (s_on_finish_cb != NULL && !s_dec.stop_requested
        && strncmp(s_dec.url, "adc://", 6) != 0) {
        s_on_finish_cb();
    }
    vTaskDelete(NULL);
}

/* ------------------------------ Публичный API ----------------------------- */

esp_err_t decoder_start(const char *url, decoder_type_t type, bool is_stream_hint)
{
    if (url == NULL || strlen(url) >= sizeof(s_dec.url)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* [P2-22] Мёртвый listen2.vdfm.ru (301 + TLS-reset) мигрируем на
     * listen.vdfm.ru в единой точке входа — покрывает и NVS-восстановление,
     * и HTTP-пульт, и пресеты, где бы они ни брались. */
    if (url && strstr(url, "listen2.vdfm.ru")) {
        static char mig[512];
        size_t n = 0;
        for (const char *p = url; *p && n < sizeof(mig) - 1; ) {
            if (strncmp(p, "listen2.vdfm.ru", 15) == 0) {
                memcpy(mig + n, "listen.vdfm.ru", 14);
                n += 14; p += 15;
            } else {
                mig[n++] = *p++;
            }
        }
        mig[n] = '\0';
        url = mig;   /* легально: переприсваиваем локальную копию параметра */
        ESP_LOGW(TAG, "P2-22: URL мигрирован listen2 -> listen");
    }
    if (s_dec.task != NULL) {
        return ESP_ERR_INVALID_STATE;   /* уже играет — сначала decoder_stop() */
    }
    decoder_type_t eff_type = (type != DEC_TYPE_AUTO) ? type : s_type_default;
    memset(&s_dec, 0, sizeof(s_dec));
    snprintf(s_dec.url, sizeof(s_dec.url), "%s", url);
    /* [P2-19] восстановление снапшота Xing-тега после seek-рестарта (сверка URL) */
    xing_snap_restore(&s_dec.xing, s_dec.url);
    s_dec.type_override = eff_type;
    s_dec.stop_requested = false;
    s_dec.current_fs = 0;
    /* [P2-23] сброс состояния ресемплира на новом источнике */
    rs_reset();
    /* P4c/P1-2: не будим PCM-порт при живом native (общие пины GPIO48/47) */
    if (!dsd_native_running()) {
        i2s_out_set_paused(false);
    }
    dsd_fade_restore();   /* новый источник не должен начаться в mute/«вполсилы» */

    /* DSD-файлы (.dsf/.dff): источник не нужен — dsd_dec.c читает файл сам */
    bool is_dsd_file = (strncmp(url, "file://", 7) == 0) && dsd_is_dsd_path(url);
    /* ADC-вход (adc://): источник — задача phono_adc.c (I²S RX + DSP) */
    bool is_adc = (strncmp(url, "adc://", 6) == 0);

    if (!is_dsd_file) {
        s_dec.ring = xRingbufferCreateWithCaps(DEC_RING_SIZE, RINGBUF_TYPE_BYTEBUF,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_dec.ring == NULL) {
            s_dec.ring = xRingbufferCreateWithCaps(DEC_RING_SIZE, RINGBUF_TYPE_BYTEBUF,
                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (s_dec.ring == NULL) {
            return ESP_ERR_NO_MEM;
        }

        if (is_adc) {
            /* запускаем приём с АЦП в этот же ringbuf */
            esp_err_t aerr = phono_adc_start(s_dec.ring);
            if (aerr != ESP_OK) {
                vRingbufferDelete(s_dec.ring);
                s_dec.ring = NULL;
                return aerr;
            }
        } else {
            /* запускаем HTTP-читатель в этот же ringbuf */
            /* [P3-EOS] колбэк сообщит декодеру о конце файла/ошибке источника */
            s_src_ended = false;
            esp_err_t err = http_source_start(url, s_dec.ring, src_evt_cb, NULL);
            if (err != ESP_OK) {
                vRingbufferDelete(s_dec.ring);
                s_dec.ring = NULL;
                return err;
            }
        }
    }

    /* [P2-23] декодер живёт на CPU1: на CPU0 — LVGL и esp-hosted, декодер
     * вытесняется и не успевает кормить тракт (underrun + мерцание экрана) */
    BaseType_t ok = xTaskCreatePinnedToCore(decoder_task, "decoder", DEC_TASK_STACK, NULL,
                                            DEC_TASK_PRIO, &s_dec.task, DEC_TASK_CORE);
    if (ok != pdPASS) {
        if (s_dec.ring != NULL) {
            http_source_stop();
            vRingbufferDelete(s_dec.ring);
            s_dec.ring = NULL;
        }
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Воспроизведение: %s (%s%s)", url, is_stream_hint ? "поток" : "файл",
             is_dsd_file ? ", DoP" : (is_adc ? ", ADC" : ""));
    return ESP_OK;
}

void decoder_stop(void)
{
    s_dec.stop_requested = true;
    s_dec.paused = false;
    /* P4c/P1-2: при живом native его порты не трогаем */
    if (!dsd_native_running()) {
        i2s_out_set_paused(false);
    }
    phono_adc_stop();      /* ADC-источник: глушим задачу ДО удаления ringbuf */
    http_source_stop();
    int waited = 0;
    while (s_dec.task != NULL && waited < DEC_STOP_DRAIN_MS) {
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    dsd_fade_restore();   /* задача могла выйти в паузе/средние fade — вернём DAC */
}

bool decoder_running(void)
{
    return s_dec.task != NULL && !s_dec.stop_requested;
}

/* ---------------- Асинхронное переключение источника (P2) ----------------
 * decoder_request(): не блокирует вызывающий поток (httpd/UI) на время
 * decoder_stop()+decoder_start(). Запрос кладётся в один слот — последний
 * выигрывает; отрабатывает постоянная задача dec_req: дожидается выхода
 * текущей задачи декодера и стартует новый источник. Если новый запрос
 * пришёл во время обработки — применится сразу после завершения текущего.
 * ------------------------------------------------------------------------ */
static SemaphoreHandle_t s_req_mux     = NULL;   /* защита слота запроса */
static SemaphoreHandle_t s_req_sem     = NULL;   /* сигнал задачи dec_req */
static char              s_req_url[512];
static decoder_type_t    s_req_type;
static volatile bool     s_req_pending = false;
/* [P2-2 R8] seek исполняет ЗАДАЧА декодера между блоками — прямой
 * dsd_seek_ms из httpd/LVGL рвал бы FILE* под dsd_read_pcm */

static void decoder_request_task(void *arg)
{
    (void)arg;
    char url[512];
    decoder_type_t type;
    for (;;) {
        xSemaphoreTake(s_req_sem, portMAX_DELAY);
        for (;;) {
            bool have = false;
            if (xSemaphoreTake(s_req_mux, pdMS_TO_TICKS(1000)) == pdTRUE) {
                have = s_req_pending;
                if (have) {
                    strlcpy(url, s_req_url, sizeof(url));
                    type = s_req_type;
                    s_req_pending = false;
                }
                xSemaphoreGive(s_req_mux);
            }
            if (!have) {
                break;
            }
            if (decoder_running()) {
                decoder_stop();   /* ожидание выхода задачи — но уже не в httpd */
            }
            esp_err_t e = decoder_start(url, type, false);
            if (e != ESP_OK) {
                ESP_LOGW(TAG, "decoder_request(%s): %s", url, esp_err_to_name(e));
            }
        }
    }
}

esp_err_t decoder_request(const char *url, decoder_type_t type, bool is_stream_hint)
{
    (void)is_stream_hint;
    if (url == NULL || strlen(url) >= sizeof(s_req_url)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_req_sem == NULL) {
        SemaphoreHandle_t mux = xSemaphoreCreateMutex();
        SemaphoreHandle_t sem = xSemaphoreCreateBinary();
        if (mux == NULL || sem == NULL) {
            if (mux) vSemaphoreDelete(mux);
            if (sem) vSemaphoreDelete(sem);
            return ESP_ERR_NO_MEM;
        }
        s_req_mux = mux;
        s_req_sem = sem;
        if (xTaskCreate(decoder_request_task, "dec_req", 6144, NULL,
                        DEC_TASK_PRIO - 1, NULL) != pdPASS) {
            vSemaphoreDelete(s_req_mux); s_req_mux = NULL;
            vSemaphoreDelete(s_req_sem); s_req_sem = NULL;
            return ESP_ERR_NO_MEM;
        }
    }
    if (xSemaphoreTake(s_req_mux, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    strlcpy(s_req_url, url, sizeof(s_req_url));
    s_req_type = type;
    s_req_pending = true;
    xSemaphoreGive(s_req_mux);
    xSemaphoreGive(s_req_sem);   /* если хелпер занят — подберёт в следующей итерации */
    return ESP_OK;
}

void decoder_set_type(decoder_type_t type)
{
    s_type_default = type;
}

/* ------------------------------ Пауза -------------------------------------
 * Файлы: i2s_out_write перестаёт подавать данные — DMA досиграет буферы,
 * auto_clear даёт тишину, декодер стоит в месте записи. Для радиопотока
 * пауза реализуется mute DAC: декодер продолжает работать (буфер не
 * переполняется, при снятии паузы звук возвращается без рывка). */
void decoder_pause(void)
{
    if (!decoder_running() || s_dec.paused) return;
    s_dec.paused = true;
    if (dsd_native_running()) {
        /* Native DSD: штатный i2s_out уже в паузе — паузим native-порты,
         * иначе resume вернёт PCM-порт на GPIO48/47, пока native играет. */
        dsd_native_pause(true);
        return;
    }
    if (http_source_is_stream()) {
        /* Радио: мгновенный mute — декодер продолжает качать буфер, при
         * снятии паузы звук вернётся без рывка. */
        i2s_out_set_paused(true);
        es9039_mute(true);
    }
    /* Файлы (DoP/PCM) и ADC: только флаг — затухание и паузу DMA делает
     * задача декодера (переход виден в её цикле). */
}

void decoder_resume(void)
{
    if (!s_dec.paused) return;
    s_dec.paused = false;
    if (dsd_native_running()) {
        dsd_native_pause(false);
        return;
    }
    if (http_source_is_stream()) {
        i2s_out_set_paused(false);
        es9039_mute(false);
    }
    /* Файлы (DoP/PCM) и ADC: пуск подачи и разгон делает задача декодера */
}

bool decoder_paused(void)
{
    return s_dec.task != NULL && s_dec.paused;
}

void decoder_set_on_finish(void (*cb)(void))
{
    s_on_finish_cb = cb;
}

/* Прогресс файла: pos/total — прочитанное из файла (приближение позиции
 * воспроизведения: за вычетом буфера ringbuf ~0.3-1 с аудио). Для радио
 * total = 0. */
void decoder_progress(uint64_t *pos, uint64_t *total)
{
    if (pos)   *pos = 0;
    if (total) *total = 0;
    if (!decoder_running()) return;

    if (s_dec.dsd != NULL) {
        dsd_get_progress(s_dec.dsd, pos, total);
        return;
    }
    http_source_progress(pos, total);
}

/* Точный прогресс: миллисекунды позиции и длительности.
 *   DSD:  байты на канал -> мс (1 байт/канал = 8 DSD-сэмплов): точные цифры
 *         из заголовка файла.
 *   PCM:  позиция = декодированные сэмплы / fs (реальная позиция, не позиция
 *         чтения файла). Длительность: file_total*8000/bitrate (битрейт от
 *         декодера: MP3 — из первого кадра, FLAC/WAV — может быть 0) либо
 *         эмпирика consumed/played (работает и для VBR, но как среднее —
 *         погрешность до секунд в начале VBR-файла).
 * seekable: файл (не радио) с известным размером и длительностью. */
void decoder_progress_ext(uint32_t *pos_ms, uint32_t *total_ms, bool *seekable)
{
    if (pos_ms)   *pos_ms = 0;
    if (total_ms) *total_ms = 0;
    if (seekable) *seekable = false;
    if (!decoder_running()) return;

    /* ADC: живой поток — позиция по сэмплам, длительности нет, не перематывается */
    if (strncmp(s_dec.url, "adc://", 6) == 0) {
        if (s_dec.current_fs > 0 && s_dec.samples > 0) {
            if (pos_ms) *pos_ms = (uint32_t)((s_dec.samples * 1000ULL) / s_dec.current_fs);
        }
        if (seekable) *seekable = false;
        return;
    }

    if (s_dec.dsd != NULL) {
        uint64_t pos = 0, total = 0;
        dsd_get_progress(s_dec.dsd, &pos, &total);
        uint32_t rate = dsd_get_rate(s_dec.dsd);
        if (rate > 0) {
            if (pos_ms)   *pos_ms   = (uint32_t)((pos * 8000ULL) / rate);
            if (total_ms) *total_ms = (uint32_t)((total * 8000ULL) / rate);
        }
        if (seekable) *seekable = (total > 0);
        return;
    }

    /* PCM */
    uint64_t fpos = 0, ftotal = 0;
    http_source_progress(&fpos, &ftotal);
    if (s_dec.current_fs > 0 && s_dec.samples > 0) {
        if (pos_ms) *pos_ms = (uint32_t)((s_dec.samples * 1000ULL) / s_dec.current_fs);
    }
    uint32_t tm = 0;
    /* [P2-19] приоритет: длительность из тега Xing/Info/VBRI точнее всего */
    if (s_dec.xing.done && s_dec.xing.frames > 0 && s_dec.xing.fs > 0) {
        tm = mp3_xing_total_ms(&s_dec.xing);
    } else if (ftotal > 0) {
        if (s_dec.info_bitrate > 0) {
            tm = (uint32_t)((ftotal * 8000ULL) / s_dec.info_bitrate);
        } else if (s_dec.consumed > 0) {
            uint32_t pm = (s_dec.current_fs > 0)
                ? (uint32_t)((s_dec.samples * 1000ULL) / s_dec.current_fs) : 0;
            if (pm > 2000) {
                tm = (uint32_t)((ftotal * (uint64_t)pm) / s_dec.consumed);
            }
        }
    }
    if (total_ms) *total_ms = tm;
    if (seekable) *seekable = (tm > 0) && !http_source_is_stream();
}

/* --------------------------- Перемотка ------------------------------------
 * Стратегия: рестарт конвейера с байтового офсета. Источник (file:// — fseek,
 * http:// — Range) начинает чтение с офсета, декодер пересинхронизируется
 * (MP3 — MPEG sync; FLAC/WAV — требуют заголовок, не поддерживаются).
 * Так пайплайн не остаётся с полубуфером старого контента, а длительность
 * почти не заметна (0.3-1 с на рестарт + переключение частоты DAC).
 *
 * Точность:
 *   - DSD: seek точный (кадры фиксированного размера, из заголовка);
 *   - MP3 CBR: ~1-2 кадра; VBR: Xing/Info/VBRI-TOC ([P2-19]) — офсет по
 *     таблице с точностью до кадра; без тега — эмпирика bytes/sec
 *     (погрешность до секунд в переменных файлах).
 *
 * Пауза сохраняется: если позицию меняли на паузе — вернёмся в паузу. */
esp_err_t decoder_seek(uint32_t ms)
{
    if (!decoder_running()) return ESP_ERR_INVALID_STATE;
    if (strncmp(s_dec.url, "adc://", 6) == 0) {
        ESP_LOGW(TAG, "перемотка ADC-входа невозможна (живой поток)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (s_dec.dsd != NULL) {
        /* [P2-2 R8] seek исполняет ЗАДАЧА декодера между блоками —
         * прямой dsd_seek_ms из httpd/LVGL рвал бы FILE* под dsd_read_pcm */
        s_seek_ms = ms;
        s_seek_pending = true;
        return ESP_OK;
    }
    if (http_source_is_stream()) {
        ESP_LOGW(TAG, "перемотка радио невозможна");
        return ESP_ERR_NOT_SUPPORTED;
    }
    decoder_type_t eff = detect_type(s_dec.url, s_dec.type_override);
    if ((int)eff != (int)ESP_AUDIO_SIMPLE_DEC_TYPE_MP3) {
        /* FLAC/WAV: рестарт с середины требует заголовок — пока не поддержано
         * (TODO: проверить mid-stream sync на железе; для FLAC добавить seektable). */
        ESP_LOGW(TAG, "перемотка для %s пока не поддерживается",
                 esp_audio_simple_dec_get_name(eff));
        return ESP_ERR_NOT_SUPPORTED;
    }

    uint64_t fpos = 0, ftotal = 0;
    http_source_progress(&fpos, &ftotal);
    uint64_t offset;
    uint32_t played_ms = (s_dec.current_fs > 0)
        ? (uint32_t)((s_dec.samples * 1000ULL) / s_dec.current_fs) : 0;

    if (s_dec.xing.done && s_dec.xing.toc_ok) {
        /* [P2-19] TOC Xing/VBRI: офсет с точностью до кадра */
        offset = mp3_xing_seek_offset(&s_dec.xing, ms);
    } else if (played_ms > 2000 && s_dec.consumed > 0) {
        /* эмпирика: сжатые байты на секунду по факту (VBR-устойчиво) */
        offset = ((uint64_t)s_dec.consumed * ms) / played_ms;
    } else if (s_dec.info_bitrate > 0) {
        offset = ((uint64_t)s_dec.info_bitrate / 8) * (ms / 1000);
    } else {
        ESP_LOGW(TAG, "нет данных для расчёта офсета — seek отклонён");
        return ESP_ERR_INVALID_STATE;
    }
    if (ftotal > 0 && offset >= ftotal) {
        offset = (ftotal > 1024) ? ftotal - 1024 : 0;
    }

    bool was_paused = s_dec.paused;
    char url[512];
    snprintf(url, sizeof(url), "%s", s_dec.url);
    decoder_type_t type = s_dec.type_override;

    /* [P2-19] снапшот тега: после рестарта голову не сканируем заново */
    xing_snap_save(&s_dec.xing, url);
    ESP_LOGI(TAG, "Seek: %lu мс -> офсет %llu (%s)", (unsigned long)ms,
             (unsigned long long)offset, url);
    http_source_set_start_offset(offset);
    decoder_stop();
    esp_err_t e = decoder_start(url, type, false);
    if (e == ESP_OK && was_paused) {
        decoder_pause();
    }
    return e;
}
