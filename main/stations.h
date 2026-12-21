/**
 * @file stations.h
 * @brief Список радиостанций: пресеты + NVS.
 *
 * API совместим с исходным кодом проекта (ui.c, web_ctrl.c не трогаем):
 *   - тип station_t {name[64], url[255]};
 *   - stations_add(name, url)              -> int (индекс или <0)
 *   - stations_remove(idx)                 -> esp_err_t (ESP_OK / ESP_ERR_NOT_FOUND)
 *   - stations_get(idx)                    -> const station_t* или NULL
 *   - stations_count()                     -> int
 *   - stations_load()                      -> void (при старте; сеет пресеты при пустом NVS)
 */

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#define STATIONS_MAX 32

typedef struct {
    char name[64];
    char url[256];
} station_t;

void         stations_load(void);
int          stations_count(void);
const station_t *stations_get(int idx);
int          stations_add(const char *name, const char *url);
esp_err_t    stations_remove(int idx);
