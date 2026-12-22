#pragma once
#include "lvgl.h"
/* Страница «Ассистент»: статус сессии, поля URL/токена (с экранной клавиатурой
 * через ui_pub_textarea из патча), кнопки Подключить и Разбудить (PTT). */
void ui_ai_page_build(lv_obj_t *parent);
