/* ============================================================================
 *  vu_dsd.c — [P2-6] интегратор VU на сырых DSD-байтах
 *  v3.12-p4i (05.12.2026): mono-фикс (R-канал при s_ch==1 не кормится, уровень зеркалируется)
 *
 *  Однобитный DSD не даёт RMS по определению (квадрат бита всегда 1),
 *  осмысленный уровень даёт только фильтрация. Отсюда каскад двух боккаров:
 *
 *    1) окно W = dsd_rate/44100 байт на канал (64/128/256/512 на DSD64..512):
 *       сумма ±1 на бит = 2*popcount(b) - 8 (LUT 256) -> оценка амплитуды
 *       x = сумма/(W*8), O(1) на байт (~6 оп., без умножений);
 *    2) кольцо квадратов x^2 (RMS) длиной ~46 мс (динамическое, malloc в
 *       vu_dsd_init — период 20 Гц), гейт заполнения — как в [D3b].
 *
 *  Эмиссия — тротлингом ~30 Гц по счётчику байтов (интервал = 33 мс *
 *  (rate/8)). ui_vu_set_levels() получает СЫРЫЕ RMS; VU_GAIN 3.0 и
 *  OVER-порог 0.710 живут в vu.c и здесь не трогаются.
 *
 *  Сброс по паузе — vu_dsd_pause() из dsd_close(): кольцо пустеет, гейт
 *  взводится заново, OVER на паузах не мигает, UI гаснет по тайм-ауту.
 *
 *  DST: байты приходят в dsd_read_dop() уже декодированными — замер после
 *  декода фрейма, до упаковки, дополнительного пути не нужно.
 * ============================================================================
 */

#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "esp_log.h"
#include "vu_dsd.h"

extern void ui_vu_set_levels(float left, float right);

#define TAG "vu_dsd"   /* макрос, не переменная: ESP_LOG* конкатенирует тег со строкой формата */

#define VU_DSD_EMIT_MS 33u   /* тротлинг эмиссии ~30 Гц */
#define VU_DSD_WIN_MIN 8u    /* защита от странных ставок */
#define VU_DSD_WIN_MAX 4096u
#define VU_DSD_RING_MS 46u   /* окно RMS: период 20 Гц */
#define VU_DSD_RING_MIN 64u
#define VU_DSD_RING_MAX 8192u

static uint8_t  s_pop[256];
static uint32_t s_rate, s_win, s_emit_step, s_emit_cnt;
static uint8_t  s_ch;
static int32_t  s_acc[2];          /* сумма ±1 бит в окне 1 */
static uint32_t s_n[2];            /* байтов в текущем окне 1 */
static float   *s_ring;            /* [s_n2][2] квадраты x */
static uint32_t s_n2;
static float    s_sums[2];
static uint32_t s_pos, s_fill;
static bool     s_gate_done;
static float    s_lvl[2];
static bool     s_active;

void vu_dsd_init(uint32_t dsd_rate, uint8_t channels)
{
    if (s_ring != NULL) { free(s_ring); s_ring = NULL; }
    s_lvl[0] = s_lvl[1] = 0.0f;
    s_acc[0] = s_acc[1] = 0;
    s_n[0] = s_n[1] = 0;
    s_sums[0] = s_sums[1] = 0.0f;
    s_pos = 0; s_fill = 0; s_gate_done = false;
    s_emit_cnt = 0;
    s_rate = 0; s_win = 0; s_emit_step = 1; s_n2 = 0; s_ch = 0;

    for (int i = 0; i < 256; i++) {          /* LUT popcount — без ветвлений */
        int v = i, c = 0;
        while (v) { c += v & 1; v >>= 1; }
        s_pop[i] = (uint8_t)c;
    }

    if (channels == 0 || channels > 2 || dsd_rate < 44100) {
        s_active = false;
        ESP_LOGW(TAG, "P2-6: VU-DSD не активен (ch=%u rate=%lu)",
                 channels, (unsigned long)dsd_rate);
        return;
    }
    s_active = true;
    s_rate = dsd_rate;
    s_ch = channels;

    /* окно 1: W = dsd_rate/44100 байт (64..512 на DSD64..512) */
    s_win = dsd_rate / 44100u;
    if (s_win < VU_DSD_WIN_MIN) s_win = VU_DSD_WIN_MIN;
    if (s_win > VU_DSD_WIN_MAX) s_win = VU_DSD_WIN_MAX;

    /* пар/с = dsd_rate/8: feed_pair() зовётся по интерливнутой байт-паре,
       поэтому на канал в сумме уходит rate/8 пар (не rate/8/ch) */
    uint32_t bps = dsd_rate / 8u;
    s_emit_step = (bps * VU_DSD_EMIT_MS) / 1000u;
    if (s_emit_step == 0) s_emit_step = 1;

    /* кольцо RMS: ~46 мс; окно 1 = W байт/канал */
    uint32_t n2 = (bps * VU_DSD_RING_MS / 1000u) / s_win;
    if (n2 < VU_DSD_RING_MIN) n2 = VU_DSD_RING_MIN;
    if (n2 > VU_DSD_RING_MAX) n2 = VU_DSD_RING_MAX;
    s_n2 = n2;
    s_ring = malloc((size_t)s_n2 * 2u * sizeof(float));
    if (s_ring == NULL) {
        s_n2 = 0; s_active = false;
        ESP_LOGE(TAG, "P2-6: нет памяти под кольцо RMS (%u окон)", n2);
        return;
    }
    memset(s_ring, 0, (size_t)s_n2 * 2u * sizeof(float));

    ESP_LOGI(TAG, "P2-6: VU-DSD: rate=%lu ch=%u win1=%u Б кольцо=%u (~%u мс) эмиссия каждые %u Б",
             (unsigned long)dsd_rate, channels, s_win, s_n2,
             (unsigned)(((uint64_t)s_n2 * s_win * 1000u) / bps), s_emit_step);
}

static inline void push_ch(int c, uint8_t b)
{
    s_acc[c] += (int32_t)(2u * s_pop[b]) - 8;
    if (++s_n[c] < s_win) return;
    s_n[c] = 0;

    float x = (float)s_acc[c] / (float)(s_win * 8u);   /* плотность*2-1 */
    s_acc[c] = 0;

    float sq = x * x;
    float *slot = &s_ring[(size_t)s_pos * 2u];
    s_sums[c] += sq - slot[c];
    slot[c] = sq;
    if (c == s_ch - 1) s_pos = (s_pos + 1u) % s_n2;

    if (c == s_ch - 1) {                           /* окна всех каналов закрылись — один шаг fill */
        if (s_fill < s_n2) {
            s_fill++;
            if (s_fill >= s_n2) s_gate_done = true;   /* гейт заполнения */
        }
    }
    s_lvl[c] = sqrtf(s_sums[c] / (float)s_n2);    /* текущий RMS (сырой) */
    if (s_ch == 1) s_lvl[1] = s_lvl[0];           /* mono-фикс p4i: R-уровень зеркалим с L */
}

void vu_dsd_feed_pair(uint8_t left, uint8_t right)
{
    if (!s_active || s_ring == NULL) return;

    push_ch(0, left);
    if (s_ch > 1) push_ch(1, right);   /* mono-фикс p4i: при s_ch==1 R-канал не кормится */

    if (++s_emit_cnt >= s_emit_step) {
        s_emit_cnt = 0;
        if (s_gate_done) ui_vu_set_levels(s_lvl[0], s_lvl[1]);
    }
}

void vu_dsd_pause(void)
{
    s_acc[0] = s_acc[1] = 0;
    s_n[0] = s_n[1] = 0;
    if (s_ring != NULL)
        memset(s_ring, 0, (size_t)s_n2 * 2u * sizeof(float));
    s_sums[0] = s_sums[1] = 0.0f;
    s_pos = 0; s_fill = 0; s_gate_done = false;
    s_lvl[0] = s_lvl[1] = 0.0f;
}

float vu_dsd_level_left(void)  { return s_lvl[0]; }
float vu_dsd_level_right(void) { return s_lvl[1]; }
bool  vu_dsd_active(void)      { return s_active; }
