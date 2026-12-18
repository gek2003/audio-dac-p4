/**
 * @file vu_meter.h
 * @brief VU-метр на LVGL 9.2+ (ESP-IDF)
 *
 * Стрелка — lv_image: вращение через lv_image_set_rotation(),
 * точка вращения — lv_image_set_pivot() (задаётся в create_needle).
 * Спрайт стрелки должен иметь альфа-канал (ARGB8888 или A8),
 * иначе recolor и вращение не будут работать.
 */

#ifndef VU_METER_H
#define VU_METER_H

#include "lvgl.h"
#include <stdbool.h>

/* Углы в LVGL по-прежнему в единицах 0,1 градуса: DEG(90) = 900.
   С округлением, чтобы анимация не теряла последний шаг. */
#define VU_DEG(x)  ((int32_t)((x) * 10.0f + ((x) >= 0 ? 0.5f : -0.5f)))

/* Определения режимов */
typedef enum {
    VU_MODE_STEREO,
    VU_MODE_ANALOG,
    VU_MODE_MENU
} vu_mode_t;

/* Структура данных VU-метра */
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

void vu_meter_teardown(void);

/* Стили */
void add_glow_effect(lv_obj_t *obj);

/* ---------- Стрелка ---------- */

/**
 * Создаёт стрелку-картинку и выставляет точку вращения.
 * @param src       спрайт стрелки (горизонтальная, смотрит ВПРАВО = 0°);
 *                  формат с альфа-каналом: ARGB8888/A8, не indexed
 * @param base_x    координата оси прибора по X (контейнер)
 * @param base_y    координата оси прибора по Y
 * @return созданный объект lv_image
 */
lv_obj_t *create_needle(lv_obj_t *parent, const void *src,
                        int32_t base_x, int32_t base_y);

/**
 * Точечная подстройка оси вращения, если места по умолчанию
 * (левый край, середина по высоте) не подходят.
 */
void set_needle_pivot(lv_obj_t *needle, int32_t pivot_x, int32_t pivot_y);

/* ---------- Цвет стрелки ---------- */

/* Обычный цвет стрелки (recolor требует альфа-канал в спрайте).
   color — цвет подкраски, сила подкраски фиксируется на LV_OPA_60. */
void needle_set_normal_color(lv_obj_t *needle, lv_color_t color);

/* alarmed = true  — красная подкраска на полную силу (перегрузка);
   alarmed = false — возврат к обычному виду */
void needle_set_alarm_color(lv_obj_t *needle, bool alarmed);

/* ---------- Эффекты ---------- */

/* Бесконечный свип стрелки 0 <-> target_angle (в градусах).
   Прежде чем звать vibrate_needle(), не нужно ничего останавливать:
   вибрация сама снимет свип и возобновит его после колебаний. */
void animate_needle(lv_obj_t *needle, float target_angle);

/* Мерцание при перегрузке: 6 циклов мигания, стрелка краснеет
   в прозрачных фазах и возвращается к обычному цвету в конце. */
void overload_blink_effect(lv_obj_t *obj);

/* Быстрая вибрация стрелки вокруг текущего угла (±0,5°).
   Базовый угол читается из самого объекта. */
void vibrate_needle(lv_obj_t *needle);

/* ---------- Винтажные индикаторы (отдельный полноэкранный режим «VU») ---------- */

/* Порядок стилей (переключение по тапу, хранится в NVS):
   1 — Accuphase (E-800S): светлая шампань-панель с бирюзовым логотипом,
       чёрное окно прибора, белые цифры, красная зона ровно от «0»,
       светлая стрелка, ГОРИЗОНТАЛЬНАЯ пологая дуга;
   2 — Янтарная лампа; 3 — кремовый Douk Audio. */
typedef enum {
    VU_THEME_ACCUPHASE = 0,
    VU_THEME_AMBER,
    VU_THEME_CREAM_DOUK,
    VU_THEME_COUNT
} vu_theme_t;

/** Крупный винтажный индикатор; возвращает объект стрелки (lv_image),
 *  совместимый с needle_set_alarm_color / overload_blink_effect. */
lv_obj_t *create_vintage_vu_dial(lv_obj_t *parent, const char *ch_label,
                                 int32_t x, int32_t y, int32_t w, int32_t h);

/** Лицевая панель в стиле Accuphase: шампань-фон, бирюзовый логотип
 *  «Accuphase» сверху и строка портов снизу. Создавать ДО приборов
 *  (панель служит фоном). Шрифты передаются из ui.c — там они static.
 *  При смене темы панель перекрашивается вместе с приборами. */
lv_obj_t *vu_panel_create(lv_obj_t *parent, const lv_font_t *logo_font,
                          const lv_font_t *sub_font);

/** Угол стрелки в градусах: -33.0 (левый упор) .. +33.0 (правый упор). */
void set_vintage_needle_angle(lv_obj_t *needle, float angle_deg);

/** Переключение стиля (с сохранением в NVS) и чтение текущего. */
void vu_set_theme(vu_theme_t theme);
vu_theme_t vu_get_theme(void);

#endif /* VU_METER_H */
