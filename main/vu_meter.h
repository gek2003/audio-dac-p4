#ifndef VU_METER_H
#define VU_METER_H

#include "lvgl.h"
#include "audio_pipeline.h"
#include "esp_log.h"

// Определения режимов
typedef enum {
    VU_MODE_STEREO,
    VU_MODE_ANALOG,
    VU_MODE_MENU
} vu_mode_t;

// Структура данных VU-метра
typedef struct {
    lv_obj_t *container;
    lv_obj_t *left_meter;
    lv_obj_t *right_meter;
    lv_obj_t *needle_left;
    lv_obj_t *needle_right;
    
    vu_mode_t current_mode;
    float calibration_factor_left;
    float calibration_factor_right;
    float needle_angle_left;
    float needle_angle_right;
    
    void *data_buffer;
} vu_meter_t;

// Прототипы функций
void vu_meter_create(void);
void vu_meter_update_ui(void);
void vu_meter_update_levels(float left, float right);
void vu_meter_handle_click(lv_event_t *e);
void vu_meter_tick(lv_timer_t *timer);
void vu_meter_cleanup(void);
void handle_errors(void);
void on_audio_levels(float left, float right);

// Инициализация системы
void init_vu_meter_system(void);

// Сохранение настроек
void save_vu_settings(void);
void load_vu_settings(void);

// Обновленные стили
void init_styles(void);
void add_glow_effect(lv_obj_t *obj);

// Эффекты
void animate_needle(lv_obj_t *needle, float target_angle);
void overload_blink_effect(lv_obj_t *obj);
void vibrate_needle(lv_obj_t *needle);

#endif // VU_METER_H