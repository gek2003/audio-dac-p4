/**
 * vu_meter.c — стрелочный VU-метр для LVGL 9.2+
 *
 * Стерео-вариант: состояние каждой стрелки (цель свипа, флаг активной
 * анимации) хранится в user_data самого объекта, поэтому можно завести
 * сколько угодно стрелок — левый и правый каналы не конфликтуют.
 */

#include "vu_meter.h"
#include "lvgl.h"
#include <stdint.h>
#include <string.h>
#include "nvs.h"

#define VINTAGE_NEEDLE_H  16          /* 7 px стрелка + тень */
#define VU_PIVOT_DY       150         /* ось НИЖЕ нижней кромки рамки */
#define VU_ARC_R          400         /* радиус дуги шкалы */
#define VU_HALF_ARC       33.0f       /* ±33° -> пологая горизонтальная дуга */

/* ---------- Состояние одной стрелки ---------- */

typedef struct {
    int32_t target_angle;      /* цель основного свипа, 0,1 град */
    bool    rotation_active;   /* идёт ли основная анимация вращения */
} needle_state_t;

static needle_state_t *needle_state(lv_obj_t *needle)
{
    return (needle_state_t *)lv_obj_get_user_data(needle);
}

static void needle_free_cb(lv_event_t *e)
{
    lv_free(lv_event_get_user_data(e));
}

/* lv_image_set_rotation документирован для 0..3600, а свип ходит
   и по отрицательным значениям (сектор -45°..+45°): нормализуем */
static int32_t norm_angle(int32_t a)
{
    a %= 3600;
    if (a < 0) a += 3600;
    return a;
}

/* ---------- Создание / удаление стрелки ---------- */

/* Спрайт: горизонтальная стрелка, смотрящая ВПРАВО (это 0°).
   Формат — ARGB8888 / RGB565 C-массивом с альфа-каналом:
   indexed (I1/2/4/8) и alpha-only не трансформируются вовсе. */
lv_obj_t *create_needle(lv_obj_t *parent, const void *src,
                        int32_t base_x, int32_t base_y)
{
    lv_obj_t *needle = lv_image_create(parent);
    lv_image_set_src(needle, src);

    /* своё состояние для каждой стрелки */
    needle_state_t *st = (needle_state_t *)lv_malloc(sizeof(needle_state_t));
    if (st != NULL) {                     /* при исчерпании кучи — тихая деградация,
                                             а не крах (state только для анимаций) */
        st->target_angle    = 0;
        st->rotation_active = false;
        lv_obj_set_user_data(needle, st);
        lv_obj_add_event_cb(needle, needle_free_cb, LV_EVENT_DELETE, st);
    }

    int32_t h = lv_obj_get_height(needle);

    /* Точка вращения: ось у ЛЕВОГО края, по вертикали посередине.
       Порядок важен: сначала pivot, потом позиция. */
    lv_image_set_pivot(needle, 2, h / 2);

    /* Виджет позиционируем так, чтобы точка pivot совпала с осью прибора:
       координаты виджета при трансформации не меняются, крутится содержимое */
    lv_obj_set_pos(needle, base_x - 2, base_y - h / 2);

    lv_image_set_antialias(needle, true);   /* гладкие края, чуть медленнее */
    return needle;
}

/* ручной необязателен */
/* в create_needle, после lv_obj_set_user_data */
void delete_needle(lv_obj_t *needle)
{
    if (needle == NULL) return;

    lv_anim_delete(needle, NULL);           /* гасим все анимации стрелки */

    needle_state_t *st = needle_state(needle);
    if (st != NULL) lv_free(st);

    lv_obj_delete(needle);
}

/* ---------- Свечение ---------- */

/* Стиль обязан жить столько же, сколько объект: lv_obj_add_style
   сохраняет указатель, а не копию, поэтому static.
   На прозрачной стрелке-картинке shadow ляжет прямоугольником
   за спрайтом — glow лучше вешать на фон шкалы. */
void add_glow_effect(lv_obj_t *obj)
{
    static lv_style_t style;
    lv_style_init(&style);

    lv_style_set_shadow_width(&style, 10);
    lv_style_set_shadow_color(&style, lv_color_hex(0xFFFF00));
    lv_style_set_shadow_spread(&style, 5);
    lv_style_set_shadow_opa(&style, LV_OPA_60);

    lv_obj_add_style(obj, &style, LV_PART_MAIN);
}

/* ---------- Цвет стрелки ---------- */

/* recolor работает только для картинок с альфа-каналом (ARGB8888, A8).
   recolor_opa = 0 — картинка в исходных цветах, 255 — полностью перекрашена. */
static bool      s_color_set;    /* normal-цвет уже задан пользователем */
static lv_color_t s_color;       /* запомненный normal-цвет для alarm(false) */
static lv_opa_t  s_color_opa = LV_OPA_60;

static void needle_recolor(lv_obj_t *n, lv_color_t c, lv_opa_t opa)
{
    lv_obj_set_style_image_recolor(n, c, LV_PART_MAIN);
    lv_obj_set_style_image_recolor_opa(n, opa, LV_PART_MAIN);
}

void needle_set_normal_color(lv_obj_t *needle, lv_color_t color)
{
	s_color     = color;
    s_color_set = true;
    needle_recolor(needle, color, s_color_opa);
}

void needle_set_alarm_color(lv_obj_t *needle, bool alarmed)
{
    if (alarmed) {
        lv_obj_set_style_image_recolor(needle, lv_color_hex(0xFF2222), LV_PART_MAIN);
        lv_obj_set_style_image_recolor_opa(needle, LV_OPA_COVER, LV_PART_MAIN);
    } else {
        /* возвращаем и цвет, а не только силу подкраски — иначе стрелка
           остаётся красной с неполной силой */
        if (s_color_set)
            lv_obj_set_style_image_recolor(needle, s_color, LV_PART_MAIN);
        lv_obj_set_style_image_recolor_opa(needle, LV_OPA_60, LV_PART_MAIN);
    }
}

/* ---------- Вращение стрелки ---------- */

/* Сигнатура exec-колбэка: (void *var, int32_t v) */
static void needle_anim_exec(void *var, int32_t v)
{
    lv_image_set_rotation((lv_obj_t *)var, norm_angle(v));
}

/* Запуск/перезапуск основного свипа: from — стартовый угол */
static void rotation_start(lv_obj_t *needle, int32_t from)
{
    needle_state_t *st = needle_state(needle);
    if (st == NULL) return;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, needle);
    lv_anim_set_values(&a, from, st->target_angle);
    lv_anim_set_duration(&a, 500);
    lv_anim_set_playback_duration(&a, 500);     /* плавный возврат */
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&a, needle_anim_exec);
    lv_anim_start(&a);
    st->rotation_active = true;
}

void animate_needle(lv_obj_t *needle, float target_angle_deg)
{
    needle_state_t *st = needle_state(needle);
    if (st == NULL) return;

    lv_anim_delete(needle, NULL);   /* гасим любые анимации этой стрелки */
    st->target_angle = VU_DEG(target_angle_deg);
    rotation_start(needle, 0);
}

/* ---------- Мерцание при перегрузке ---------- */

static void blink_anim_exec(void *var, int32_t v)
{
    lv_obj_t *obj = (lv_obj_t *)var;

    /* v=1 (конец цикла) — видимая и обычного цвета,
       v=0 — прозрачная и красная */
    if (v) {
        lv_obj_set_style_opa(obj, LV_OPA_COVER, LV_PART_MAIN);
        needle_set_alarm_color(obj, false);
    } else {
        lv_obj_set_style_opa(obj, LV_OPA_TRANSP, LV_PART_MAIN);
        needle_set_alarm_color(obj, true);
    }
}

void overload_blink_effect(lv_obj_t *obj)
{
    needle_set_alarm_color(obj, true);   /* красная сразу, до первого такта */

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_values(&a, 0, 1);
    lv_anim_set_path_cb(&a, lv_anim_path_step);   /* без плавной интерполяции */
    lv_anim_set_duration(&a, 100);
    lv_anim_set_repeat_count(&a, 6);              /* 6 циклов = 6 миганий */
    lv_anim_set_exec_cb(&a, blink_anim_exec);
    lv_anim_start(&a);
}

/* ---------- Вибрация стрелки ---------- */

/* Сигнатура custom_exec: (lv_anim_t *, int32_t) */
static void vibrate_anim_exec(lv_anim_t *a, int32_t v)
{
    int32_t base   = (int32_t)(intptr_t)a->user_data;   /* базовый угол, 0,1 град */
    int32_t jitter = (v % 2) ? 5 : -5;                  /* ±0,5° = ±5 единиц */

    lv_image_set_rotation((lv_obj_t *)a->var, norm_angle(base + jitter));
}

static void vibrate_anim_end(lv_anim_t *a)
{
    lv_obj_t *needle = (lv_obj_t *)a->var;
    needle_state_t *st = needle_state(needle);
    int32_t base = (int32_t)(intptr_t)a->user_data;

    /* возвращаем стрелку точно в базовый угол */
    lv_image_set_rotation(needle, norm_angle(base));

    /* если до вибрации крутился основной свип — возобновляем его
       с текущего положения, без прыжка в 0 */
    if (st != NULL && st->rotation_active) {
        rotation_start(needle, base);
    }
}

void vibrate_needle(lv_obj_t *needle)
{
    needle_state_t *st = needle_state(needle);
    if (st == NULL) return;

    /* базовый угол берём из состояния: он знаковый и непрерывный.
       lv_image_get_rotation() вернул бы нормализованное 0..3600, и
       перезапуск свипа при углах левее -90° дал бы лишний полный оборот */
    int32_t base = st->target_angle;

    /* если сейчас идёт основной свип — снимаем его,
       иначе обе анимации дрались бы за один угол */
    if (st->rotation_active) {
        lv_anim_delete(needle, needle_anim_exec);
        st->rotation_active = false;
    }

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, needle);
    lv_anim_set_values(&a, 0, 7);                 /* 8 полуколебаний */
    lv_anim_set_path_cb(&a, lv_anim_path_step);
    lv_anim_set_duration(&a, 50);
    lv_anim_set_repeat_count(&a, 1);
    lv_anim_set_user_data(&a, (void *)(intptr_t)base);
    lv_anim_set_custom_exec_cb(&a, vibrate_anim_exec);
    lv_anim_set_completed_cb(&a, vibrate_anim_end);
    lv_anim_start(&a);
}

/* ================== Винтажные индикаторы: 3 темы + NVS =================== */

typedef struct {
    lv_obj_t *frame, *glow, *scale, *lbl_db, *lbl_ch, *cap, *needle;
    int32_t w, h;              /* фактические размеры прибора (нужны темам) */
} vintage_dial_ui_t;

static vintage_dial_ui_t s_dials[2];
static int               s_dial_count  = 0;
static vu_theme_t        s_vu_theme    = VU_THEME_ACCUPHASE;
static bool              s_vu_nvs_load = false;
static lv_obj_t         *s_panel       = NULL;

void vu_meter_teardown(void)
{
    s_dial_count = 0;
    memset(&s_dials, 0, sizeof(s_dials));
    s_panel = NULL;
}

static lv_image_dsc_t s_vin_dsc;
static uint8_t       *s_vin_buf = NULL;
static uint32_t       s_vin_len = 0;

static void vu_theme_save(vu_theme_t t)
{
    nvs_handle_t h;
    if (nvs_open("vu_meter", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "theme", (uint8_t)t);
        nvs_commit(h); nvs_close(h);
    }
}

static void vu_theme_load(void)
{
    if (s_vu_nvs_load) return;
    s_vu_nvs_load = true;
    nvs_handle_t h; uint8_t t = VU_THEME_ACCUPHASE;
    if (nvs_open("vu_meter", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "theme", &t); nvs_close(h);
    }
    if (t < VU_THEME_COUNT) s_vu_theme = (vu_theme_t)t;
}

/* Утолщённый ARGB8888-спрайт стрелки: белый (recolor красит в любой цвет) */
static void ensure_vintage_needle_sprite(uint32_t len)
{
    if (s_vin_buf != NULL && s_vin_len == len) return;
    if (s_vin_buf != NULL) { lv_free(s_vin_buf); s_vin_buf = NULL; }

    const uint32_t h = VINTAGE_NEEDLE_H, stride = len * 4;
    s_vin_buf = (uint8_t *)lv_malloc(stride * h);
    if (!s_vin_buf) return;
    memset(s_vin_buf, 0, stride * h);
    s_vin_len = len;

    for (uint32_t x = 0; x < len; x++) {
        float half_thick = 3.5f;
        if (x > len - 45) half_thick = 1.4f + 2.1f * ((float)(len - x) / 45.0f);
        float cy = (float)(h / 2) - 1.5f;
        for (uint32_t y = 0; y < h; y++) {
            float dy = (float)y - cy, dist = (dy >= 0) ? dy : -dy;
            uint8_t *px = &s_vin_buf[y * stride + x * 4];
            if (dist <= half_thick - 0.5f) {
                px[0] = px[1] = px[2] = 0xFF; px[3] = 0xFF;
            } else if (dist <= half_thick + 0.5f) {
                px[0] = px[1] = px[2] = 0xFF;
                px[3] = (uint8_t)((half_thick + 0.5f - dist) * 255.0f);
            } else if (dy > half_thick && dy <= half_thick + 3.5f) {
                px[0] = px[1] = px[2] = 0x00; px[3] = 0x55;   /* тень */
            }
        }
    }
    memset(&s_vin_dsc, 0, sizeof(s_vin_dsc));
    s_vin_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_vin_dsc.header.cf     = LV_COLOR_FORMAT_ARGB8888;
    s_vin_dsc.header.w      = len;
    s_vin_dsc.header.h      = h;
    s_vin_dsc.header.stride = stride;
    s_vin_dsc.data_size     = stride * h;
    s_vin_dsc.data          = s_vin_buf;
}

static void apply_dial_theme(vintage_dial_ui_t *d, vu_theme_t th)
{
    if (!d || !d->frame) return;

    struct { uint32_t frame_bg, frame_grad, border, glow, glow_sh,
             glow_opa, glow_radius, arc, ticks, items, label, db, ch,
             cap, needle; } p;

    switch (th) {
    case VU_THEME_ACCUPHASE:  /* шампань-лицо, чёрное окно, светлые цифры */
        p = (typeof(p)){ 0xD9D2C3, 0xC6BDA9, 0xA79A82, 0x0B0B0C, 0xFFE9C4,
                         255, 48,
                         0xF0EDE2, 0xE8E4D8, 0xD8D2C4, 0xF5F2EA,
                         0xF5F2EA, 0xF5F2EA, 0x9A9080, 0xF0EDE4 };
        break;
    case VU_THEME_AMBER:      /* янтарная лампа */
        p = (typeof(p)){ 0xE07E1B, 0x6B3206, 0x3A2410, 0xFFD27D, 0xFFB84D,
                         30, LV_RADIUS_CIRCLE,
                         0x1E1208, 0x1E1208, 0x3B2410, 0x1A0F06,
                         0x1E1208, 0x3B2410, 0x2B190A, 0x140C05 };
        break;
    default:                  /* кремовый Douk Audio */
        p = (typeof(p)){ 0xF6EAD0, 0xDEC99E, 0xF08A1D, 0xFFF9EA, 0xFFE0A3,
                         30, LV_RADIUS_CIRCLE,
                         0x2A2118, 0x2A2118, 0x5A4B3C, 0x221A12,
                         0x2A2118, 0x6E5B47, 0x332C25, 0x1A1510 };
        break;
    }

    lv_obj_set_style_bg_color(d->frame, lv_color_hex(p.frame_bg), 0);
    lv_obj_set_style_bg_grad_color(d->frame, lv_color_hex(p.frame_grad), 0);
    lv_obj_set_style_border_color(d->frame, lv_color_hex(p.border), 0);

    lv_obj_set_style_bg_color(d->glow, lv_color_hex(p.glow), 0);
    lv_obj_set_style_bg_opa(d->glow, p.glow_opa, 0);
    lv_obj_set_style_radius(d->glow, p.glow_radius, 0);
    lv_obj_set_style_shadow_color(d->glow, lv_color_hex(p.glow_sh), 0);
    lv_obj_set_style_shadow_opa(d->glow, 55, 0);

    /* окно шкалы: у Accuphase — чёрное окно почти во всю лицевую часть,
       у остальных тем — круглое ламповое свечение */
    if (p.glow_opa >= LV_OPA_COVER)
        lv_obj_set_size(d->glow, (int32_t)(d->w * 0.94f), (int32_t)(d->h * 0.64f));
    else
        lv_obj_set_size(d->glow, (int32_t)(d->w * 0.80f), (int32_t)(d->h * 0.55f));
    lv_obj_align(d->glow, LV_ALIGN_CENTER, 0, 20);

    lv_obj_set_style_arc_color(d->scale, lv_color_hex(p.arc), LV_PART_MAIN);
    lv_obj_set_style_line_color(d->scale, lv_color_hex(p.ticks), LV_PART_INDICATOR);
    lv_obj_set_style_line_color(d->scale, lv_color_hex(p.items), LV_PART_ITEMS);
    lv_obj_set_style_text_color(d->scale, lv_color_hex(p.label), LV_PART_MAIN);

    lv_obj_set_style_text_color(d->lbl_db, lv_color_hex(p.db), 0);
    lv_obj_set_style_text_color(d->lbl_ch, lv_color_hex(p.ch), 0);
    lv_obj_set_style_bg_color(d->cap, lv_color_hex(p.cap), 0);

    needle_set_normal_color(d->needle, lv_color_hex(p.needle));
    /* Силу подкраски (s_color_opa) здесь намеренно не трогаем: она остаётся
       LV_OPA_60, и после снятия перегрузки needle_set_alarm_color(false)
       корректно вернёт стрелке нормальный цвет темы (см. needle_recolor). */
}

static void vu_panel_apply_theme(vu_theme_t th);

void vu_set_theme(vu_theme_t theme)
{
    if (theme >= VU_THEME_COUNT) theme = VU_THEME_ACCUPHASE;
    s_vu_theme = theme;
    for (int i = 0; i < s_dial_count; i++) apply_dial_theme(&s_dials[i], theme);
    vu_panel_apply_theme(theme);
    vu_theme_save(theme);
}

vu_theme_t vu_get_theme(void) { vu_theme_load(); return s_vu_theme; }

/* ---------- Лицевая панель в стиле Accuphase E-800S ---------- */

static void vu_panel_apply_theme(vu_theme_t th)
{
    if (!s_panel) return;

    uint32_t bg, grad, border, logo, sub;
    switch (th) {
    case VU_THEME_ACCUPHASE:
        bg = 0xD8D1C2; grad = 0xC2BAA8; border = 0x9C9484;
        logo = 0x00A0A8; sub = 0x3C382E;
        break;
    case VU_THEME_AMBER:
        bg = 0x2B1A0C; grad = 0x1A0F06; border = 0x4A2E14;
        logo = 0xFFB84D; sub = 0xC8A070;
        break;
    default:
        bg = 0xF2E8D8; grad = 0xE0D4BC; border = 0xB8A88C;
        logo = 0x8A4A18; sub = 0x5A4B3C;
        break;
    }

    lv_obj_set_style_bg_color(s_panel, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_grad_color(s_panel, lv_color_hex(grad), 0);
    lv_obj_set_style_border_color(s_panel, lv_color_hex(border), 0);

    /* порядок детей: 0 — логотип, 1 — строка портов */
    lv_obj_t *logo_lbl = lv_obj_get_child(s_panel, 0);
    lv_obj_t *ports    = lv_obj_get_child(s_panel, 1);
    if (logo_lbl) lv_obj_set_style_text_color(logo_lbl, lv_color_hex(logo), 0);
    if (ports)    lv_obj_set_style_text_color(ports, lv_color_hex(sub), 0);
}

lv_obj_t *vu_panel_create(lv_obj_t *parent, const lv_font_t *logo_font,
                          const lv_font_t *sub_font)
{
    if (s_panel) return s_panel;          /* идемпотентно: панель одна */

    s_panel = lv_obj_create(parent);
    lv_obj_set_size(s_panel, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(s_panel, 0, 0);
    lv_obj_set_style_pad_all(s_panel, 0, 0);
    lv_obj_set_style_border_width(s_panel, 3, 0);
    lv_obj_set_style_radius(s_panel, 0, 0);
    lv_obj_set_style_bg_grad_dir(s_panel, LV_GRAD_DIR_VER, 0);
    lv_obj_set_scrollable(s_panel, false);
    lv_obj_set_clickable(s_panel, false);

    lv_obj_t *logo = lv_label_create(s_panel);
    lv_label_set_text(logo, "Accuphase");
    lv_obj_set_style_text_font(logo, logo_font, 0);
    lv_obj_set_style_text_letter_space(logo, 3, 0);
    lv_obj_align(logo, LV_ALIGN_TOP_MID, 0, 64);

    lv_obj_t *ports = lv_label_create(s_panel);
    lv_label_set_text(ports,
        "PHONO    MC    LINE    TUNER    CD    TAPE-1    TAPE-2    PRE OUT");
    lv_obj_set_style_text_font(ports, sub_font, 0);
    lv_obj_set_style_text_letter_space(ports, 2, 0);
    lv_obj_align(ports, LV_ALIGN_BOTTOM_MID, 0, -26);

    vu_panel_apply_theme(s_vu_theme);
    return s_panel;
}

static void on_dial_tap_cb(lv_event_t *e)
{
    (void)e;
    vu_set_theme((vu_theme_t)((s_vu_theme + 1) % VU_THEME_COUNT));
}

lv_obj_t *create_vintage_vu_dial(lv_obj_t *parent, const char *ch_label,
                                 int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (s_dial_count >= 2) return NULL;   /* максимум L+R: защита от перезаписи слотов */
    vu_theme_load();
    vintage_dial_ui_t *d = &s_dials[s_dial_count++];

    /* корпус */
    d->frame = lv_obj_create(parent);
    d->w = w; d->h = h;
    lv_obj_set_size(d->frame, w, h);
    lv_obj_set_pos(d->frame, x, y);
    lv_obj_set_style_pad_all(d->frame, 0, 0);
    lv_obj_set_style_bg_grad_dir(d->frame, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_border_width(d->frame, 3, 0);
    lv_obj_set_style_radius(d->frame, 14, 0);
    lv_obj_set_scrollable(d->frame, false);
    lv_obj_set_clickable(d->frame, true);
    lv_obj_add_event_cb(d->frame, on_dial_tap_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(d->frame, LV_OBJ_FLAG_EVENT_BUBBLE);  /* тап также будит «Домой» */

    /* ламповое свечение под шкалой */
    d->glow = lv_obj_create(d->frame);
    lv_obj_set_size(d->glow, (int32_t)(w * 0.80f), (int32_t)(h * 0.55f));
    lv_obj_align(d->glow, LV_ALIGN_CENTER, 0, 20);
    lv_obj_set_style_radius(d->glow, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(d->glow, 0, 0);
    lv_obj_set_style_shadow_width(d->glow, 95, 0);
    lv_obj_set_scrollable(d->glow, false);
    lv_obj_set_clickable(d->glow, false);

    /* геометрия: ось ниже рамки, дуга пологая (Accuphase) */
    const int32_t pivot_x = w / 2;
    const int32_t pivot_y = h + VU_PIVOT_DY;

    /* шкала: LVGL 9 children обрезаются по родителю, но сектор дуги
       целиком лежит внутри рамки; сам виджет больше рамки — это нормально */
    d->scale = lv_scale_create(d->frame);
    lv_obj_set_size(d->scale, VU_ARC_R * 2, VU_ARC_R * 2);
    lv_obj_set_pos(d->scale, pivot_x - VU_ARC_R, pivot_y - VU_ARC_R);
    lv_scale_set_mode(d->scale, LV_SCALE_MODE_ROUND_OUTER);
    lv_scale_set_angle_range(d->scale, (int32_t)(2 * VU_HALF_ARC));
    lv_scale_set_rotation(d->scale, 270 - (int32_t)VU_HALF_ARC);
    lv_scale_set_range(d->scale, 0, 100);
    lv_scale_set_total_tick_count(d->scale, 46);
    lv_scale_set_major_tick_every(d->scale, 5);
    lv_obj_set_clickable(d->scale, false);

    /* 10 мажорных тиков; левый крайний пуст — глифа «∞» в шрифтах проекта
       нет (см. README патча) */
    static const char *scale_labels[] = {
        "", "50", "40", "30", "20", "10", "5", "0", "3", "+", NULL };
    lv_scale_set_text_src(d->scale, scale_labels);

    lv_obj_set_style_arc_width(d->scale, 3, LV_PART_MAIN);
    lv_obj_set_style_line_width(d->scale, 3, LV_PART_INDICATOR);
    lv_obj_set_style_length(d->scale, 20, LV_PART_INDICATOR);
    lv_obj_set_style_line_width(d->scale, 2, LV_PART_ITEMS);
    lv_obj_set_style_length(d->scale, 11, LV_PART_ITEMS);

    /* красная зона перегрузки: ровно от «0» и правее (78..100) */
    lv_scale_section_t *red = lv_scale_add_section(d->scale);
    lv_scale_set_section_range(d->scale, red, 78, 100);
    static lv_style_t st_arc, st_tk;
    static bool st_inited = false;
    if (!st_inited) {
        lv_style_init(&st_arc);
        lv_style_set_arc_color(&st_arc, lv_color_hex(0xE62E25));
        lv_style_set_arc_width(&st_arc, 4);
        lv_style_init(&st_tk);
        lv_style_set_line_color(&st_tk, lv_color_hex(0xE62E25));
        lv_style_set_text_color(&st_tk, lv_color_hex(0xFF3B30));
        st_inited = true;
    }
    lv_scale_set_section_style_main(d->scale, red, &st_arc);
    lv_scale_set_section_style_indicator(d->scale, red, &st_tk);
    lv_scale_set_section_style_items(d->scale, red, &st_tk);

    /* надписи — обе под дугой, как на E-800S:
       «PEAK POWER LEVEL» выше, «dB» ниже */
    (void)ch_label;
    d->lbl_ch = lv_label_create(d->frame);
    lv_label_set_text(d->lbl_ch, "PEAK POWER LEVEL");
    lv_obj_align(d->lbl_ch, LV_ALIGN_CENTER, 0, 14);

    d->lbl_db = lv_label_create(d->frame);
    lv_label_set_text(d->lbl_db, "dB");
    lv_obj_set_style_text_letter_space(d->lbl_db, 4, 0);
    lv_obj_align(d->lbl_db, LV_ALIGN_CENTER, 0, 46);

    /* стрелка: спрайт начинается на r_start (над рамкой), кончик за дугой */
    const int32_t r_start = VU_PIVOT_DY - 20;                       /* 130 */
    const uint32_t len = (uint32_t)(VU_ARC_R - r_start + 30);       /* 300 */
    ensure_vintage_needle_sprite(len);
    d->needle = create_needle(d->frame, &s_vin_dsc, pivot_x + r_start, pivot_y);
    lv_obj_set_clickable(d->needle, false);
    set_vintage_needle_angle(d->needle, -VU_HALF_ARC);   /* левый упор */

    /* кожух оси */
    d->cap = lv_obj_create(d->frame);
    lv_obj_set_size(d->cap, 150, 40);
    lv_obj_align(d->cap, LV_ALIGN_BOTTOM_MID, 0, 14);
    lv_obj_set_style_border_width(d->cap, 2, 0);
    lv_obj_set_style_border_color(d->cap, lv_color_hex(0x3D3730), 0);
    lv_obj_set_style_radius(d->cap, 14, 0);
    lv_obj_set_clickable(d->cap, false);

    apply_dial_theme(d, s_vu_theme);
    return d->needle;
}

void set_vintage_needle_angle(lv_obj_t *needle, float angle_deg)
{
    if (needle == NULL) return;
    int32_t a = VU_DEG(-90.0f + angle_deg);   /* спрайт смотрит вправо = 0° */
    lv_image_set_rotation(needle, (a % 3600 + (a < 0 ? 3600 : 0)));
    needle_state_t *st = needle_state(needle);
    if (st) st->target_angle = a;             /* база для vibrate/blink */
}
