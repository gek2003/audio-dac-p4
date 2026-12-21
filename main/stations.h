/* stations.h — встроенный список радиостанций + NVS-хранение.
 *
 * Список переживет перепрошивку: хранится в NVS-разделе. При первом старте
 * (ключ "stations" отсутствует) сеются пресеты из stations.c — далее NVS
 * правится только пользователем (Web-UI / UI).
 */
#pragma once

#include <stdint.h>

#define STATIONS_MAX 32   /* 24К NVS: блоб 1+32*320 = 10.3 КБ — влезает */

typedef struct {
    char name[64];
    char url[256];
} station_t;

int          stations_count(void);
const station_t *stations_get(int idx);
int          stations_add(const char *name, const char *url); /* -1 нет url, -2 дубликат, -3 переполнение */
void         stations_remove(int idx);
const char  *stations_name_from_url(const char *url);
void         stations_load(void); /* вызвать из таска LVGL на старте/первом входе в Радио */
