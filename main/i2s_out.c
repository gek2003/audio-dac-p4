/*
 * ============================================================================
 *  i2s_out.c — ESP32-P4 как мастер BCLK/LRCK для ES9039Q2M
 *  ESP-IDF v6.1, новый драйвер I²S (driver/i2s_std.h)
 *
 *  НОТАЦИЯ: legacy-драйвер driver/i2s.h в ESP-IDF v6.0 удалён полностью —
 *  используется только driver/i2s_std.h.
 *
 *  MCLK DAC'а НЕ подаётся с ESP32-P4.
 *
 *    ES9039Q2M тактируется локальным генератором платы NDK NZ2520SDA
 *    49,152 МГц (пин MCLK платы), а P4 подаёт только BCLK, LRCK и DATA —
 *    DAC работает в ASYNC slave (HW19-эквивалент, HW-таблица стр. 17;
 *    в SW-режиме: Reg 1[6] SYNC_MODE = 0).
 *
 *    Требование даташита: 130*FS <= MCLK <= 50 МГц. При MCLK = 49,152 МГц
 *    покрывается весь диапазон FS до 384 кГц — при смене частоты на лету
 *    пересобираются только BCLK/LRCK на P4, DAC ресемплирует на свой
 *    чистый MCLK.
 *
 *    Преимущества: чистота тактирования DAC не зависит от P4-PLL.
 *    Цена: локальный генератор не кратен семейству 44,1 кГц — для
 *    максимального качества 44,1/88,2/176,4 кГц нужен второй генератор
 *    45,1584 МГц (см. обсуждение). В ASYNC DAC ресемплирует сам.
 *
 *  Пины I²S подтверждены схемой: BCK=GPIO46, WS=GPIO47, DATA=GPIO48.
 * ============================================================================
 */

#include <stddef.h>
#include <stdint.h>

#include "driver/i2s_std.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include "spectrum.h"
#include "ui.h"
#include "i2s_out.h"

static const char *TAG = "i2s_out";

/* MCLK на P4 НЕ подключается: DAC получает MCLK от генератора
 * NDK NZ2520SDA 49,152 МГц на самой DAC-плате.
 * Если вернётесь к варианту А (MCLK от P4) — раскомментируйте строку ниже
 * и верните .mclk в gpio_cfg. */
/* Разводка платы подтверждена схемой пользователя (19.11.2026):
 * BCK = GPIO46 (#35), LRCK/WS = GPIO47 (#37), DATA/SD0 = GPIO48 (#39).
 * MCLK на P4 не подключается — DAC тактируется локальным генератором. */
/* #define I2S_OUT_MCLK_PIN    GPIO_NUM_10 */
#define I2S_OUT_BCLK_PIN    GPIO_NUM_46
#define I2S_OUT_WS_PIN      GPIO_NUM_47
#define I2S_OUT_DOUT_PIN    GPIO_NUM_48

#define I2S_OUT_DEFAULT_FS  44100
#define ES_AI_FALLBACK_FS   48000   /* нативная частота fallback-тракта ES8311 (es_ai_codec.c) */

typedef struct {
    i2s_chan_handle_t tx;
    uint32_t fs;
    bool running;
    volatile bool paused;     /* пауза: i2s_out_write ждёт, DMA выдет тишину */
} i2s_out_ctx_t;

static i2s_out_ctx_t s_i2s = { .tx = NULL, .fs = 0, .running = false, .paused = false };

/* [P3-ROUTE] --- fallback-выход: ES8311, когда ES9039Q2M не найден -------- */
static volatile bool s_hifi_present = false;
static i2s_out_fallback_write_t s_fb_write = NULL;
static i2s_out_fallback_fs_t    s_fb_fs    = NULL;
static bool s_dop_warned = false;

void i2s_out_set_fallback(i2s_out_fallback_write_t wr, i2s_out_fallback_fs_t fs_cb)
{
    s_fb_write = wr;
    s_fb_fs = fs_cb;
    ESP_LOGI(TAG, "Fallback-выход зарегистрирован (ES8311)");
}

void i2s_out_hifi_present(bool present)
{
    if (s_hifi_present != present) {
        ESP_LOGI(TAG, "Маршрут вывода: %s", present ? "ES9039Q2M (Hi-Fi)" : "ES8311 (fallback)");
    }
    s_hifi_present = present;
}

bool i2s_out_hifi_present_state(void)
{
    return s_hifi_present;
}

esp_err_t i2s_out_init(void)
{
    if (s_i2s.tx != NULL) {
        return ESP_OK;   /* уже инициализирован */
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;             /* тишина при недогрузке DMA вместо шума */
    chan_cfg.dma_frame_num = 256;           /* компактные DMA-буферы: 2 КБ/дескриптор */
    chan_cfg.dma_desc_num  = 2;             /* 4 КБ на канал вместо дефолтных ~11,5 КБ */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_i2s.tx, NULL), TAG, "new channel");

    /* Слот 32 бит: подаём данные MSB-first — DAC принимает 16/24/32-битные
     * сэмплы в старших разрядах 32-битного слота (стандарт I²S).
     * DoP-поток (dsd_dec.c) идёт тем же форматом: 24-бит слово
     * [marker 0x05/0xFA | DSD_L/R | 0] сдвинуто на 8 влево — маркер
     * оказывается в битах 31..24, как того ждёт DoP-детектор ES9039. */
    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(I2S_OUT_DEFAULT_FS),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            /* mclk = I2S_GPIO_UNUSED: в варианте Б MCLK идёт от локального
             * генератора NDK NZ2520SDA 49,152 МГц, а не от P4 */
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_OUT_BCLK_PIN,
            .ws   = I2S_OUT_WS_PIN,
            .dout = I2S_OUT_DOUT_PIN,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };
    /* 64*FS — для 32-битных слотов. В ASYNC-режиме MCLK DAC'а локальный,
     * кратность MCLK/FS не требуется — ресемплирование внутри DAC */
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_i2s.tx, &std_cfg), TAG, "init std");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_i2s.tx), TAG, "enable");
    s_i2s.fs = I2S_OUT_DEFAULT_FS;
    s_i2s.running = true;
    ESP_LOGI(TAG, "I²S мастер запущен: FS=%lu, слоты 32 бит stereo, BCLK=64*FS "
             "(MCLK — от локального генератора 49,152 МГц)", (unsigned long)s_i2s.fs);
    return ESP_OK;
}

/* Пересборка BCLK/LRCK без пересоздания канала. MCLK не меняется — он всегда
 * 49,152 МГц от локального генератора; DAC ресемплирует сам (ASYNC).
 * Вызывается из decoder.c внутри колбэка es9039_switch_frequency() —
 * DAC в этот момент в mute. */
esp_err_t i2s_out_apply_fs(uint32_t fs)
{
    if (s_i2s.tx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (fs == s_i2s.fs) {
        return ESP_OK;
    }
    /* [P3-ROUTE] без Hi-Fi DAC частоту ведём на fallback (ES8311):
     * BCLK/LRCK I2S0 не пересобираем — DAC не подключён; фактическая
     * частота fallback-тракта — 48000 Гц (см. es_ai_codec.c) */
    if (!s_hifi_present && s_fb_fs != NULL) {
        esp_err_t fb_err = s_fb_fs(fs);
        s_i2s.fs = ES_AI_FALLBACK_FS;   /* фактическая частота вывода */
        return fb_err;
    }
    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(fs);
    /* MCLK-вывод не используется, mclk_multiple не важен */
    ESP_RETURN_ON_ERROR(i2s_channel_disable(s_i2s.tx), TAG, "disable");
    ESP_RETURN_ON_ERROR(i2s_channel_reconfig_std_clock(s_i2s.tx, &clk_cfg), TAG, "reconfig clock");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_i2s.tx), TAG, "enable");
    s_i2s.fs = fs;
    ESP_LOGI(TAG, "Частота I²S переключена: FS=%lu (MCLK DAC — локальный 49,152 МГц)",
             (unsigned long)fs);
    return ESP_OK;
}

/* Блокирующая запись PCM в DMA. Если декодер даёт данные быстрее, чем
 * воспроизводятся, — функция сама ждёт свободного места.
 * При паузе (i2s_out_set_paused(true)) запись не идёт: DMA досиграет свои
 * буферы и auto_clear даст тишину; декодер, стоящий в этой точке, ждёт —
 * для HTTP-потоков пауза реализуется через mute DAC, а не здесь. */
/* --- уровни для VU-метров: RMS по каналам (int32 stereo) ------------------ */

/* DoP: упаковка слова [маркер(8)][байт DSD(8)][0x00][0x00] (см. dsd_read_dop),
 * маркер меняется каждые 256 фреймов: ((frame_cnt / 256) & 1) ? 0xFA : 0x05.
 * Поэтому маркеры 0x05/0xFA ЧЕРЕДУЮТСЯ НЕ В СОСЕДНИХ СЛОВАХ, а между группами
 * по 256 фреймов — проверка чередования в соседних словах на реальном DoP
 * никогда не срабатывает, и уровни VU замирают на мусорной константе.
 * Критерий DoP: в каждом из первых четырёх слов старший байт 0x05/0xFA,
 * младшие 16 бит нули (в реальном PCM такое сочетание практически невозможно).
 * RMS по DoP-фреймам не считаем — уровни в UI погаснут по тайм-ауту 150 мс. */
/* [P2-5] Штатный метр i2s можно заглушить: мультиканальный DSD->PCM тракт
 * отдаёт уровни VU сам (в dsd_read_pcm, до нормировки даунмикса) — иначе
 * метр перебивал бы их постнормированным сигналом (~23% вместо ~40%). */

static volatile bool s_meter_en = true;      /* [P2-2 R4] пишется из чужой задачи */

void i2s_out_meter_enable(bool enabled)
{
    s_meter_en = enabled;
}

static bool is_dop_frames(const int32_t *pcm, size_t frames)
{
    if (frames < 4) return false;
    for (int i = 0; i < 4; i++) {
        uint8_t m = (uint8_t)(pcm[i] >> 24);
        if ((m != 0x05 && m != 0xFA) || (pcm[i] & 0x00FFFF)) return false;
    }
    return true;
}

/* [D3] Длина кольца RMS-интеграции: 7 блоков по 4096 сэмплов (фактический
 * фрейм FLAC, 92.9 мс) = 650 мс = 13.003 периода тона 20 Гц — окно гасит
 * рябь блокированного RMS (контрфакт vu_bench: без кольца OVER мигает на
 * 46% блоков тона 20 Гц полного масштаба). */
#define VU_RING_N 7

/* Вызывается из аудио-таска (i2s_out_write). 32-битные записи float из
 * таска в LVGL-таск атомарны на P4 — буферизации не требуется. */
static void vu_rms_compute(const int32_t *pcm, size_t bytes)
{
    size_t frames = bytes / (2 * sizeof(int32_t));
    if (frames == 0) return;
    if (is_dop_frames(pcm, frames)) return;   /* уровни спадут по тайм-ауту в UI */

    double sl = 0.0, sr = 0.0;
    for (size_t i = 0; i < frames; i++) {
        double l = (double)pcm[2 * i]     * (1.0 / 2147483648.0);
        double r = (double)pcm[2 * i + 1] * (1.0 / 2147483648.0);
        sl += l * l; sr += r * r;
    }
    /* [D3] Кольцо средних квадратов (интеграция по мощности, взвешенно по
     * числу фреймов — устойчиво к частичным блокам), наружу sqrt.
     * Гейт: до заполнения кольца уровни не отдаём — переходная рябь тона
     * 20 Гц зажигала OVER на первых блоках (до 0.733). Сброс по паузе:
     * зазор между вызовами > 250 мс. */
    {
        static double  s_sq[2][VU_RING_N];
        static size_t  s_fr[VU_RING_N];
        static int     s_n = 0, s_pos = 0;
        static bool    s_init = false;
        static TickType_t s_last = 0;

        TickType_t now = xTaskGetTickCount();
        if (!s_init || (now - s_last) > pdMS_TO_TICKS(250)) {
            s_n = 0; s_pos = 0; s_init = true;
        }
        s_last = now;

        s_sq[0][s_pos] = sl; s_sq[1][s_pos] = sr; s_fr[s_pos] = frames;
        if (s_n < VU_RING_N) s_n++;
        s_pos = (s_pos + 1) % VU_RING_N;
        if (s_n < VU_RING_N) return;   /* гейт заполнения кольца */

        double tsuml = 0.0, tsumr = 0.0, tfr = 0.0;
        for (int k = 0; k < VU_RING_N; k++) {
            tsuml += s_sq[0][k]; tsumr += s_sq[1][k];
            tfr   += (double)s_fr[k];
        }
        ui_vu_set_levels((float)sqrt(tsuml / tfr), (float)sqrt(tsumr / tfr));
    }
}

esp_err_t i2s_out_write(void *pcm, size_t bytes)
{
    if (s_i2s.tx == NULL && s_fb_write == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
	/* [P2-2 R1b] канал жив — только теперь кормим спектр и метр */
	spectrum_feed_pcm(pcm, bytes, s_i2s.fs);
	if (s_meter_en) vu_rms_compute((const int32_t *)pcm, bytes);
    while (s_i2s.paused) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (s_i2s.tx == NULL && s_fb_write == NULL) return ESP_ERR_INVALID_STATE;  /* [P2-2 R1] deinit во время паузы */
    }
    /* [P3-ROUTE] Hi-Fi DAC отсутствует — поток на ES8311 (fallback).
     * DoP/native DSD на ES8311 не воспроизводимы: маркер DoP в старшем
     * байте сыграл бы как PCM-шум — блок честно пропускаем. */
    if (!s_hifi_present && s_fb_write != NULL) {
        if (is_dop_frames((const int32_t *)pcm, bytes / (2 * sizeof(int32_t)))) {
            if (!s_dop_warned) {
                ESP_LOGW(TAG, "Fallback ES8311: DoP не поддерживается — блок пропущен");
                s_dop_warned = true;
            }
            return ESP_OK;
        }
        return s_fb_write(pcm, bytes);
    }
    size_t written = 0;
    ESP_RETURN_ON_ERROR(i2s_channel_write(s_i2s.tx, pcm, bytes, &written, -1), TAG, "write");
    return (written == bytes) ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

void i2s_out_set_paused(bool paused)
{
    s_i2s.paused = paused;
}

bool i2s_out_paused(void)
{
    return s_i2s.paused;
}

esp_err_t i2s_out_deinit(void)
{
    if (s_i2s.tx == NULL) {
        return ESP_OK;
    }
    if (s_i2s.running) {
        i2s_channel_disable(s_i2s.tx);
        s_i2s.running = false;
    }
    esp_err_t err = i2s_del_channel(s_i2s.tx);
    s_i2s.tx = NULL;
    s_i2s.fs = 0;
    return err;
}

uint32_t i2s_out_current_fs(void)
{
    return s_i2s.fs;
}
