/*
 * vu_meter.c — Analog VU Meters (LVGL 9.6)
 * Embedded PNG resources:
 *   - main/assets/vu_scale_583x270.png   (Accuphase A-48S dark peak power meter, 524x270)
 *   - main/assets/douk_scale_524x270.png (Douk Audio Special warm amber meter, 524x270)
 */

#include "vu_meter.h"
#include "esp_log.h"
#include "nvs.h"
#include <math.h>
#include <string.h>

static const char *TAG = "vu_meter";

extern const uint8_t vu_scale_png_start[]   asm("_binary_vu_scale_583x270_png_start");
extern const uint8_t vu_scale_png_end[]     asm("_binary_vu_scale_583x270_png_end");

extern const uint8_t douk_scale_png_start[] asm("_binary_douk_scale_524x270_png_start");
extern const uint8_t douk_scale_png_end[]   asm("_binary_douk_scale_524x270_png_end");

static lv_image_dsc_t s_accu_scale_dsc;
static lv_image_dsc_t s_douk_scale_dsc;
static bool           s_scales_inited = false;
static lv_obj_t      *s_bound_parent  = NULL;

static void vu_scale_imgs_init(void)
{
    if (s_scales_inited) return;

    memset(&s_accu_scale_dsc, 0, sizeof(s_accu_scale_dsc));
    s_accu_scale_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_accu_scale_dsc.header.cf     = LV_COLOR_FORMAT_RAW;
    s_accu_scale_dsc.header.flags  = 0;
    s_accu_scale_dsc.header.w      = 524;
    s_accu_scale_dsc.header.h      = 270;
    s_accu_scale_dsc.header.stride = 0;
    s_accu_scale_dsc.data_size     = (uint32_t)(vu_scale_png_end - vu_scale_png_start);
    s_accu_scale_dsc.data          = vu_scale_png_start;

    memset(&s_douk_scale_dsc, 0, sizeof(s_douk_scale_dsc));
    s_douk_scale_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_douk_scale_dsc.header.cf     = LV_COLOR_FORMAT_RAW;
    s_douk_scale_dsc.header.flags  = 0;
    s_douk_scale_dsc.header.w      = 524;
    s_douk_scale_dsc.header.h      = 270;
    s_douk_scale_dsc.header.stride = 0;
    s_douk_scale_dsc.data_size     = (uint32_t)(douk_scale_png_end - douk_scale_png_start);
    s_douk_scale_dsc.data          = douk_scale_png_start;

    s_scales_inited = true;
    ESP_LOGI(TAG, "VU scales inited: accu=%u bytes, douk=%u bytes",
             (unsigned)(vu_scale_png_end - vu_scale_png_start),
             (unsigned)(douk_scale_png_end - douk_scale_png_start));
}

#define VU_ASSET_W          524.0f
#define VU_ASSET_H          270.0f

/* Style A: Accuphase A-48S calibration (524 x 270) */
#define ACCU_X0_ASSET       95.7f
#define ACCU_X1_ASSET       430.4f
#define ACCU_BAR_ASSET_Y    128.2f
#define ACCU_BAR_TOP_Y      124.5f
#define ACCU_BAR_BOT_Y      132.1f
#define ACCU_TIP_TOP_Y      116.6f
#define ACCU_PIVOT_X        269.9f
#define ACCU_PIVOT_Y        280.8f
#define ACCU_TAIL_Y         232.2f

/* Style B: Douk Audio Special calibration (524 x 270) */
#define DOUK_PIVOT_X        261.1f
#define DOUK_PIVOT_Y        298.1f
#define DOUK_ARC_CX         261.1f
#define DOUK_ARC_CY         589.6f
#define DOUK_ARC_R          493.1f
#define DOUK_TIP_R          506.0f
#define DOUK_TAIL_Y         202.0f
#define DOUK_ANG_MIN_DEG   -42.5f
#define DOUK_ANG_MAX_DEG    42.5f

#define VU_CENTER_GAP_PX    30
#define VU_NEEDLE_W         5
#define DOUK_NEEDLE_W       6   /* 2x thicker needle for Douk Audio style */

#define VU_NVS_NS           "vu_cfg"
#define VU_NVS_KEY_THEME    "theme"

static vu_theme_t s_theme = (vu_theme_t)0;

typedef struct {
    lv_color_t frame_bg;
    lv_color_t frame_border;
    lv_color_t needle_norm;
    lv_color_t needle_over;
    bool       is_douk;
} vu_palette_t;

static const vu_palette_t s_palettes[VU_THEME_COUNT] = {
    [0] = { /* Accuphase A-48S */
        .frame_bg     = LV_COLOR_MAKE(0x12, 0x12, 0x12),
        .frame_border = LV_COLOR_MAKE(0x12, 0x12, 0x12),
        .needle_norm  = LV_COLOR_MAKE(0xFF, 0xF4, 0xDC),
        .needle_over  = LV_COLOR_MAKE(0xFF, 0x26, 0x20),
        .is_douk      = false,
    },
    [1] = { /* Douk Audio Special (distinct recessed metallic-charcoal bezel) */
        .frame_bg     = LV_COLOR_MAKE(0x28, 0x28, 0x26),
        .frame_border = LV_COLOR_MAKE(0x76, 0x76, 0x72),
        .needle_norm  = LV_COLOR_MAKE(0x26, 0x24, 0x20),
        .needle_over  = LV_COLOR_MAKE(0xDC, 0x28, 0x18),
        .is_douk      = true,
    },
    [2] = { /* Douk Audio Special (mapped for 2-state 0<->2 UI toggles) */
        .frame_bg     = LV_COLOR_MAKE(0x28, 0x28, 0x26),
        .frame_border = LV_COLOR_MAKE(0x76, 0x76, 0x72),
        .needle_norm  = LV_COLOR_MAKE(0x26, 0x24, 0x20),
        .needle_over  = LV_COLOR_MAKE(0xDC, 0x28, 0x18),
        .is_douk      = true,
    },
};

typedef struct {
    bool        in_use;
    lv_obj_t   *frame;
    lv_obj_t   *img;
    lv_timer_t *blink_timer;
    lv_timer_t *vib_timer;
    int32_t     w;
    int32_t     h;
    float       angle_deg;
    bool        alarm;
    bool        overload;
    bool        blink_phase;
    int         blink_ticks;
    int         vib_step;
    float       vib_base_angle;
    int         slot;
} vu_dial_ctx_t;

static vu_dial_ctx_t s_dial_pool[2];

static vu_dial_ctx_t *find_dial_ctx(lv_obj_t *obj)
{
    if (!obj) return NULL;
    for (int i = 0; i < 2; i++) {
        if (!s_dial_pool[i].in_use) continue;
        if (s_dial_pool[i].frame == obj || s_dial_pool[i].img == obj) {
            return &s_dial_pool[i];
        }
    }
    return NULL;
}

static void stop_dial_timers(vu_dial_ctx_t *d)
{
    if (!d) return;
    if (d->blink_timer) {
        lv_timer_delete(d->blink_timer);
        d->blink_timer = NULL;
    }
    if (d->vib_timer) {
        lv_timer_delete(d->vib_timer);
        d->vib_timer = NULL;
    }
}

void vu_theme_load_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(VU_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, VU_NVS_KEY_THEME, &v) == ESP_OK && v < VU_THEME_COUNT) {
            s_theme = (vu_theme_t)v;
            ESP_LOGI(TAG, "theme restored from NVS: %d", (int)v);
        } else {
            ESP_LOGW(TAG, "no/bad NVS value (v=%u), using default 0", v);
        }
        nvs_close(h);
    } else {
        ESP_LOGI(TAG, "no NVS namespace yet, using default theme 0");
    }
}

static void vu_theme_save_nvs(vu_theme_t theme)
{
    nvs_handle_t h;
    if (nvs_open(VU_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, VU_NVS_KEY_THEME, (uint8_t)theme);
        nvs_commit(h);
        nvs_close(h);
    }
}

vu_theme_t vu_get_theme(void)
{
    return s_theme;
}

static void compute_accu_needle(const vu_dial_ctx_t *d,
                                float *x_tail, float *y_tail,
                                float *x_bar_bot, float *y_bar_bot,
                                float *x_bar_top, float *y_bar_top,
                                float *x_tip, float *y_tip)
{
    float sx = (float)d->w / VU_ASSET_W;
    float sy = (float)d->h / VU_ASSET_H;

    float t = (d->angle_deg - (-33.0f)) / 66.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;

    float x_bar_asset = ACCU_X0_ASSET + t * (ACCU_X1_ASSET - ACCU_X0_ASSET);
    float px = ACCU_PIVOT_X * sx;
    float py = ACCU_PIVOT_Y * sy;
    float bx = x_bar_asset * sx;
    float by = ACCU_BAR_ASSET_Y * sy;

    float dy_ref = by - py;
    if (fabsf(dy_ref) < 1e-3f) dy_ref = -1.0f;
    float slope = (bx - px) / dy_ref;

    *y_tail    = ACCU_TAIL_Y * sy;
    *y_bar_bot = ACCU_BAR_BOT_Y * sy;
    *y_bar_top = ACCU_BAR_TOP_Y * sy;
    *y_tip     = ACCU_TIP_TOP_Y * sy;

    *x_tail    = px + slope * (*y_tail    - py);
    *x_bar_bot = px + slope * (*y_bar_bot - py);
    *x_bar_top = px + slope * (*y_bar_top - py);
    *x_tip     = px + slope * (*y_tip     - py);
}

static void compute_douk_needle(const vu_dial_ctx_t *d,
                                float *x_tail, float *y_tail,
                                float *x_tip, float *y_tip)
{
    float sx = (float)d->w / VU_ASSET_W;
    float sy = (float)d->h / VU_ASSET_H;

    float t = (d->angle_deg - (-33.0f)) / 66.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;

    float sweep_deg = DOUK_ANG_MIN_DEG + t * (DOUK_ANG_MAX_DEG - DOUK_ANG_MIN_DEG);
    float rad = sweep_deg * (float)M_PI / 180.0f;
    float sin_a = sinf(rad);
    float cos_a = cosf(rad);

    float dx0 = DOUK_PIVOT_X - DOUK_ARC_CX;
    float dy0 = DOUK_PIVOT_Y - DOUK_ARC_CY;
    float b = 2.0f * (dx0 * sin_a - dy0 * cos_a);
    float c = dx0 * dx0 + dy0 * dy0 - DOUK_TIP_R * DOUK_TIP_R;
    float disc = b * b - 4.0f * c;
    float L_tip = (disc > 0.0f) ? ((-b + sqrtf(disc)) * 0.5f) : 195.0f;

    float tip_ax = DOUK_PIVOT_X + L_tip * sin_a;
    float tip_ay = DOUK_PIVOT_Y - L_tip * cos_a;

    float tail_ay = DOUK_TAIL_Y;
    float L_tail = (DOUK_PIVOT_Y - tail_ay) / fmaxf(0.2f, cos_a);
    float tail_ax = DOUK_PIVOT_X + L_tail * sin_a;

    *x_tail = tail_ax * sx;
    *y_tail = tail_ay * sy;
    *x_tip  = tip_ax  * sx;
    *y_tip  = tip_ay  * sy;
}

static void frame_draw_post_cb(lv_event_t *e)
{
    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_event_get_user_data(e);
    if (!d || !d->in_use || !d->frame || !lv_obj_is_valid(d->frame)) return;

    lv_layer_t *layer = lv_event_get_layer(e);
    if (!layer) return;

    lv_area_t coords;
    lv_obj_get_coords(d->frame, &coords);
    float ox = (float)coords.x1;
    float oy = (float)coords.y1;

    const vu_palette_t *pal = &s_palettes[(int)s_theme % VU_THEME_COUNT];
    bool is_red = d->alarm || (d->overload && d->blink_phase);
    lv_color_t body_col = is_red ? pal->needle_over : pal->needle_norm;

    if (pal->is_douk) {
        float xt, yt, xtip, ytip;
        compute_douk_needle(d, &xt, &yt, &xtip, &ytip);

        /* Warm shadow under 2x thicker Douk Audio needle */
        lv_draw_line_dsc_t sh_dsc;
        lv_draw_line_dsc_init(&sh_dsc);
        sh_dsc.color       = lv_color_make(0x7A, 0x4C, 0x06);
        sh_dsc.opa         = LV_OPA_50;
        sh_dsc.width       = DOUK_NEEDLE_W + 2;
        sh_dsc.round_start = 1;
        sh_dsc.round_end   = 1;
        sh_dsc.p1.x        = ox + xt + 2.5f;
        sh_dsc.p1.y        = oy + yt + 2.0f;
        sh_dsc.p2.x        = ox + xtip + 2.5f;
        sh_dsc.p2.y        = oy + ytip + 2.0f;
        lv_draw_line(layer, &sh_dsc);

        /* 2x thicker Douk Audio needle */
        lv_draw_line_dsc_t dsc;
        lv_draw_line_dsc_init(&dsc);
        dsc.color       = body_col;
        dsc.width       = DOUK_NEEDLE_W;
        dsc.round_start = 1;
        dsc.round_end   = 1;
        dsc.p1.x        = ox + xt;
        dsc.p1.y        = oy + yt;
        dsc.p2.x        = ox + xtip;
        dsc.p2.y        = oy + ytip;
        lv_draw_line(layer, &dsc);
    } else {
        float xt, yt, xbb, ybb, xbt, ybt, xtip, ytip;
        compute_accu_needle(d, &xt, &yt, &xbb, &ybb, &xbt, &ybt, &xtip, &ytip);

        lv_draw_line_dsc_t dsc;
        lv_draw_line_dsc_init(&dsc);
        dsc.color       = body_col;
        dsc.width       = VU_NEEDLE_W;
        dsc.round_start = 1;
        dsc.round_end   = 0;
        dsc.p1.x        = ox + xt;
        dsc.p1.y        = oy + yt;
        dsc.p2.x        = ox + xbb;
        dsc.p2.y        = oy + ybb;
        lv_draw_line(layer, &dsc);

        lv_draw_line_dsc_t tip_dsc;
        lv_draw_line_dsc_init(&tip_dsc);
        tip_dsc.color       = lv_color_make(0x00, 0x00, 0x00);
        tip_dsc.width       = VU_NEEDLE_W;
        tip_dsc.round_start = 0;
        tip_dsc.round_end   = 0;
        tip_dsc.p1.x        = ox + xbb;
        tip_dsc.p1.y        = oy + ybb;
        tip_dsc.p2.x        = ox + xbt;
        tip_dsc.p2.y        = oy + ybt;
        lv_draw_line(layer, &tip_dsc);

        lv_draw_line_dsc_t upper_dsc;
        lv_draw_line_dsc_init(&upper_dsc);
        upper_dsc.color       = body_col;
        upper_dsc.width       = (VU_NEEDLE_W > 2) ? (VU_NEEDLE_W - 1) : VU_NEEDLE_W;
        upper_dsc.round_start = 0;
        upper_dsc.round_end   = 0;
        upper_dsc.p1.x        = ox + xbt;
        upper_dsc.p1.y        = oy + ybt;
        upper_dsc.p2.x        = ox + xtip;
        upper_dsc.p2.y        = oy + ytip;
        lv_draw_line(layer, &upper_dsc);
    }
}

static void dial_deleted_cb(lv_event_t *e)
{
    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_event_get_user_data(e);
    if (!d) return;
    stop_dial_timers(d);
    d->frame = NULL;
    d->img = NULL;
    d->in_use = false;
}

static void apply_dial_theme_visuals(vu_dial_ctx_t *d)
{
    if (!d || !d->in_use || !d->frame || !lv_obj_is_valid(d->frame)) return;
    const vu_palette_t *pal = &s_palettes[(int)s_theme % VU_THEME_COUNT];

    lv_obj_set_style_bg_color(d->frame, pal->frame_bg, 0);
    if (pal->is_douk) {
        lv_obj_set_style_border_width(d->frame, 2, 0);
        lv_obj_set_style_border_color(d->frame, pal->frame_border, 0);
        if (d->img && lv_obj_is_valid(d->img)) {
            lv_image_set_src(d->img, &s_douk_scale_dsc);
            lv_obj_invalidate(d->img);
        }
    } else {
        lv_obj_set_style_border_width(d->frame, 0, 0);
        if (d->img && lv_obj_is_valid(d->img)) {
            lv_image_set_src(d->img, &s_accu_scale_dsc);
            lv_obj_invalidate(d->img);
        }
    }
    lv_obj_invalidate(d->frame);
}

static void vu_toggle_style_cb(lv_event_t *e)
{
    (void)e;
    bool cur_is_douk = s_palettes[(int)s_theme % VU_THEME_COUNT].is_douk;
    vu_theme_t next_theme = cur_is_douk ? (vu_theme_t)0 : (vu_theme_t)1;
    vu_set_theme(next_theme);
}

lv_obj_t *create_vintage_vu_dial(lv_obj_t *parent, const char *ch_label,
                                 int32_t x, int32_t y, int32_t w, int32_t h)
{
    vu_scale_imgs_init();

    if (s_dial_pool[0].in_use && (!s_dial_pool[0].frame || !lv_obj_is_valid(s_dial_pool[0].frame) ||
        lv_obj_get_parent(s_dial_pool[0].frame) != parent)) {
        stop_dial_timers(&s_dial_pool[0]);
        memset(&s_dial_pool[0], 0, sizeof(s_dial_pool[0]));
        stop_dial_timers(&s_dial_pool[1]);
        memset(&s_dial_pool[1], 0, sizeof(s_dial_pool[1]));
    }

    int slot = (!s_dial_pool[0].in_use) ? 0 : 1;
    if (ch_label && (ch_label[0] == 'R' || ch_label[0] == 'r')) {
        slot = 1;
    }

    vu_dial_ctx_t *d = &s_dial_pool[slot];
    stop_dial_timers(d);
    memset(d, 0, sizeof(*d));
    d->in_use = true;
    d->slot = slot;

    lv_obj_update_layout(parent);

    /* Also make the entire parent container outside the dials clickable so tapping anywhere toggles style */
    if (parent && s_bound_parent != parent) {
        s_bound_parent = parent;
        lv_obj_set_clickable(parent, true);
        lv_obj_add_event_cb(parent, vu_toggle_style_cb, LV_EVENT_CLICKED, NULL);
    }

    int32_t scr_w = 720;
    lv_disp_t *disp = lv_disp_get_default();
    if (disp) {
        int32_t dw = lv_disp_get_hor_res(disp);
        if (dw > 0) scr_w = dw;
    }

    int32_t ph = lv_obj_get_content_height(parent);
    if (ph <= 0) ph = (h > 0) ? h : 320;

    lv_obj_set_style_pad_left(parent, 0, 0);
    lv_obj_set_style_pad_right(parent, 0, 0);

    int32_t gap_px = (scr_w * VU_CENTER_GAP_PX) / 720;
    if (gap_px < 20) gap_px = 20;
    if (gap_px > 40) gap_px = 40;

    int32_t dial_w = (scr_w - gap_px) / 2;
    if (dial_w < 120) dial_w = 120;

    int32_t dial_h = (int32_t)roundf((float)dial_w * (VU_ASSET_H / VU_ASSET_W));
    int32_t max_h = ph - 6;
    if (max_h > 80 && dial_h > max_h) {
        dial_h = max_h;
        dial_w = (int32_t)roundf((float)dial_h * (VU_ASSET_W / VU_ASSET_H));
    }

    int32_t dial_y = (ph - dial_h) / 2;
    if (dial_y < 0) dial_y = 0;

    int32_t dial_x = (slot == 0) ? 0 : (scr_w - dial_w);

    d->w = dial_w;
    d->h = dial_h;
    d->angle_deg = -33.0f;

    d->frame = lv_obj_create(parent);
    lv_obj_remove_style_all(d->frame);
    lv_obj_set_ignore_layout(d->frame, true);
    lv_obj_set_pos(d->frame, dial_x, dial_y);
    lv_obj_set_size(d->frame, dial_w, dial_h);
    lv_obj_set_style_bg_opa(d->frame, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(d->frame, 0, 0);
    lv_obj_set_scrollable(d->frame, false);
    lv_obj_set_clickable(d->frame, true);
    lv_obj_add_event_cb(d->frame, vu_toggle_style_cb, LV_EVENT_CLICKED, d);
    lv_obj_add_event_cb(d->frame, frame_draw_post_cb, LV_EVENT_DRAW_POST_END, d);
    lv_obj_add_event_cb(d->frame, dial_deleted_cb, LV_EVENT_DELETE, d);

    d->img = lv_image_create(d->frame);
    lv_image_set_inner_align(d->img, LV_IMAGE_ALIGN_TOP_LEFT);
    lv_image_set_pivot(d->img, 0, 0);
    uint32_t scale_256 = (uint32_t)roundf(((float)dial_w * 256.0f) / VU_ASSET_W);
    lv_image_set_scale(d->img, scale_256);
    lv_obj_set_pos(d->img, 0, 0);
    lv_obj_set_size(d->img, dial_w, dial_h);
    lv_obj_set_event_bubble(d->img, true);

    apply_dial_theme_visuals(d);

    (void)x;
    (void)y;
    (void)w;

    return d->frame;
}

void set_vintage_needle_angle(lv_obj_t *dial, float angle_deg)
{
    vu_dial_ctx_t *d = find_dial_ctx(dial);
    if (!d || !d->in_use || !d->frame || !lv_obj_is_valid(d->frame)) return;
    if (angle_deg < -33.0f) angle_deg = -33.0f;
    if (angle_deg >  33.0f) angle_deg =  33.0f;

    if (fabsf(angle_deg - d->angle_deg) < 0.05f) return;
    d->angle_deg = angle_deg;
    lv_obj_invalidate(d->frame);
}

void needle_set_alarm_color(lv_obj_t *obj, bool alarm)
{
    vu_dial_ctx_t *d = find_dial_ctx(obj);
    if (!d || !d->in_use || !d->frame || !lv_obj_is_valid(d->frame)) return;
    if (d->alarm == alarm) return;
    d->alarm = alarm;
    lv_obj_invalidate(d->frame);
}

static void blink_timer_cb(lv_timer_t *t)
{
    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_timer_get_user_data(t);
    if (!d || !d->in_use) return;
    d->blink_phase = !d->blink_phase;
    d->blink_ticks++;
    if (d->blink_ticks >= 4) {
        d->overload = false;
        d->blink_phase = false;
        lv_timer_delete(d->blink_timer);
        d->blink_timer = NULL;
    }
    if (d->frame && lv_obj_is_valid(d->frame)) lv_obj_invalidate(d->frame);
}

void overload_blink_effect(lv_obj_t *obj)
{
    vu_dial_ctx_t *d = find_dial_ctx(obj);
    if (!d || !d->in_use || !d->frame || !lv_obj_is_valid(d->frame)) return;
    d->overload = true;
    d->blink_phase = true;
    d->blink_ticks = 0;
    if (!d->blink_timer) {
        d->blink_timer = lv_timer_create(blink_timer_cb, 120, d);
    }
    lv_obj_invalidate(d->frame);
}

static void vib_timer_cb(lv_timer_t *t)
{
    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_timer_get_user_data(t);
    if (!d || !d->in_use) return;

    static const float offsets[] = {1.6f, -1.3f, 0.9f, -0.5f, 0.0f};
    if (d->vib_step < 5) {
        set_vintage_needle_angle(d->frame, d->vib_base_angle + offsets[d->vib_step]);
        d->vib_step++;
    } else {
        lv_timer_delete(d->vib_timer);
        d->vib_timer = NULL;
    }
}

void vibrate_needle(lv_obj_t *dial)
{
    vu_dial_ctx_t *d = find_dial_ctx(dial);
    if (!d || !d->in_use || !d->frame || !lv_obj_is_valid(d->frame)) return;
    d->vib_base_angle = d->angle_deg;
    d->vib_step = 0;
    if (!d->vib_timer) {
        d->vib_timer = lv_timer_create(vib_timer_cb, 25, d);
    }
}

void vu_set_theme(vu_theme_t theme)
{
    if (theme >= VU_THEME_COUNT) return;
    ESP_LOGI(TAG, "theme set: %d (douk=%d)", (int)theme,
             s_palettes[(int)theme % VU_THEME_COUNT].is_douk);    
    s_theme = theme;
    vu_theme_save_nvs(theme);

    for (int i = 0; i < 2; i++) {
        if (s_dial_pool[i].in_use) {
            apply_dial_theme_visuals(&s_dial_pool[i]);
        }
    }
}

void vu_meter_teardown(void)
{
    s_bound_parent = NULL;
    for (int i = 0; i < 2; i++) {
        stop_dial_timers(&s_dial_pool[i]);
        s_dial_pool[i].in_use = false;
        s_dial_pool[i].frame = NULL;
        s_dial_pool[i].img = NULL;
    }
}
