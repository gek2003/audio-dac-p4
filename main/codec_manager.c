#include "codec_manager.h"
#include "esp_log.h"

static const char *TAG = "codec_mgr";

static codec_slot_t s_slots[CODEC_ROLE_COUNT] = {
    { "ES9039Q2M", 0x48, CODEC_ROLE_MUSIC,  false }, /* Hi-Fi музыка (внешний DAC) */
    { "ES8311",    0x18, CODEC_ROLE_AI,     false }, /* DAC ИИ-тракта; CE через R69 -> 0x18, иначе 0x19 */
    { "ES7210",    0x40, CODEC_ROLE_AI_MIC, false }, /* микрофонный ADC; AD1=AD0=GND -> 0x40 */
    { "PCM5102",   0x00, CODEC_ROLE_EMOS,   false }, /* ЭМОС: моно <=300 Гц, без I2C */
};

static bool probe_addr(i2c_master_bus_handle_t bus, uint8_t addr)
{
    return i2c_master_probe(bus, addr, 50) == ESP_OK;
}

esp_err_t codec_manager_init(i2c_master_bus_handle_t bus)
{
    if (!bus) return ESP_ERR_INVALID_ARG;

    for (int i = 0; i < CODEC_ROLE_COUNT; i++) {
        codec_slot_t *s = &s_slots[i];
        if (s->i2c_addr == 0) continue;
        s->present = probe_addr(bus, s->i2c_addr);
        /* ES8311: адрес зависит от пина CE — пробуем альтернативу 0x19 */
        if (s->role == CODEC_ROLE_AI && !s->present && probe_addr(bus, 0x19)) {
            s->i2c_addr = 0x19;
            s->present = true;
        }
    }

    for (int i = 0; i < CODEC_ROLE_COUNT; i++) {
        const codec_slot_t *s = &s_slots[i];
        if (s->i2c_addr != 0) {
            ESP_LOGI(TAG, "%-10s @0x%02X: %s", s->name, s->i2c_addr,
                     s->present ? "OK" : "not present");
        } else {
            ESP_LOGI(TAG, "%-10s (I2S only): %s", s->name,
                     s->present ? "OK" : "not connected");
        }
    }
    return ESP_OK;
}

const codec_slot_t *codec_find(codec_role_t role)
{
    if ((int)role < 0 || role >= CODEC_ROLE_COUNT) return NULL;
    return s_slots[role].present ? &s_slots[role] : NULL;
}

const codec_slot_t *codec_music_out(void)
{
    return codec_find(CODEC_ROLE_MUSIC);
}
