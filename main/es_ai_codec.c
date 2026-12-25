/*
 *  es_ai_codec.c — ИИ-тракт на I2S1: ES8311 (DAC) + ES7210 (ADC).
 *  Этап 2: дуплексная пара TX+RX на одном контроллере (общие BCLK/WS/MCLK),
 *  тест: тон 440 Гц 5 с (TX) + захват микрофона 15 с с RMS в лог (RX).
 *  Пины: MCLK=GPIO13, SCLK=GPIO12, LRCK=GPIO10,
 *  DSDIN (в ES8311)=GPIO9, SDOUT (из ES7210)=GPIO11.
 *
 *  [P3-PA] Динамик подключён через усилитель NS4150B (U15), вход разрешения
 *  PA_CTRL = GPIO53 (через R100; подтяжка R101 10K на AGND => после сброса
 *  пин в 0 и усилитель заглушён). Прошивка GPIO53 не трогала — включение
 *  добавлено здесь: 1 = работа, 0 = shutdown.
 */
#include "es_ai_codec.h"

#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "es8311.h"
#include "es7210.h"
#include "i2s_out.h"
#include "xiaozhi_client.h"

static const char *TAG = "es_ai";

#define ES_AI_MCLK_PIN  GPIO_NUM_13
#define ES_AI_SCLK_PIN  GPIO_NUM_12
#define ES_AI_LRCK_PIN  GPIO_NUM_10
#define ES_AI_TX_PIN    GPIO_NUM_9    /* -> ES8311 DSDIN */
#define ES_AI_RX_PIN    GPIO_NUM_11   /* <- ES7210 SDOUT */
#define ES_AI_FS        48000
#define ES_AI_MCLK_HZ   (256u * ES_AI_FS)   /* 12.288 МГц */

#define ES_AI_PA_CTRL_PIN  GPIO_NUM_53   /* NS4150B: 1 = работа, 0 = shutdown */

#define ES_AI_BOOT_TEST       1      /* 0 — отключить оба теста при старте */
#define ES_AI_TEST_TONE_EN    0      /* [P3-GAIN] проверочный тон 440 Гц при старте — выключен */
#define ES_AI_TEST_TONE_MS    10000   /* было 5000 */
#define ES_AI_TEST_TONE_HZ    440
#define ES_AI_TEST_VOLUME     100     /* было 60 */     /* 0..100 */
#define ES_AI_FALLBACK_VOLUME 100     /* громкость fallback-маршрута (0..100) */
#define ES_AI_FALLBACK_GAIN_NUM 1    /* [P3-GAIN] программное усиление: 12=+21.6 дБ, настраивается одним числом */
/* гейн 1: чистый тракт, громкости хватает */
/* [P3-GAIN] колено лимитера: 3/4 полного диапазона post-gain.
 * При гейне 12 это вход выше ~-24 дБFS — всё громче мягко поджимается
 * вместо жёсткой сатурации. Настраивается одним числом (доли INT32_MAX).
 * Порог ниже (например * 1 / 2) — больше запаса и плотнее звук, но заметнее компрессия;
 * выше (* 7 / 8) — прозрачнее, но ближе к жёсткому клипу. */
#define ES_AI_FALLBACK_KNEE  (2147483647LL * 3 / 4)
#define ES_AI_MIC_TEST_MS     15000  /* длительность захвата */
#define ES_AI_MIC_LOG_MS      500    /* интервал лога RMS */
#define ES_AI_MIC_GAIN        ES7210_MIC_GAIN_30DB
#define ES_AI_MIC_BIAS        ES7210_MIC_BIAS_2V87

typedef struct {
    i2s_chan_handle_t tx;
    i2s_chan_handle_t rx;
    es8311_handle_t   dev;    /* ES8311 */
    es7210_dev_handle_t adc;  /* ES7210 */
    uint8_t addr;
    bool i2s_ok;
} es_ai_ctx_t;

static es_ai_ctx_t s_ai = {0};

/* [P3-ROUTE] Флаг активации fallback-маршрута (декодер -> ES8311).
 * Используется и fallback-записью, и тест-тоном: тон глушит кодек
 * только если fallback ещё не начал играть. */
static bool s_fb_started = false;

/* TTS-выход: активация ES8311 при первом чанке ассистента */
static bool s_tts_started = false;

/* [P3-PA] --- Усилитель NS4150B на динамик: включение по PA_CTRL (GPIO53) --- */
static esp_err_t pa_amp_enable(bool on)
{
    ESP_RETURN_ON_ERROR(gpio_reset_pin(ES_AI_PA_CTRL_PIN), TAG, "pa reset");
    ESP_RETURN_ON_ERROR(gpio_set_direction(ES_AI_PA_CTRL_PIN, GPIO_MODE_OUTPUT),
                        TAG, "pa dir");
    ESP_RETURN_ON_ERROR(gpio_set_level(ES_AI_PA_CTRL_PIN, on ? 1 : 0),
                        TAG, "pa level");
    ESP_LOGI(TAG, "PA NS4150B: CTRL(GPIO53)=%d (%s)",
             on ? 1 : 0, on ? "работа" : "shutdown");
    return ESP_OK;
}

/* --- Тест TX: тон 440 Гц 5 с, потом тишина (auto_clear) и mute --- */
#if ES_AI_TEST_TONE_EN
static void tone_task(void *arg)
{
    enum { FRAMES = 256 };
    static int32_t buf[2 * FRAMES];
    const double w = 2.0 * 3.14159265358979323846 * ES_AI_TEST_TONE_HZ / ES_AI_FS;
    const int32_t amp = (int32_t)(2147483647.0 * 0.50);   /* было 0.10 — теперь ~ -6 dBFS */ /* ~ -20 dBFS */
    TickType_t t0 = xTaskGetTickCount();
    double ph = 0.0;
    while ((xTaskGetTickCount() - t0) < pdMS_TO_TICKS(ES_AI_TEST_TONE_MS)) {
        if (s_fb_started) break;   /* [P3-ROUTE] трек пошёл — тон срочно стоп */
        for (int i = 0; i < FRAMES; i++, ph += w) {
            int32_t s = (int32_t)(amp * sin(ph));
            buf[2 * i] = s; buf[2 * i + 1] = s;
        }
        size_t written = 0;
        if (i2s_channel_write(s_ai.tx, buf, sizeof(buf), &written, -1) != ESP_OK) break;
    }
    /* [P3-ROUTE] mute только если fallback ещё не играл — иначе глушим
     * уже звучащий декодер (гонка abort-тона с активацией fallback). */
    if (!s_fb_started) {
        (void)es8311_voice_mute(s_ai.dev, true);
        /* [P3-PA] Усилитель остаётся включённым после теста: путь
         * декодер -> ES8311 -> NS4150B заведём следующим шагом; щелчка нет —
         * кодек в mute, громкость не меняется. */
        ESP_LOGI(TAG, "Проверочный тон завершён, ES8311 заглушен");
    } else {
        ESP_LOGI(TAG, "Проверочный тон прерван: fallback-маршрут активен");
    }
    vTaskDelete(NULL);
}
#endif


/* --- Тест RX: 15 с захвата, RMS по каналам каждые 500 мс --- */
static void mic_task(void *arg)
{
    enum { FRAMES = 512 };
    static int32_t buf[2 * FRAMES];
    static int16_t mono[FRAMES];
    const double k = 1.0 / 2147483648.0;
    double acc_l = 0.0, acc_r = 0.0;
    size_t nacc = 0;

    for (;;) {
        size_t nread = 0;
        if (i2s_channel_read(s_ai.rx, buf, sizeof(buf), &nread, 200) != ESP_OK || nread == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        size_t frames = nread / (2 * sizeof(int32_t));
        for (size_t i = 0; i < frames; i++) {
            double l = (double)buf[2 * i]     * k;
            double r = (double)buf[2 * i + 1] * k;
            acc_l += l * l; acc_r += r * r;
        }
        nacc += frames;
        if (nacc >= (size_t)(ES_AI_FS * ES_AI_MIC_LOG_MS / 1000)) {
            double rl = sqrt(acc_l / nacc), rr = sqrt(acc_r / nacc);
            ESP_LOGI(TAG, "MIC RMS: L=%.4f (%+.1f dBFS)  R=%.4f (%+.1f dBFS)",
                     rl, 20.0 * log10(rl + 1e-9),
                     rr, 20.0 * log10(rr + 1e-9));
            acc_l = acc_r = 0.0; nacc = 0;
        }
        /* хук микрофона: левый канал RX int32 -> int16 (сатурация) -> xiaozhi */
        for (size_t i = 0; i < frames; i++) {
            int32_t v = buf[2 * i] >> 16;
            if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
            mono[i] = (int16_t)v;
        }
        xz_mic_feed(mono, (int)frames);
    }
}

/* [P3-ROUTE] --- Fallback-выход: декодер играет через ES8311, если нет ES9039 --- */

/* [P3-GAIN] буфер усиливается на месте — сигнатура без const
 * (совпадает с типом колбэка в i2s_out.h) */
static esp_err_t es_ai_fallback_write(void *pcm, size_t bytes)
{
    if (s_ai.tx == NULL) return ESP_ERR_INVALID_STATE;
    if (!s_fb_started) {
        (void)es8311_voice_volume_set(s_ai.dev, ES_AI_FALLBACK_VOLUME, NULL);
        (void)es8311_voice_mute(s_ai.dev, false);
        s_fb_started = true;
        ESP_LOGI(TAG, "Fallback: маршрут декодер->ES8311 активирован (vol=%d)",
                 ES_AI_FALLBACK_VOLUME);
    }
    /* [P3-GAIN] усиление с мягким коленом: ниже порога — точный гейн ×12
     * (int64, без FPU), выше — плавное поджатие до 0 dBFS, непрерывное
     * по значению и наклону (щелчка на стыке нет). */
    int32_t *w = (int32_t *)pcm;
    size_t n = bytes / sizeof(int32_t);
    const int64_t knee = ES_AI_FALLBACK_KNEE;
    const float knee_w = (float)(2147483648LL - knee);
    for (size_t i = 0; i < n; i++) {
        int64_t g = (int64_t)w[i] * ES_AI_FALLBACK_GAIN_NUM;
        int64_t a = (g >= 0) ? g : -g;
        if (a > knee) {
            float x = (float)(a - knee) / knee_w;
            float t = (x >= 3.0f) ? 1.0f
                    : x * (27.0f + x * x) / (27.0f + 9.0f * x * x);
            int64_t v = knee + (int64_t)(knee_w * t);
            if (v > 2147483000LL) v = 2147483000LL;
            w[i] = (int32_t)((g >= 0) ? v : -v);
        } else {
            w[i] = (int32_t)g;
        }
    }
    /* хук AEC-референса: левый канал УЖЕ усиленного буфера (пост-гейн),
     * так что референс совпадает с реально играющим звуком */
    /* [P2-24] ref-хук временно отключён: активирует AEC-путь AFE, который
     * конкурирует с декодером за CPU1 (dec 880мкс/с, out 62%, тремоло).
     * Вернуть после неблокирующего кольца референса.
     if (n > 0) {
        static int16_t ref[2048];
        size_t off = 0;
        while (off < n) {
            size_t chunk = n - off;
            if (chunk > 2048) chunk = 2048;
            for (size_t i = 0; i < chunk; i++) {
                int32_t v = w[(off + i) * 2] >> 16;
                if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
                ref[i] = (int16_t)v;
            }
        xz_ref_feed(ref, (int)chunk);
        off += chunk;
        }
    }
    */
    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_ai.tx, pcm, bytes, &written, -1);
    return (err == ESP_OK && written == bytes) ? ESP_OK : ESP_FAIL;
}

/* v1: только 48000 Гц (нативная частота тракта). Остальные частоты пока
 * играют на 48к — полный multi-rate сделаем следующим патчем. */
static esp_err_t es_ai_fallback_set_fs(uint32_t fs)
{
    if (s_ai.tx == NULL) return ESP_ERR_INVALID_STATE;
    if (fs == ES_AI_FS) return ESP_OK;
    ESP_LOGW(TAG, "Fallback ES8311: FS=%lu Гц не переключена — играем на 48000",
             (unsigned long)fs);
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t es_ai_codec_init(i2c_master_bus_handle_t bus)
{
    if (!bus) return ESP_ERR_INVALID_ARG;

    /* --- Слоты на шине I2C: ES8311 (0x18/0x19), ES7210 (0x40) --- */
    bool has_dac = (i2c_master_probe(bus, 0x18, 50) == ESP_OK) ||
                   (i2c_master_probe(bus, 0x19, 50) == ESP_OK);
    bool has_adc = (i2c_master_probe(bus, 0x40, 50) == ESP_OK);
    if (!has_dac && !has_adc) {
        ESP_LOGW(TAG, "ES8311 (0x18/0x19) и ES7210 (0x40) не найдены — ИИ-тракт отключён");
        return ESP_ERR_NOT_FOUND;
    }

    /* --- I2S1: дуплексная пара TX+RX одним вызовом (общие клоки) --- */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    chan_cfg.dma_frame_num = 511;           /* ~4 КБ/дескриптор */
    chan_cfg.dma_desc_num  = 4;             /* ~16 КБ на канал ≈ 43 мс при 48к/32бит/стерео */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_ai.tx, &s_ai.rx), TAG, "new channel");
    s_ai.i2s_ok = true;

    if (has_dac) {
        s_ai.addr = (i2c_master_probe(bus, 0x18, 50) == ESP_OK) ? 0x18 : 0x19;
        s_ai.dev = es8311_create(bus, s_ai.addr, 100000);
        ESP_RETURN_ON_FALSE(s_ai.dev, ESP_ERR_NO_MEM, TAG, "es8311_create");

        i2s_std_config_t tx_cfg = {
            .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(ES_AI_FS),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = ES_AI_MCLK_PIN,
                .bclk = ES_AI_SCLK_PIN,
                .ws   = ES_AI_LRCK_PIN,
                .dout = ES_AI_TX_PIN,
                .din  = I2S_GPIO_UNUSED,
                .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
            },
        };
        ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_ai.tx, &tx_cfg), TAG, "init tx");
        ESP_RETURN_ON_ERROR(i2s_channel_enable(s_ai.tx), TAG, "enable tx");

        es8311_clock_config_t cclk = {
            .mclk_inverted = false,
            .sclk_inverted = false,
            .mclk_from_mclk_pin = true,
            .mclk_frequency = (int)ES_AI_MCLK_HZ,
            .sample_frequency = ES_AI_FS,
        };
        ESP_RETURN_ON_ERROR(es8311_init(s_ai.dev, &cclk,
                                        ES8311_RESOLUTION_32, ES8311_RESOLUTION_32),
                            TAG, "es8311_init");
        ESP_RETURN_ON_ERROR(es8311_voice_volume_set(s_ai.dev, ES_AI_TEST_VOLUME, NULL),
                            TAG, "volume");
        ESP_RETURN_ON_ERROR(es8311_voice_mute(s_ai.dev, false), TAG, "unmute");
        /* [P3-PA] Включаем усилитель ПОСЛЕ unmute кодека: на момент подачи
         * CTRL=1 на выходе тишина, щелчка включения не будет. */
        ESP_RETURN_ON_ERROR(pa_amp_enable(true), TAG, "pa enable");
        ESP_LOGI(TAG, "ES8311 @0x%02X: init OK (FS=%u, MCLK=%lu Гц, GPIO13/12/10/9)",
                 s_ai.addr, ES_AI_FS, (unsigned long)ES_AI_MCLK_HZ);
        /* [P3-ROUTE] регистрируем ES8311 как fallback-выход декодера */
        i2s_out_set_fallback(es_ai_fallback_write, es_ai_fallback_set_fs);
    }

    if (has_adc) {
        es7210_i2c_config_t i2c7210 = { .i2c_bus = bus, .i2c_addr = 0x40 };
        ESP_RETURN_ON_ERROR(es7210_new_codec(&i2c7210, &s_ai.adc), TAG, "es7210_new_codec");

        /* RX: те же пины клоков (дуплексная пара одного контроллера —
         * совпадение пинов внутри контроллера допустимо). Если ES8311 нет,
         * RX остаётся единственным мастером и водит клоки сам. */
        i2s_std_config_t rx_cfg = {
            .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(ES_AI_FS),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = ES_AI_MCLK_PIN,
                .bclk = ES_AI_SCLK_PIN,
                .ws   = ES_AI_LRCK_PIN,
                .dout = I2S_GPIO_UNUSED,
                .din  = ES_AI_RX_PIN,
                .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
            },
        };
        ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_ai.rx, &rx_cfg), TAG, "init rx");
        ESP_RETURN_ON_ERROR(i2s_channel_enable(s_ai.rx), TAG, "enable rx");

        es7210_codec_config_t cfg7210 = {
            .sample_rate_hz = ES_AI_FS,
            .mclk_ratio     = 256,
            .i2s_format     = ES7210_I2S_FMT_I2S,
            .bit_width      = ES7210_I2S_BITS_32B,
            .mic_bias       = ES_AI_MIC_BIAS,
            .mic_gain       = ES_AI_MIC_GAIN,
            .flags.tdm_enable = 0,
        };
        ESP_RETURN_ON_ERROR(es7210_config_codec(s_ai.adc, &cfg7210), TAG, "es7210_config_codec");
        ESP_RETURN_ON_ERROR(es7210_config_volume(s_ai.adc, 0), TAG, "es7210_config_volume"); /* 0 dB */
        ESP_LOGI(TAG, "ES7210 @0x40: config OK (FS=%u, MCLK=%lu Гц, 32 бит stereo, "
                 "gain 30 dB, bias 2.87 В)", ES_AI_FS, (unsigned long)ES_AI_MCLK_HZ);

        /* Захват микрофона живёт всегда (не только в boot-тесте):
         * задачу вынесли из-под #if ES_AI_BOOT_TEST. */
        if (xTaskCreate(mic_task, "es_ai_mic", 4096, NULL, 5, NULL) != pdPASS) {
            ESP_LOGW(TAG, "не удалось создать задачу захвата");
        }
    }

#if ES_AI_BOOT_TEST && ES_AI_TEST_TONE_EN
    if (has_dac && xTaskCreate(tone_task, "es_ai_tone", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGW(TAG, "не удалось создать задачу тест-тона");
    }
#endif

    ESP_LOGI(TAG, "ИИ-тракт: DAC=%s ADC=%s, I2S1 дуплекс, FS=%u",
             has_dac ? "ES8311" : "-", has_adc ? "ES7210" : "-", ES_AI_FS);
    return ESP_OK;
}

/* TTS-приёмник Xiaozhi: моно int16 @48 кГц -> ES8311 (32 бит стерео).
 * Масштаб тот же, что в decoder.c: 16-бит -> старшие разряды (<<16).
 * Стерео-дубль — ES8311 в стерео-слоте. Запись чанками по 2880 кадров
 * (60 мс при 48 кГц, ~23 КБ), чтобы не упереться в буфер DMA при
 * произвольном размере чанка TTS от сервера. */
void es_ai_assist_write(const int16_t *mono48k, int n)
{
    if (s_ai.tx == NULL || mono48k == NULL || n <= 0) return;
    if (!s_tts_started) {
        (void)es8311_voice_volume_set(s_ai.dev, ES_AI_FALLBACK_VOLUME, NULL);
        (void)es8311_voice_mute(s_ai.dev, false);
        s_tts_started = true;
        ESP_LOGI(TAG, "TTS: выход ES8311 активирован (vol=%d)", ES_AI_FALLBACK_VOLUME);
    }
    static int32_t stereo[2 * 2880];
    int off = 0;
    while (off < n) {
        int chunk = n - off;
        if (chunk > 2880) chunk = 2880;
        for (int i = 0; i < chunk; i++) {
            int32_t v = (int32_t)mono48k[off + i] << 16;
            stereo[2 * i]     = v;
            stereo[2 * i + 1] = v;
        }
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_ai.tx, stereo,
                                          (size_t)chunk * 2 * sizeof(int32_t),
                                          &written, -1);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "TTS i2s_channel_write: %s", esp_err_to_name(err));
            return;
        }
        off += chunk;
    }
}
