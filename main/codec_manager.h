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
    CODEC_ROLE_AI,          /* ES8311 — DAC ИИ-тракта (OUTP/OUTN; 0x18 при CE=GND, иначе 0x19) */
    CODEC_ROLE_AI_MIC,      /* ES7210 — микрофонный ADC ИИ-тракта (SDOUT->GPIO11, 0x40) */
    CODEC_ROLE_EMOS,        /* PCM5102 — ЭМОС, чистый I2S-приёмник, без I2C */
    CODEC_ROLE_COUNT
} codec_role_t;

typedef struct {
    const char  *name;
    uint8_t      i2c_addr;
    codec_role_t role;
    bool         present;
} codec_slot_t;

esp_err_t codec_manager_init(i2c_master_bus_handle_t bus);
const codec_slot_t *codec_find(codec_role_t role);
const codec_slot_t *codec_music_out(void);

#ifdef __cplusplus
}
#endif
