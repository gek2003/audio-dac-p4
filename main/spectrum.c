#include <string.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "nvs.h"
// ... реализация рендера спектра - модуль спектроанализатора ...
#include "spectrum.h"
/* Геометрия (пиксели, попиксельно сверено под 720x1280):
 *   mono:   20 | 248 x (3+2) | 20   -> 1240 px = ровно 1280 - 40
 *   stereo: 20 | 122 x (3+2) | 32 | 122 x (3+2) | 10 -> по 610 px на канал
 */
#define SP_BAR_W       3
#define SP_GAP         2
#define SP_STEP        (SP_BAR_W + SP_GAP)
#define SP_MARGIN      20        /* левый отступ (mono и левый канал) */
#define SP_X_RCH       660       /* x правого канала в stereo (20 + 640) */
#define SP_V_MARGIN    6         /* поля сверху/снизу (запас под VU-метры) */
#define SP_TICK_MS     33        /* ~30 к/с — под частоту панели */
#define SP_PEAK_HOLD   0.4f      /* сек, пик стоит на месте */
#define SP_PEAK_FALL   45.0f     /* пикс/сек падения пика */
#define SP_BAR_FALL    2.4f      /* высот полосы/сек спад столбика */
#define SP_GAMMA       0.85f     /* <1 — приподнять мелкие уровни */
#define SP_MIN_LEVEL   0.004f
#define SP_MAX_H       720

/* Градиент: низ зелёный -> середина жёлтая -> верх красный */
static const int SP_C_GRN[3] = {   0, 200,   0};
static const int SP_C_YLW[3] = { 255, 214,   0};
static const int SP_C_RED[3] = { 255,  45,   0};
static const int SP_C_PEAK[3]= { 255,  96,  40};

typedef struct {
    lv_obj_t *cv;
    uint8_t  *buf;
    int w, h;
    int area_top, area_bot, pal_h;   /* рабочая зона столбиков */

    sp_mode_t mode;
    int nbands;                      /* полос на канал в текущем режиме */

    float lvl[2][SP_MAX_BANDS];      /* уровень столбика 0..1 */
    float pk [2][SP_MAX_BANDS];      /* пик 0..1 */
    float hold[2][SP_MAX_BANDS];     /* остаток времени удержания пика */

    int16_t last_top[2][SP_MAX_BANDS]; /* последняя отрисованная верхняя строка */
    int16_t last_pk [2][SP_MAX_BANDS]; /* последняя отрисованная строка пика */

    /* Обмен writer -> reader: seqlock-lite без блокирующих примитивов.
     * Writer (аудио-тракт, возможен ISR) пишет в неактивный слот и
     * атомарно публикует его; reader копирует активный слот с перепроверкой.
     * Ни критических секций, ни спинлоков — повторный вход невозможен. */
    float nv [2][2][SP_MAX_BANDS];   /* [слот][канал] — двойной буфер входа */
    volatile int seq[2];             /* 1 = в слот идёт запись, 0 = слот готов */
    volatile int wr_sel;             /* активный (опубликованный) слот */
    uint32_t updates;                /* счётчик публикаций */
    uint32_t seen;                   /* последняя обработанная публикация */

    float wrk[2][SP_MAX_BANDS];      /* снимок данных для читателя */

    uint16_t pal16[SP_MAX_H];
    uint32_t pal32[SP_MAX_H];
    uint16_t pk16, bg16;
    uint32_t pk32, bg32;
} sp_t;

static sp_t s;
static lv_timer_t *s_timer;      /* такт отображения; гасим при пересоздании */

void spectrum_teardown(void)
{
    if (s_timer != NULL) { lv_timer_del(s_timer); s_timer = NULL; }
    if (s.buf  != NULL) { heap_caps_free(s.buf);  s.buf = NULL; }
}

/* ---------- цвета ---------- */

static inline uint16_t rgb565(int r, int g, int b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static inline uint32_t xrgb32(int r, int g, int b)
{
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void build_palette(void)
{
    for (int y = 0; y < s.pal_h; y++) {
        float t = (s.pal_h > 1) ? (float)y / (s.pal_h - 1) : 0.0f;
        float r, g, b;
        if (t < 0.5f) {
            float k = t / 0.5f;
            r = SP_C_GRN[0] + (SP_C_YLW[0] - SP_C_GRN[0]) * k;
            g = SP_C_GRN[1] + (SP_C_YLW[1] - SP_C_GRN[1]) * k;
            b = SP_C_GRN[2] + (SP_C_YLW[2] - SP_C_GRN[2]) * k;
        } else {
            float k = (t - 0.5f) / 0.5f;
            r = SP_C_YLW[0] + (SP_C_RED[0] - SP_C_YLW[0]) * k;
            g = SP_C_YLW[1] + (SP_C_RED[1] - SP_C_YLW[1]) * k;
            b = SP_C_YLW[2] + (SP_C_RED[2] - SP_C_YLW[2]) * k;
        }
        s.pal16[y] = rgb565((int)r, (int)g, (int)b);
        s.pal32[y] = xrgb32((int)r, (int)g, (int)b);
    }
    s.pk16 = rgb565(SP_C_PEAK[0], SP_C_PEAK[1], SP_C_PEAK[2]);
    s.pk32 = xrgb32(SP_C_PEAK[0], SP_C_PEAK[1], SP_C_PEAK[2]);
    s.bg16 = 0; s.bg32 = 0;   /* фон: чёрный */
}

/* ---------- запись в буфер canvas ---------- */

static inline void put_px(int x, int y, uint16_t c16, uint32_t c32)
{
#if LV_COLOR_DEPTH == 16
    uint16_t v = c16;
#if defined(LV_COLOR_16_SWAP) && LV_COLOR_16_SWAP
    v = (uint16_t)((v >> 8) | (v << 8));
#endif
    ((uint16_t *)s.buf)[(size_t)y * s.w + x] = v;
#else
    ((uint32_t *)s.buf)[(size_t)y * s.w + x] = c32;
#endif
}

static inline int band_x(int ch, int i)
{
    int base = (s.mode == SP_MODE_STEREO && ch == 1) ? SP_X_RCH : SP_MARGIN;
    return base + i * SP_STEP;
}

static inline int top_of(float lvl)
{
    if (lvl <= SP_MIN_LEVEL) return s.area_bot + 1;      /* столбика нет */
    int ph = (int)(lvl * s.pal_h + 0.5f);
    if (ph < 2) ph = 2;                                  /* минимальная высота */
    return s.area_bot + 1 - ph;
}

static inline int pk_y_of(float p)
{
    if (p <= SP_MIN_LEVEL) return s.area_bot + 2;        /* пика нет */
    int py = s.area_bot + 1 - (int)(p * s.pal_h + 0.5f) - 2;
    if (py < s.area_top) py = s.area_top;
    return py;
}

/* Перерисовать стрип одного столбика в диапазоне строк [y0..y1] */
static void draw_rows(int ch, int i, int y0, int y1)
{
    if (y0 < s.area_top) y0 = s.area_top;
    if (y1 > s.area_bot) y1 = s.area_bot;
    if (y0 > y1) return;

    int x0 = band_x(ch, i);
    int top = s.last_top[ch][i];
    int pk  = s.last_pk[ch][i];

    for (int y = y0; y <= y1; y++) {
        uint16_t c16 = s.bg16; uint32_t c32 = s.bg32;
        if (y >= top) {
            int k = y - s.area_top;
            c16 = s.pal16[k]; c32 = s.pal32[k];
        }
        for (int x = x0; x < x0 + SP_BAR_W; x++) put_px(x, y, c16, c32);
    }
    if (pk < top) {                    /* пик над верхом столбика — 2 строки */
        for (int y = pk; y <= pk + 1; y++) {
            if (y < y0 || y > y1) continue;
            for (int x = x0; x < x0 + SP_BAR_W; x++) put_px(x, y, s.pk16, s.pk32);
        }
    }

    lv_area_t a = { .x1 = (int16_t)(x0 - 1), .y1 = (int16_t)y0,
                    .x2 = (int16_t)(x0 + SP_BAR_W), .y2 = (int16_t)y1 };
    lv_obj_invalidate_area(s.cv, &a);
}

static void fill_bg(void)
{
#if LV_COLOR_DEPTH == 16
    uint32_t pair = ((uint32_t)s.bg16 << 16) | s.bg16;
    uint32_t *p = (uint32_t *)s.buf;
    for (size_t k = 0; k < (size_t)s.w * s.h / 2; k++) p[k] = pair;
#else
    uint32_t *p = (uint32_t *)s.buf;
    for (size_t k = 0; k < (size_t)s.w * s.h; k++) p[k] = s.bg32;
#endif
}

static void reset_bands(void)
{
    for (int c = 0; c < 2; c++)
        for (int i = 0; i < SP_MAX_BANDS; i++) {
            s.lvl[c][i] = 0; s.pk[c][i] = 0; s.hold[c][i] = 0;
            s.last_top[c][i] = s.area_bot + 1;
            s.last_pk [c][i] = s.area_bot + 2;
        }
    s.seen = __atomic_load_n(&s.updates, __ATOMIC_RELAXED);
}

static void redraw_all(void)
{
    fill_bg();
    for (int c = 0; c < 2; c++) {
        int n = (s.mode == SP_MODE_MONO) ? (c == 0 ? SP_MONO_BANDS : 0)
                                         : SP_STEREO_BANDS;
        for (int i = 0; i < n; i++)
            draw_rows(c, i, s.area_top, s.area_bot);
    }
    lv_obj_invalidate(s.cv);
}

/* ---------- NVS ---------- */

static void mode_save(sp_mode_t m)
{
    nvs_handle_t h;
    if (nvs_open("spectrum", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "mode", (uint8_t)m);
        nvs_commit(h);
        nvs_close(h);
    }
}

static sp_mode_t mode_load(void)
{
    nvs_handle_t h; uint8_t m = SP_MODE_MONO;
    if (nvs_open("spectrum", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "mode", &m);
        nvs_close(h);
    }
    return (m == SP_MODE_STEREO) ? SP_MODE_STEREO : SP_MODE_MONO;
}

/* ---------- публичный API ---------- */

int spectrum_bands_per_channel(void)
{
    return (s.mode == SP_MODE_MONO) ? SP_MONO_BANDS : SP_STEREO_BANDS;
}

sp_mode_t spectrum_get_mode(void) { return s.mode; }

void spectrum_set_mode(sp_mode_t mode)
{
    if (mode == s.mode) return;
    s.mode = mode;
    s.nbands = (mode == SP_MODE_MONO) ? SP_MONO_BANDS : SP_STEREO_BANDS;
    reset_bands();
    redraw_all();
    mode_save(mode);
}

/* Публичная функция: вызывается из аудио-тракта (задача и/или ISR).
 * Никаких блокирующих примитивов: только атомарные операции и memcpy
 * в неактивный слот. Сигнатура сохранена — callers не меняются.
 * Предполагается один writer (аудио-тракт); при нескольких — гонка
 * выбора слота без порчи данных reader'а. Смена режима из LVGL и запись
 * могут на мгновение разойтись в числе полос — транзиент, не падение. */
void spectrum_update(const float *mono, const float *left, const float *right)
{
    int slot = 1 - s.wr_sel;                      /* пишем в неактивный слот */
    __atomic_store_n(&s.seq[slot], 1, __ATOMIC_RELAXED);      /* слот занят */

    int any = 0;
    if (s.mode == SP_MODE_MONO) {
        if (mono) {
            memcpy(s.nv[slot][0], mono, sizeof(float) * SP_MONO_BANDS);
            any = 1;
        }
    } else {
        if (left)  { memcpy(s.nv[slot][0], left,  sizeof(float) * SP_STEREO_BANDS); any = 1; }
        if (right) { memcpy(s.nv[slot][1], right, sizeof(float) * SP_STEREO_BANDS); any = 1; }
    }

    __atomic_store_n(&s.seq[slot], 0, __ATOMIC_RELEASE);      /* слот готов */
    if (!any) return;
    __atomic_store_n(&s.wr_sel, slot, __ATOMIC_RELEASE);      /* публикация */
    __atomic_add_fetch(&s.updates, 1, __ATOMIC_RELAXED);
}

/* ---------- такт отображения: баллистика + отрисовка ---------- */

static void tick_cb(lv_timer_t *t)
{
    (void)t;
    const float dt = SP_TICK_MS / 1000.0f;

    /* Снимок входных данных: seqlock-lite, без критических секций.
     * До 2 попыток; при неуспехе тик просто пропускается. */
    uint32_t upd = __atomic_load_n(&s.updates, __ATOMIC_RELAXED);
    int sel = __atomic_load_n(&s.wr_sel, __ATOMIC_RELAXED);
    int fresh = 0;
    for (int attempt = 0; attempt < 2 && !fresh; attempt++) {
        if (__atomic_load_n(&s.seq[sel], __ATOMIC_ACQUIRE) != 0) {
            sel = 1 - sel;                       /* writer ушёл в другой слот */
            continue;
        }
        for (int c = 0; c < 2; c++)
            memcpy(s.wrk[c], s.nv[sel][c], sizeof(float) * SP_MAX_BANDS);
        if (__atomic_load_n(&s.seq[sel], __ATOMIC_ACQUIRE) == 0) {
            fresh = (upd != s.seen);
            s.seen = upd;
        }
    }

    for (int c = 0; c < 2; c++) {
        int n = (s.mode == SP_MODE_MONO) ? (c == 0 ? SP_MONO_BANDS : 0)
                                         : SP_STEREO_BANDS;
        for (int i = 0; i < n; i++) {
            float nv = fresh ? s.wrk[c][i] : 0.0f;
            if (nv < 0) nv = 0;
            if (nv > 1) nv = 1;
            nv = powf(nv, SP_GAMMA);

            /* столбик: быстрый подъём, плавный спад */
            float cur = s.lvl[c][i];
            if (nv >= cur) cur = nv;
            else { cur -= dt * SP_BAR_FALL; if (cur < nv) cur = nv; }
            s.lvl[c][i] = cur;

            /* пик: мгновенно вверх, стоит SP_PEAK_HOLD, потом падает */
            float p = s.pk[c][i];
            if (cur >= p) { p = cur; s.hold[c][i] = SP_PEAK_HOLD; }
            else if (s.hold[c][i] > 0) s.hold[c][i] -= dt;
            else { p -= dt * SP_PEAK_FALL / s.pal_h; if (p < cur) p = cur; }
            s.pk[c][i] = p;

            int top = top_of(cur),    otop = s.last_top[c][i];
            int pk0 = pk_y_of(p),     opk  = s.last_pk[c][i];

            if (top == otop && pk0 == opk) continue;   /* пиксели не изменились */

            int y0 = otop < top ? otop : top;
            if (opk < y0) y0 = opk;
            if (pk0 < y0) y0 = pk0;
            int y1 = otop > top ? otop : top;
            if (opk > y1) y1 = opk;
            if (pk0 > y1) y1 = pk0;
            y1 += 1;

            s.last_top[c][i] = top;
            s.last_pk [c][i] = pk0;
            draw_rows(c, i, y0, y1);
        }
    }
}

/* ---------- тап: переключение режима ---------- */

static void tap_cb(lv_event_t *e)
{
    (void)e;
    spectrum_set_mode(s.mode == SP_MODE_MONO ? SP_MODE_STEREO : SP_MODE_MONO);
}

void spectrum_create(lv_obj_t *parent)
{
    lv_obj_update_layout(parent);
    s.w = lv_obj_get_content_width(parent);
    s.h = lv_obj_get_content_height(parent);
    if (s.w <= 0 || s.h <= 0) {
        lv_display_t *d = lv_display_get_default();
        s.w = lv_display_get_horizontal_resolution(d);
        s.h = lv_display_get_vertical_resolution(d);
    }
    lv_obj_set_style_pad_all(parent, 0, LV_PART_MAIN);
    lv_obj_set_scrollable(parent, false);

    /* повторное создание (смена языка -> ui_rebuild): гасим старый таймер
     * и освобождаем старый буфер — иначе таймер рисует в новый canvas,
     * а PSRAM утекает полный экран за каждый цикл */
    if (s_timer != NULL) { lv_timer_del(s_timer); s_timer = NULL; }
    if (s.buf != NULL) { heap_caps_free(s.buf); s.buf = NULL; }

    s.area_top = SP_V_MARGIN;
    s.area_bot = s.h - SP_V_MARGIN - 1;
    s.pal_h    = s.area_bot - s.area_top + 1;
    build_palette();

    size_t bpp = (LV_COLOR_DEPTH == 16) ? 2 : 4;
    s.buf = heap_caps_calloc(1, (size_t)s.w * s.h * bpp,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s.buf == NULL) {
        ESP_LOGE("spectrum", "no memory for canvas (%d bytes)",
                 (int)((size_t)s.w * s.h * bpp));
        return;
    }

    s.cv = lv_canvas_create(parent);
    lv_canvas_set_buffer(s.cv, s.buf, s.w, s.h,
                         (LV_COLOR_DEPTH == 16) ? LV_COLOR_FORMAT_RGB565
                                                : LV_COLOR_FORMAT_XRGB8888);
    lv_obj_set_pos(s.cv, 0, 0);
    lv_obj_set_clickable(s.cv, true);
    lv_obj_add_event_cb(s.cv, tap_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s.cv, LV_OBJ_FLAG_EVENT_BUBBLE); /* тап будит кнопку «Домой» */

    s.mode = mode_load();
    s.nbands = (s.mode == SP_MODE_MONO) ? SP_MONO_BANDS : SP_STEREO_BANDS;
    reset_bands();
    redraw_all();

    s_timer = lv_timer_create(tick_cb, SP_TICK_MS, NULL);
}

/* ---------- лог-раскладка FFT по полосам ---------- */

void spectrum_log_bands(const float *mag, int n_fft, int fs_hz,
                        float *out, int n_bands)
{
    const float fmin = 16.0f, fmax = 16000.0f;
    const float ratio = fmax / fmin;
    int half = n_fft / 2;

    for (int b = 0; b < n_bands; b++) {
        float f_lo = fmin * powf(ratio, (float)b / n_bands);
        float f_hi = fmin * powf(ratio, (float)(b + 1) / n_bands);
        int i0 = (int)(f_lo * n_fft / fs_hz);
        int i1 = (int)(f_hi * n_fft / fs_hz + 0.999f);
        if (i1 <= i0) i1 = i0 + 1;
        if (i0 < 1) i0 = 1;
        if (i1 > half - 1) i1 = half - 1;
        float m = 0.0f;
        for (int k = i0; k <= i1; k++)
            if (mag[k] > m) m = mag[k];
        out[b] = m;
    }
}
