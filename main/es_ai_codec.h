#pragma once
#include "esp_err.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ИИ-тракт: ES8311 (DAC) + ES7210 (ADC) на I2S1.
 * Пины по схеме платы: MCLK=GPIO13, SCLK=GPIO12, LRCK=GPIO10,
 * DSDIN (в ES8311)=GPIO9, SDOUT (из ES7210)=GPIO11 (этап 2 — захват). */
esp_err_t es_ai_codec_init(i2c_master_bus_handle_t bus);

void es_ai_assist_write(const int16_t *mono48k, int n);

#ifdef __cplusplus
}
#endif
