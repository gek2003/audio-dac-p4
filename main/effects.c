#include "vu_meter.h"
#include "lvgl/lvgl.h"
#include "lvgl/lv_color.h"
#include <math.h>
#include "nvs_flash.h"
#include "esp_log.h"

// Функция добавления эффекта свечения
void add_glow_effect(lv_obj_t *obj) {
    lv_style_t style;
    lv_style_init(&style);
 
    // Настройка тени для эффекта свечения
    lv_style_set_shadow_width(&style, 10);
    // Использовать правильные константы
    lv_style_set_shadow_color(&style, LV_COLOR_MAKE(255, 255, 0));  // Вместо LV_COLOR_YELLOW
    lv_style_set_shadow_spread(&style, 5);
    lv_style_set_shadow_opacity(&style, 150);
    
    // Добавление стиля к объекту
    lv_obj_add_style(obj, &style, LV_PART_MAIN);
}

// Анимация поворота стрелок
static void needle_anim_exec(lv_anim_t *a, void *value) {
    float *angle = (float *)value;
    lv_obj_set_angle(a->var, *angle);
}

void animate_needle(lv_obj_t *needle, float target_angle) {
    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, needle);
    lv_anim_set_time(&a, 500);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_custom_exec(&a, needle_anim_exec);
    lv_anim_set_values(&a, &target_angle, &target_angle);
    lv_anim_start(&a);
}

// Обработчик анимации
// Исправить сигнатуру анимаций
static void needle_anim_exec(lv_anim_t *a, void *value) {
    float *angle = (float *)value;
    lv_obj_set_angle(a->var, *angle);
}

// Эффект мерцания при перегрузке
void overload_blink_effect(lv_obj_t *obj) {
    static lv_anim_t a;
    
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_time(&a, 100);
    lv_anim_set_repeat_cnt(&a, 3);
    lv_anim_set_custom_exec(&a, blink_anim_exec);
    lv_anim_start(&a);
}

// Обработчик мерцания
static void blink_anim_exec(lv_anim_t *a, void *value) {
    lv_obj_t *obj = (lv_obj_t *)a->var;
    static bool is_opaque = true;
    
    if(is_opaque) {
        lv_obj_set_style_local(obj, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_TRANSP, LV_OPA_PROP);
    } else {
        lv_obj_set_style_local(obj, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_COVER, LV_OPA_PROP);
    }
    
    is_opaque = !is_opaque;
}

// Эффект вибрации стрелки
void vibrate_needle(lv_obj_t *needle) {
    static lv_anim_t a;
    
    lv_anim_init(&a);
    lv_anim_set_var(&a, needle);
    lv_anim_set_time(&a, 50);
    lv_anim_set_repeat_cnt(&a, 5);
    lv_anim_set_custom_exec(&a, vibrate_anim_exec);
    lv_anim_start(&a);
}

// Обработчик вибрации
static void vibrate_anim_exec(lv_anim_t *a, void *value) {
    lv_obj_t *needle = (lv_obj_t *)a->var;
    float current_angle = lv_obj_get_angle(needle);
    
    if(rand() % 2) {
        lv_obj_set_angle(needle, current_angle + 0.5);
    } else {
        lv_obj_set_angle(needle, current_angle - 0.5);
    }
}
