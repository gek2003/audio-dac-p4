#include "vu_meter.h"
#include "lvgl.h"
#include <stdint.h>

/* Углы в LVGL 9 по-прежнему в 0,1 градуса: 900 = 90° */
#define DEG(x)  ((int32_t)((x) * 10.0f + ((x) >= 0 ? 0.5f : -0.5f)))

/* Совместимость имён: в 9.2+ lv_anim_del переименован в lv_anim_delete */
#if LVGL_VERSION_MAJOR > 9 || (LVGL_VERSION_MAJOR == 9 && LVGL_VERSION_MINOR >= 2)
  #define VU_ANIM_DEL   lv_anim_delete
#else
  #define VU_ANIM_DEL   lv_anim_del
#endif

/* Состояние вращения — нужно, чтобы вибрация умела вернуть основную анимацию */
static int32_t s_target_angle;      /* цель в 0,1 град */
static bool    s_rotation_active;

/* ---------- Точка вращения ---------- */

/* В v9 pivot — обычное свойство стиля, поэтому его можно задать до того,
   как объект получит размеры: значение применится при отрисовке.
   Обычно pivot ставят у основания стрелки, например (w/2, h - 2). */
void set_needle_pivot(lv_obj_t *needle, int32_t pivot_x, int32_t pivot_y)
{
    lv_obj_set_style_transform_pivot_x(needle, pivot_x, LV_PART_MAIN);
    lv_obj_set_style_transform_pivot_y(needle, pivot_y, LV_PART_MAIN);
}

/* ---------- Свечение ---------- */

/* Стиль обязан жить столько же, сколько объект: lv_obj_add_style
   сохраняет указатель, а не копию, поэтому делаем его static */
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

/* ---------- Вращение стрелки ---------- */

/* Сигнатура exec-колбэка в v9: (void *var, int32_t v) */
static void needle_anim_exec(void *var, int32_t v)
{
    lv_obj_set_style_transform_angle((lv_obj_t *)var, v, LV_PART_MAIN);
}

static void rotation_start(lv_obj_t *needle)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, needle);
    lv_anim_set_values(&a, 0, s_target_angle);
    lv_anim_set_duration(&a, 500);              /* v9: было lv_anim_set_time */
    lv_anim_set_playback_duration(&a, 500);     /* плавный возврат */
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&a, needle_anim_exec);
    lv_anim_start(&a);
    s_rotation_active = true;
}

void animate_needle(lv_obj_t *needle, float target_angle_deg)
{
    VU_ANIM_DEL(needle, NULL);   /* гасим любые анимации этой стрелки */
    s_target_angle = DEG(target_angle_deg);
    rotation_start(needle);
}

/* ---------- Мерцание при перегрузке ---------- */

static void blink_anim_exec(void *var, int32_t v)
{
    /* v=1 (конец цикла) — видимым, v=0 — прозрачным: объект в итоге остаётся видимым */
    lv_obj_set_style_opa((lv_obj_t *)var, v ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
}

void overload_blink_effect(lv_obj_t *obj)
{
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

/* Сигнатура custom_exec в v9: (lv_anim_t *, int32_t) */
static void vibrate_anim_exec(lv_anim_t *a, int32_t v)
{
    int32_t base   = (int32_t)(intptr_t)a->user_data;   /* базовый угол в 0,1 град */
    int32_t jitter = (v % 2) ? 5 : -5;                  /* ±0,5° = ±5 единиц */

    lv_obj_set_style_transform_angle((lv_obj_t *)a->var, base + jitter, LV_PART_MAIN);
}

static void vibrate_anim_end(lv_anim_t *a)
{
    lv_obj_t *needle = (lv_obj_t *)a->var;

    /* возвращаем стрелку точно в базовый угол */
    lv_obj_set_style_transform_angle(needle, (int32_t)(intptr_t)a->user_data, LV_PART_MAIN);

    /* если до вибрации крутилась основная анимация — возвращаем её */
    if (s_rotation_active) {
        rotation_start(needle);
    }
}

/* Базовый угол читаем из самого объекта, поэтому параметр больше не нужен */
void vibrate_needle(lv_obj_t *needle)
{
    int32_t base = lv_obj_get_style_transform_angle(needle, LV_PART_MAIN);

    /* конфликт анимаций: если вращение сейчас идёт — снимаем его,
       иначе обе анимации писали бы в один transform-угол и дрались бы за него */
    if (s_rotation_active) {
        VU_ANIM_DEL(needle, needle_anim_exec);
        s_rotation_active = false;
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
    lv_anim_set_completed_cb(&a, vibrate_anim_end);   /* в v9 ready_cb → completed_cb */
    lv_anim_start(&a);
}
