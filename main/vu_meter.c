#include "vu_meter.h"
#include "lvgl/lvgl.h"
#include "lvgl/lv_color.h"  // Добавлен для цветов
#include <math.h>           // Добавлен для математических функций
#include "nvs_flash.h"
#include "esp_log.h"
#include "audio_pipeline.h"

static const char *TAG = "VU_METER";
static vu_meter_t vu_meter;

// Стили
static lv_style_t style_stereo;
static lv_style_t style_analog;

// Инициализация стилей
static void init_styles(void) {
    lv_style_init(&style_stereo);
    lv_style_set_bg_color(&style_stereo, LV_COLOR_BLACK);
    lv_style_set_border_width(&style_stereo, 2);
    lv_style_set_border_color(&style_stereo, LV_COLOR_GRAY);
    
    lv_style_init(&style_analog);
    lv_style_set_bg_color(&style_analog, LV_COLOR_DARK_GRAY);
    lv_style_set_border_width(&style_analog, 0);
    lv_style_set_radius(&style_analog, 5);
}

// Создание VU-метра
void vu_meter_create(void) {
    vu_meter.container = lv_obj_create(lv_scr_act());
    // Использовать правильные функции LVGL
    lv_obj_set_size(vu_meter.container, LV_PCT(100), LV_PCT(100));
    
    // Левый индикатор
    vu_meter.left_meter = lv_img_create(vu_meter.container);
    lv_obj_set_size(vu_meter.left_meter, 150, 200);
    lv_obj_set_pos(vu_meter.left_meter, 50, 50);
    
    // Правый индикатор
    vu_meter.right_meter = lv_img_create(vu_meter.container);
    lv_obj_set_size(vu_meter.right_meter, 150, 200);
    lv_obj_set_pos(vu_meter.right_meter, 300, 50);
    
    // Стрелки
    vu_meter.needle_left = lv_img_create(vu_meter.left_meter);
    vu_meter.needle_right = lv_img_create(vu_meter.right_meter);
    
    vu_meter.current_mode = VU_MODE_STEREO;
    
    // Обработчик кликов
    lv_obj_add_event_cb(vu_meter.container, vu_meter_handle_click, LV_EVENT_CLICKED, NULL);
    
    // Таймер обновления
    lv_timer_create(vu_meter_tick, 100, NULL);
}

// Обновление уровней
void vu_meter_update_levels(float left, float right) {
    vu_meter.left_level = left;
    vu_meter.right_level = right;
    
    // Конвертация уровня в угол
    vu_meter.needle_angle_left = map_value(left, -60.0, 0.0, 0.0, 90.0);
    vu_meter.needle_angle_right = map_value(right, -60.0, 0.0, 0.0, 90.0);
}

// Обработка клика
static void vu_meter_handle_click(lv_event_t *e) {
    lv_obj_t *obj = lv_event_get_target(e);
    switch(vu_meter.current_mode) {
        case VU_MODE_STEREO:
            vu_meter.current_mode = VU_MODE_ANALOG;
            break;
            
        case VU_MODE_ANALOG:
            vu_meter.current_mode = VU_MODE_MENU;
            break;
            
        case VU_MODE_MENU:
            vu_meter.current_mode = VU_MODE_STEREO;
            break;
    }
    
    vu_meter_update_ui();
}

void vu_meter_update_ui(void) {
    switch(vu_meter.current_mode) {
        case VU_MODE_STEREO:
            lv_obj_add_style(vu_meter.container, &style_stereo, LV_PART_MAIN);
            lv_obj_set_visible(vu_meter.left_meter, true);
            lv_obj_set_visible(vu_meter.right_meter, true);
            break;
            
        case VU_MODE_ANALOG:
            lv_obj_add_style(vu_meter.container, &style_analog, LV_PART_MAIN);
            // Применение эффектов для аналогового режима
            add_glow_effect(vu_meter.left_meter);
            add_glow_effect(vu_meter.right_meter);
            break;
            
        case VU_MODE_MENU:
            // Логика отображения меню
            break;
    }
}

// Функция таймера
static void vu_meter_tick(lv_timer_t *timer) {
    static float last_angle_left = 0;
    static float last_angle_right = 0;
    
    // Плавный переход к новому положению
    last_angle_left += (vu_meter.needle_angle_left - last_angle_left) * 0.1;
    last_angle_right += (vu_meter.needle_angle_right - last_angle_right) * 0.1;
    
    // Поворот стрелок
    lv_obj_set_angle(vu_meter.needle_left, last_angle_left);
    lv_obj_set_angle(vu_meter.needle_right, last_angle_right);
    
    // Обновление экрана
    lv_refr_period_set(10);
}

// Сохранение настроек
void save_vu_settings(void) {
    nvs_handle handle;
    nvs_open("dac", NVS_READWRITE, &handle);
    
    // Использовать правильные функции NVS
    nvs_set_i8(handle, "vu_mode", vu_meter.current_mode);
    nvs_set_f32(handle, "cal_factor_left", vu_meter.calibration_factor_left);
    nvs_set_f32(handle, "cal_factor_right", vu_meter.calibration_factor_right);
    
    nvs_commit(handle);
    nvs_close(handle);
}

// Загрузка настроек
void load_vu_settings(void) {
    nvs_handle handle;
    nvs_open("dac", NVS_READWRITE, &handle);
    
    int8_t mode;
    float cal_left = 1.0;
    float cal_right = 1.0;
    
    nvs_get_i8(handle, "vu_mode", &mode);
    nvs_get_f32(handle, "cal_factor_left", &cal_left);
    nvs_get_f32(handle, "cal_factor_right", &cal_right);
    
    vu_meter.current_mode = (vu_mode_t)mode;
    vu_meter.calibration_factor_left = cal_left;
    vu_meter.calibration_factor_right = cal_right;
    
    nvs_close(handle);
}

// Функция маппинга значений
float map_value(float x, float in_min, float in_max, float out_min, float out_max) {
    return (x - in_min) * (out_max - out_min) / (in_max - in_min) + out_min;
}

// Расчет RMS
float calculate_rms(float *samples, int count) {
    float sum = 0;
    for(int i = 0; i < count; i++) {
        sum += samples[i] * samples[i];
    }
    return 20 * log10(sqrt(sum / count));
}

// Инициализация системы
void init_vu_meter_system(void) {
    // Инициализация NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erasing");
        nvs_flash_erase();
        ret = nvs_flash_init();
    }
    
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize NVS");
        return;
    }

    // Инициализация стилей
    init_styles();
    
    // Создание компонентов
    vu_meter_create();
    
    // Загрузка настроек
    load_vu_settings();
    
    // Добавление эффектов
    add_glow_effect(vu_meter.container);
    
    // Подписка на события
    lv_timer_create(vu_meter_tick, 100, NULL);  // Исправить сигнатуру
    
    // Интеграция с аудио-системой
    audio_pipeline_add_listener(AUDIO_EVENT_LEVELS, on_audio_levels);
}

// Обработчик уровней звука
void on_audio_levels(float left, float right) {
    // Применение калибровочных коэффициентов
    left *= vu_meter.calibration_factor_left;
    right *= vu_meter.calibration_factor_right;
    
    vu_meter_update_levels(left, right);
}

// Функция калибровки
void calibrate_vu_meters(float reference_level) {
    vu_meter.calibration_factor_left *= reference_level;
    vu_meter.calibration_factor_right *= reference_level;
    
    save_calibration_factors();
}

// Сохранение калибровочных коэффициентов
void save_calibration_factors(void) {
    nvs_handle handle;
    nvs_open("dac", NVS_READWRITE, &handle);
    
    nvs_set_f32(handle, "cal_factor_left", vu_meter.calibration_factor_left);
    nvs_set_f32(handle, "cal_factor_right", vu_meter.calibration_factor_right);
    
    nvs_commit(handle);
    nvs_close(handle);
}

// Функция уничтожения
void vu_meter_destroy(void) {
    lv_obj_del(vu_meter.container);
    
    // Очистка ресурсов
    vu_meter.container = NULL;
    vu_meter.left_meter = NULL;
    vu_meter.right_meter = NULL;
    vu_meter.needle_left = NULL;
    vu_meter.needle_right = NULL;
}

// Функция очистки ресурсов
void vu_meter_cleanup(void) {
    // Удаление таймера
    lv_timer_del(vu_meter_tick);
    
    // Освобождение памяти
    if (vu_meter.data_buffer) {
        free(vu_meter.data_buffer);
        vu_meter.data_buffer = NULL;
    }
    
    // Удаление объектов LVGL
    lv_obj_del(vu_meter.container);
}

// Функция выхода из системы
void vu_meter_exit(void) {
    // Сохранение настроек
    save_vu_settings();
    
    // Очистка ресурсов
    vu_meter_cleanup();
    
    // Сброс структуры
    memset(&vu_meter, 0, sizeof(vu_meter));
}

// Обработчик ошибок
void handle_errors(void) {
    if (audio_pipeline_is_error()) {
        ESP_LOGE(TAG, "Ошибка в аудио-пайплайне");
        vu_meter_reset();
    }
    
    if (lv_task_get_delayed()) {
        ESP_LOGW(TAG, "Задержки в работе UI");
    }
}

// Функция сброса системы
void vu_meter_reset(void) {
    vu_meter.left_level = 0.0;
    vu_meter.right_level = 0.0;
    
    vu_meter.needle_angle_left = 0.0;
    vu_meter.needle_angle_right = 0.0;
    
    vu_meter_update_ui();
}

// Функция диагностики
void check_system(void) {
    ESP_LOGI(TAG, "Проверка системы VU-метров");
    ESP_LOGI(TAG, "Текущий режим: %d", vu_meter.current_mode);
    ESP_LOGI(TAG, "Уровень левого канала: %.2f dB", vu_meter.left_level);
    ESP_LOGI(TAG, "Уровень правого канала: %.2f dB", vu_meter.right_level);
}

// Интеграция с основным приложением
void app_init_vu_meter(void) {
    // Инициализация NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erasing");
        nvs_flash_erase();
        nvs_flash_init();
    }
    
    // Загрузка настроек
    load_vu_settings();
    
    // Создание компонентов
    vu_meter_create();
    
    // Добавление эффектов
    add_glow_effect(vu_meter.container);
    
    // Подписка на события
    lv_timer_create(vu_meter_tick, 100, NULL);
    
    // Интеграция с аудио-системой
    audio_pipeline_add_listener(AUDIO_EVENT_LEVELS, on_audio_levels);
}

// Функция выхода
void app_deinit_vu_meter(void) {
    // Сохранение настроек
    save_vu_settings();
    
    // Уничтожение компонентов
    vu_meter_destroy();
    
    // Очистка ресурсов
    cleanup_resources();
}

// Очистка ресурсов
void cleanup_resources(void) {
    // Удаление таймера
    lv_timer_del(vu_meter_tick);
    
    // Освобождение памяти
    if (vu_meter.data_buffer) {
        free(vu_meter.data_buffer);
        vu_meter.data_buffer = NULL;
    }
}

// Обработка ошибок системы
void handle_system_errors(void) {
    if (audio_pipeline_is_error()) {
        ESP_LOGE(TAG, "Ошибка в аудио-пайплайне");
        vu_meter_reset();
    }
    
    if (lv_task_get_delayed()) {
        ESP_LOGW(TAG, "Задержки в работе UI");
    }
}
