/*
 * vu_meter.c — Analog Accuphase A-48S Peak Power Level VU Meters (LVGL 9)
 * Embedded PNG asset: main/assets/vu_scale_583x270.png (524 x 270 trimmed wings, +11% vertical scale)
 * - Left & right wings shortened by 1/3 -> narrower bezel aspect ratio -> larger scale at 30px center gap!
 * - Needle tip stops flush at top edge of thin upper horizontal line (`VU_TIP_TOP_ASSET_Y = 116.6f`).
 */

#include "vu_meter.h"
#include "esp_log.h"
#include "nvs.h"
#include <math.h>
#include <string.h>

static const char *TAG = "vu_meter";

/* Embedded PNG resource from main/CMakeLists.txt (EMBED_FILES "assets/vu_scale_583x270.png") */
extern const uint8_t vu_scale_png_start[] asm("_binary_vu_scale_583x270_png_start");
extern const uint8_t vu_scale_png_end[]   asm("_binary_vu_scale_583x270_png_end");

static lv_image_dsc_t s_vu_scale_dsc;
static bool           s_vu_scale_inited = false;

static void vu_scale_img_init(void)
{
    if (s_vu_scale_inited) return;
    s_vu_scale_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_vu_scale_dsc.header.cf     = LV_COLOR_FORMAT_RAW;
    s_vu_scale_dsc.header.flags  = 0;
    s_vu_scale_dsc.header.w      = 524;
    s_vu_scale_dsc.header.h      = 270;
    s_vu_scale_dsc.header.stride = 0;
    s_vu_scale_dsc.data_size     = (uint32_t)(vu_scale_png_end - vu_scale_png_start);
    s_vu_scale_dsc.data          = vu_scale_png_start;
    s_vu_scale_inited = true;
    ESP_LOGI(TAG, "VU scale PNG descriptor ready (%lu bytes)", (unsigned long)s_vu_scale_dsc.data_size);
}

/* Native asset geometry (524 x 270, wings trimmed by 1/3) */
#define VU_ASSET_W          524.0f
#define VU_ASSET_H          270.0f
#define VU_X0_ASSET         95.7f    /* -inf tick ray at bar y=128.2 */
#define VU_X1_ASSET         430.4f   /* +3 dB tick ray at bar y=128.2 */
#define VU_BAR_ASSET_Y      128.2f   /* center of horizontal bar */
#define VU_BAR_TOP_ASSET_Y  124.5f   /* top edge of cream/red bar */
#define VU_BAR_BOT_ASSET_Y  132.1f   /* bottom edge of cream/red bar */
#define VU_TIP_TOP_ASSET_Y  116.6f   /* needle tip stops flush at top edge of thin upper horizon line! */
#define VU_PIVOT_ASSET_X    269.9f   /* virtual needle convergence X */
#define VU_PIVOT_ASSET_Y    280.8f   /* virtual needle convergence Y */
#define VU_NEEDLE_TAIL_Y    232.2f   /* bottom edge of black window above raised grey bar */

/* Enlarged meters filling screen width with 30px center gap:
 * On 720px screen: gap = 30px -> dial_w = (720 - 30) / 2 = 345px, dial_h = 178px (+11.2% scale!)
 */
#define VU_CENTER_GAP_PX    30
#define VU_NEEDLE_W         5
#define VU_NEEDLE_PAD       18

#define VU_NVS_NS           "vu_cfg"
#define VU_NVS_KEY_THEME    "theme"

static vu_theme_t s_theme = (vu_theme_t)0;

typedef struct {
    lv_color_t frame_bg;
    lv_color_t needle_norm;
    lv_color_t needle_over;
} vu_palette_t;

static const vu_palette_t s_palettes[VU_THEME_COUNT] = {
    [0] = { /* Accuphase */
        .frame_bg    = LV_COLOR_MAKE(0x12, 0x12, 0x12),
        .needle_norm = LV_COLOR_MAKE(0xFF, 0xF4, 0xDC),
        .needle_over = LV_COLOR_MAKE(0xFF, 0x26, 0x20),
    },
    [1] = { /* Amber */
        .frame_bg    = LV_COLOR_MAKE(0x18, 0x14, 0x0E),
        .needle_norm = LV_COLOR_MAKE(0xFF, 0xE6, 0xB0),
        .needle_over = LV_COLOR_MAKE(0xFF, 0x33, 0x22),
    },
    [2] = { /* Dark */
        .frame_bg    = LV_COLOR_MAKE(0x12, 0x12, 0x12),
        .needle_norm = LV_COLOR_MAKE(0xF0, 0xF4, 0xF8),
        .needle_over = LV_COLOR_MAKE(0xFF, 0x22, 0x33),
    },
};

typedef struct {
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
    int         slot; /* 0 = Left, 1 = Right */
} vu_dial_ctx_t;

static vu_dial_ctx_t *s_dials[2] = {NULL, NULL};

static vu_dial_ctx_t *find_dial_ctx(lv_obj_t *obj)
{
    if (!obj) return NULL;
    for (int i = 0; i < 2; i++) {
        if (!s_dials[i]) continue;
        if (s_dials[i]->frame == obj || s_dials[i]->img == obj) {
            return s_dials[i];
        }
    }
    return NULL;
}

void vu_theme_load_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(VU_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, VU_NVS_KEY_THEME, &v) == ESP_OK && v < VU_THEME_COUNT) {
            s_theme = (vu_theme_t)v;
        }
        nvs_close(h);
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

static void compute_needle_geom(const vu_dial_ctx_t *d,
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

    float x_bar_asset = VU_X0_ASSET + t * (VU_X1_ASSET - VU_X0_ASSET);
    float px = VU_PIVOT_ASSET_X * sx;
    float py = VU_PIVOT_ASSET_Y * sy;
    float bx = x_bar_asset * sx;
    float by = VU_BAR_ASSET_Y * sy;

    float dy_ref = by - py;
    if (fabsf(dy_ref) < 1e-3f) dy_ref = -1.0f;
    float slope = (bx - px) / dy_ref;

    *y_tail    = VU_NEEDLE_TAIL_Y * sy;
    *y_bar_bot = VU_BAR_BOT_ASSET_Y * sy;
    *y_bar_top = VU_BAR_TOP_ASSET_Y * sy;
    *y_tip     = VU_TIP_TOP_ASSET_Y * sy;

    *x_tail    = px + slope * (*y_tail    - py);
    *x_bar_bot = px + slope * (*y_bar_bot - py);
    *x_bar_top = px + slope * (*y_bar_top - py);
    *x_tip     = px + slope * (*y_tip     - py);
}

/* Draw needle directly in LV_EVENT_DRAW_POST_END of d->frame */
static void frame_draw_post_cb(lv_event_t *e)
{
    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_event_get_user_data(e);
    if (!d || !d->frame) return;

    lv_layer_t *layer = lv_event_get_layer(e);
    if (!layer) return;

    lv_area_t coords;
    lv_obj_get_coords(d->frame, &coords);
    float ox = (float)coords.x1;
    float oy = (float)coords.y1;

    float xt, yt, xbb, ybb, xbt, ybt, xtip, ytip;
    compute_needle_geom(d, &xt, &yt, &xbb, &ybb, &xbt, &ybt, &xtip, &ytip);

    const vu_palette_t *pal = &s_palettes[(int)s_theme % VU_THEME_COUNT];
    bool is_red = d->alarm || (d->overload && d->blink_phase);
    lv_color_t body_col = is_red ? pal->needle_over : pal->needle_norm;

    /* 1. Main needle body from bottom of black dial window up to wide cream bar */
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

    /* 2. High-contrast black tip segment across the wide cream/red bar */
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

    /* 3. Upper tip segment stopping flush at top edge of thin upper horizon line */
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

static void dial_deleted_cb(lv_event_t *e)
{
    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_event_get_user_data(e);
    if (!d) return;
    if (d->blink_timer) {
        lv_timer_delete(d->blink_timer);
        d->blink_timer = NULL;
    }
    if (d->vib_timer) {
        lv_timer_delete(d->vib_timer);
        d->vib_timer = NULL;
    }
    if (d->slot >= 0 && d->slot < 2 && s_dials[d->slot] == d) {
        s_dials[d->slot] = NULL;
    }
    lv_free(d);
}

static void invalidate_needle_band(vu_dial_ctx_t *d, float old_angle, float new_angle)
{
    if (!d || !d->frame) return;
    float old_xt, old_yt, old_xbb, old_ybb, old_xbt, old_ybt, old_xtip, old_ytip;
    d->angle_deg = old_angle;
    compute_needle_geom(d, &old_xt, &old_yt, &old_xbb, &old_ybb, &old_xbt, &old_ybt, &old_xtip, &old_ytip);

    float new_xt, new_yt, new_xbb, new_ybb, new_xbt, new_ybt, new_xtip, new_ytip;
    d->angle_deg = new_angle;
    compute_needle_geom(d, &new_xt, &new_yt, &new_xbb, &new_ybb, &new_xbt, &new_ybt, &new_xtip, &new_ytip);

    float min_x = fminf(fminf(old_xt, old_xtip), fminf(new_xt, new_xtip)) - VU_NEEDLE_PAD;
    float max_x = fmaxf(fmaxf(old_xt, old_xtip), fmaxf(new_xt, new_xtip)) + VU_NEEDLE_PAD;
    float min_y = fminf(old_ytip, new_ytip) - VU_NEEDLE_PAD;
    float max_y = fmaxf(old_yt, new_yt) + VU_NEEDLE_PAD;

    lv_area_t area;
    area.x1 = (int32_t)floorf(min_x);
    area.y1 = (int32_t)floorf(min_y);
    area.x2 = (int32_t)ceilf(max_x);
    area.y2 = (int32_t)ceilf(max_y);
    lv_obj_invalidate_area(d->frame, &area);
}

lv_obj_t *create_vintage_vu_dial(lv_obj_t *parent, const char *ch_label,
                                 int32_t x, int32_t y, int32_t w, int32_t h)
{
    vu_scale_img_init();

    if (s_dials[0] != NULL && (!s_dials[0]->frame || !lv_obj_is_valid(s_dials[0]->frame) ||
        lv_obj_get_parent(s_dials[0]->frame) != parent)) {
        s_dials[0] = NULL;
        s_dials[1] = NULL;
    }

    int slot = (s_dials[0] == NULL) ? 0 : 1;
    if (ch_label && (ch_label[0] == 'R' || ch_label[0] == 'r')) {
        slot = 1;
    }

    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_malloc(sizeof(vu_dial_ctx_t));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));
    d->slot = slot;

    lv_obj_t *scr = lv_obj_get_screen(parent);
    int32_t scr_w = scr ? lv_obj_get_width(scr) : 720;
    if (scr_w <= 0) scr_w = 720;

    lv_obj_update_layout(parent);
    int32_t ph = lv_obj_get_content_height(parent);
    if (ph <= 0) ph = 320;

    const vu_palette_t *pal = &s_palettes[(int)s_theme % VU_THEME_COUNT];
    lv_obj_set_style_bg_color(parent, pal->frame_bg, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_left(parent, 0, 0);
    lv_obj_set_style_pad_right(parent, 0, 0);
    if (scr) {
        lv_obj_set_style_bg_color(scr, pal->frame_bg, 0);
        lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    }

    /* Keep 30px center gap on 720px screen (`dial_w = 345px`), while narrower 524x270 asset
     * increases vertical scale by +11.2% (`dial_h = 178px`)!
     */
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

    /* Slot 0 flush to left edge (`x = 0`), Slot 1 flush to right edge (`x = scr_w - dial_w`) */
    int32_t dial_x = (slot == 0) ? 0 : (scr_w - dial_w);

    d->w = dial_w;
    d->h = dial_h;
    d->angle_deg = -33.0f;

    d->frame = lv_obj_create(parent);
    lv_obj_remove_style_all(d->frame);
    lv_obj_set_pos(d->frame, dial_x, dial_y);
    lv_obj_set_size(d->frame, dial_w, dial_h);
    lv_obj_set_style_bg_color(d->frame, pal->frame_bg, 0);
    lv_obj_set_style_bg_opa(d->frame, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(d->frame, 0, 0);
    lv_obj_set_style_pad_all(d->frame, 0, 0);
    lv_obj_set_scrollable(d->frame, false);
    lv_obj_set_event_bubble(d->frame, true);
    lv_obj_add_event_cb(d->frame, frame_draw_post_cb, LV_EVENT_DRAW_POST_END, d);
    lv_obj_add_event_cb(d->frame, dial_deleted_cb, LV_EVENT_DELETE, d);

    /* Scaled PNG dial scale (edge-to-edge grey outer bezel) */
    d->img = lv_image_create(d->frame);
    lv_image_set_src(d->img, &s_vu_scale_dsc);
    lv_image_set_inner_align(d->img, LV_IMAGE_ALIGN_TOP_LEFT);
    lv_image_set_pivot(d->img, 0, 0);
    uint32_t scale_256 = (uint32_t)roundf(((float)dial_w * 256.0f) / VU_ASSET_W);
    lv_image_set_scale(d->img, scale_256);
    lv_obj_set_pos(d->img, 0, 0);
    lv_obj_set_size(d->img, dial_w, dial_h);
    lv_obj_set_event_bubble(d->img, true);

    s_dials[slot] = d;

    (void)x;
    (void)y;
    (void)w;
    (void)h;

    lv_obj_invalidate(d->frame);
    return d->frame;
}

void set_vintage_needle_angle(lv_obj_t *dial, float angle_deg)
{
    vu_dial_ctx_t *d = find_dial_ctx(dial);
    if (!d) return;
    if (angle_deg < -33.0f) angle_deg = -33.0f;
    if (angle_deg >  33.0f) angle_deg =  33.0f;

    float old = d->angle_deg;
    if (fabsf(angle_deg - old) < 0.05f) return;

    invalidate_needle_band(d, old, angle_deg);
}

void needle_set_alarm_color(lv_obj_t *obj, bool alarm)
{
    vu_dial_ctx_t *d = find_dial_ctx(obj);
    if (!d) return;
    if (d->alarm == alarm) return;
    d->alarm = alarm;
    if (d->frame) lv_obj_invalidate(d->frame);
}

static void blink_timer_cb(lv_timer_t *t)
{
    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_timer_get_user_data(t);
    if (!d) return;
    d->blink_phase = !d->blink_phase;
    d->blink_ticks++;
    if (d->blink_ticks >= 4) {
        d->overload = false;
        d->blink_phase = false;
        lv_timer_delete(d->blink_timer);
        d->blink_timer = NULL;
    }
    if (d->frame) lv_obj_invalidate(d->frame);
}

void overload_blink_effect(lv_obj_t *obj)
{
    vu_dial_ctx_t *d = find_dial_ctx(obj);
    if (!d) return;
    d->overload = true;
    d->blink_phase = true;
    d->blink_ticks = 0;
    if (!d->blink_timer) {
        d->blink_timer = lv_timer_create(blink_timer_cb, 120, d);
    }
    if (d->frame) lv_obj_invalidate(d->frame);
}

static void vib_timer_cb(lv_timer_t *t)
{
    vu_dial_ctx_t *d = (vu_dial_ctx_t *)lv_timer_get_user_data(t);
    if (!d) return;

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
    if (!d) return;
    d->vib_base_angle = d->angle_deg;
    d->vib_step = 0;
    if (!d->vib_timer) {
        d->vib_timer = lv_timer_create(vib_timer_cb, 25, d);
    }
}

void vu_set_theme(vu_theme_t theme)
{
    if (theme >= VU_THEME_COUNT) return;
    s_theme = theme;
    vu_theme_save_nvs(theme);

    const vu_palette_t *pal = &s_palettes[(int)s_theme % VU_THEME_COUNT];
    for (int i = 0; i < 2; i++) {
        vu_dial_ctx_t *d = s_dials[i];
        if (!d) continue;
        if (d->frame) {
            lv_obj_t *p = lv_obj_get_parent(d->frame);
            if (p) lv_obj_set_style_bg_color(p, pal->frame_bg, 0);
            lv_obj_t *scr = lv_obj_get_screen(d->frame);
            if (scr) lv_obj_set_style_bg_color(scr, pal->frame_bg, 0);
            lv_obj_set_style_bg_color(d->frame, pal->frame_bg, 0);
            lv_obj_invalidate(d->frame);
        }
    }
}

void vu_meter_teardown(void)
{
    for (int i = 0; i < 2; i++) {
        vu_dial_ctx_t *d = s_dials[i];
        if (!d) continue;
        if (d->blink_timer) {
            lv_timer_delete(d->blink_timer);
            d->blink_timer = NULL;
        }
        if (d->vib_timer) {
            lv_timer_delete(d->vib_timer);
            d->vib_timer = NULL;
        }
        s_dials[i] = NULL;
        lv_free(d);
    }
}
