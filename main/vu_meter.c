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

/* Углы в LVGL 9 задаются в 0,1 градуса: 900 = 90° */
#define DEG(x)  ((int32_t)((x) * 10.0f + ((x) >= 0 ? 0.5f : -0.5f)))

/* ---------- Состояние одной стрелки ---------- */

typedef struct {
    int32_t target_angle;      /* цель основного свипа, 0,1 град */
    bool    rotation_active;   /* идёт ли основная анимация вращения */
} needle_state_t;

static needle_state_t *needle_state(lv_obj_t *needle)
{
    return (needle_state_t *)lv_obj_get_user_data(needle);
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
    st->target_angle    = 0;
    st->rotation_active = false;
    lv_obj_set_user_data(needle, st);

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

void needle_set_normal_color(lv_obj_t *needle, lv_color_t color)
{
    s_color_set = true;
    s_color     = color;
    lv_obj_set_style_image_recolor(needle, color, LV_PART_MAIN);
    lv_obj_set_style_image_recolor_opa(needle, LV_OPA_60, LV_PART_MAIN);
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
    st->target_angle = DEG(target_angle_deg);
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