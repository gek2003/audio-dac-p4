#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Роли аудио-трактов */
typedef enum {
    CODEC_ROLE_MUSIC = 0,   /* ES9039Q2M — Hi-Fi выход (внешний DAC, 0x48) */
    CODEC_ROLE_AI,          /* ES8311 — распаян: выход + микрофон для ИИ (0x40) */
    CODEC_ROLE_EMOS,        /* PCM5102 — ЭМОС, чистый I2S-приёмник, без I2C */
    CODEC_ROLE_COUNT
} codec_role_t;

typedef struct {
    const char  *name;
    uint8_t      i2c_addr;  /* 0 => устройства на шине I2C нет (PCM5102) */
    codec_role_t role;
    bool         present;   /* заполняется пробой при старте */
} codec_slot_t;

/* Проба всех слотов. bus — уже созданная шина I2C master. */
esp_err_t codec_manager_init(i2c_master_bus_handle_t bus);

/* Слот по роли; если устройство не найдено — NULL. */
const codec_slot_t *codec_find(codec_role_t role);

/* Выход для музыки: ES9039Q2M, если отвечает; иначе PCM5102; иначе NULL. */
const codec_slot_t *codec_music_out(void);

#ifdef __cplusplus
}
#endif
