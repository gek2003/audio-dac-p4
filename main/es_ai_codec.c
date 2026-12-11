/*
 *  es_ai_codec.c — ИИ-тракт на I2S1: ES8311 (DAC) + ES7210 (ADC).
 *  Этап 1: DAC-тракт ES8311 — init по I2C, I2S1 TX master,
 *  проверочный тон 440 Гц, 48 кГц, stereo 32-bit, 5 секунд.
 *  MCLK 12,288 МГц (256*FS) от P4 на GPIO13 — для ES8311 и ES7210 (общая шина).
 *  Захват ES7210 (RX, GPIO11) — этап 2.
 */
#include "es_ai_codec.h"

#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2s_std.h"
#include "es8311.h"

static const char *TAG = "es_ai";

#define ES_AI_MCLK_PIN  GPIO_NUM_13
#define ES_AI_SCLK_PIN  GPIO_NUM_12
#define ES_AI_LRCK_PIN  GPIO_NUM_10
#define ES_AI_TX_PIN    GPIO_NUM_9    /* -> ES8311 DSDIN */
#define ES_AI_FS        48000
#define ES_AI_MCLK_HZ   (256u * ES_AI_FS)   /* 12.288 МГц — есть в coeff-таблице es8311 */

#define ES_AI_BOOT_TEST 1            /* 0 — отключить проверочный тон при старте */
#define ES_AI_TEST_TONE_MS  5000
#define ES_AI_TEST_TONE_HZ  440
#define ES_AI_TEST_VOLUME   60       /* 0..100 */

typedef struct {
    i2s_chan_handle_t tx;
    es8311_handle_t dev;
    uint8_t addr;
    bool i2s_ok;
} es_ai_ctx_t;

static es_ai_ctx_t s_ai = {0};

/* Тон 440 Гц 5 с, потом тишина (auto_clear) и mute. */
static void tone_task(void *arg)
{
    enum { FRAMES = 256 };
    static int32_t buf[2 * FRAMES];
    const double w = 2.0 * 3.14159265358979323846 * ES_AI_TEST_TONE_HZ / ES_AI_FS;
    const int32_t amp = (int32_t)(2147483647.0 * 0.10);   /* ~ -20 dBFS */
    TickType_t t0 = xTaskGetTickCount();
    double ph = 0.0;
    while ((xTaskGetTickCount() - t0) < pdMS_TO_TICKS(ES_AI_TEST_TONE_MS)) {
        for (int i = 0; i < FRAMES; i++, ph += w) {
            int32_t s = (int32_t)(amp * sin(ph));
            buf[2 * i] = s; buf[2 * i + 1] = s;
        }
        size_t written = 0;
        if (i2s_channel_write(s_ai.tx, buf, sizeof(buf), &written, -1) != ESP_OK) break;
    }
    (void)es8311_voice_mute(s_ai.dev, true);
    ESP_LOGI(TAG, "Проверочный тон завершён, ES8311 заглушен");
    vTaskDelete(NULL);
}

esp_err_t es_ai_codec_init(i2c_master_bus_handle_t bus)
{
    if (!bus) return ESP_ERR_INVALID_ARG;

    /* --- ES8311: адрес по пину CE (R69) — 0x18 или 0x19 --- */
    s_ai.addr = (i2c_master_probe(bus, 0x18, 50) == ESP_OK) ? 0x18 :
                (i2c_master_probe(bus, 0x19, 50) == ESP_OK) ? 0x19 : 0;
    if (s_ai.addr == 0) {
        ESP_LOGW(TAG, "ES8311 не отвечает ни на 0x18, ни на 0x19 — ИИ-тракт отключён");
        return ESP_ERR_NOT_FOUND;
    }
    s_ai.dev = es8311_create(bus, s_ai.addr, 100000);
    ESP_RETURN_ON_FALSE(s_ai.dev, ESP_ERR_NO_MEM, TAG, "es8311_create");

    /* --- I2S1 TX master: 48 кГц, слоты 32 бит stereo, MCLK на GPIO13 --- */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_ai.tx, NULL), TAG, "new channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(ES_AI_FS),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = ES_AI_MCLK_PIN,      /* 256*FS = 12.288 МГц — шина на ES8311+ES7210 */
            .bclk = ES_AI_SCLK_PIN,
            .ws   = ES_AI_LRCK_PIN,
            .dout = ES_AI_TX_PIN,
            .din  = I2S_GPIO_UNUSED,     /* RX (GPIO11 <- ES7210) — этап 2 */
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_ai.tx, &std_cfg), TAG, "init std");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_ai.tx), TAG, "enable");
    s_ai.i2s_ok = true;

    /* --- Конфиг ES8311: MCLK с пина 2 (GPIO13), DAC 32 бит --- */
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

    ESP_LOGI(TAG, "ES8311 @0x%02X: init OK (FS=%u, MCLK=%lu Гц, слоты 32 бит, "
             "GPIO13/12/10/9; OUTP/OUTN — тон 440 Гц)", s_ai.addr, ES_AI_FS,
             (unsigned long)ES_AI_MCLK_HZ);

#if ES_AI_BOOT_TEST
    if (xTaskCreate(tone_task, "es_ai_tone", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGW(TAG, "не удалось создать задачу тест-тона");
    }
#endif
    return ESP_OK;
}
