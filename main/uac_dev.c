#include "uac_dev.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "usb_device_uac.h"
#include "i2s_out.h"
#include "es9039q2m_esp32p4_driver.h"

#define UAC_SVC_STACK 4096
static const char *TAG = "uac_dev";
static SemaphoreHandle_t s_req;
static volatile int s_pend_vol;
static volatile bool s_pend_mute;
static volatile bool s_active;

bool uac_dev_active(void) { return s_active; }

static esp_err_t uac_output(uint8_t *buf, size_t len, void *arg) {
    if (!s_active) return 0;              // short frame -> host backs off
    (void)i2s_out_write(buf, len);        // R6: arbitration with MSC/adc:// at integration
    return len;
}

static void uac_volume(uint32_t percent, void *arg) {
    // внимание: тип расширен до uint32_t — сужение на входе в вашу логику делайте сами
    s_pend_vol = (int)percent;
    xSemaphoreGive(s_req);                // applied from uac_svc, NOT from USB context
}

static void uac_mute(uint32_t on, void *arg) {
    s_pend_mute = on != 0;
    xSemaphoreGive(s_req);
}

static void uac_svc(void *arg) {
    (void)arg;
    for (;;) {
        if (xSemaphoreTake(s_req, portMAX_DELAY)) {
            float db = (float)s_pend_vol / 2.0f - 50.0f;  // 1%% = 0.5 dB, range -50..0 dB
            if (db < -127.5f) db = -127.5f;
            if (db > 0.0f)    db = 0.0f;
            es9039_set_volume_db(db);
            es9039_mute(s_pend_mute);
        }
    }
}

esp_err_t uac_dev_init(void) {
    s_req = xSemaphoreCreateBinary();
    configASSERT(s_req);
    uac_device_config_t cfg = {
        .skip_tinyusb_init = true,   // композит MSC+UAC2: TinyUSB стартуем сами
        .spk_itf_num = 1,
        .output_cb   = uac_output,
        .input_cb    = NULL,         // микрофона нет — проверим по 1.3.2, допускается ли NULL
        .set_mute_cb = uac_mute,
        .set_volume_cb = uac_volume,
        // spk_ch_num и sample_rate в 1.3.2 в конфиге нет: каналы и частоты
        // фиксируются в дескрипторе (uac_descriptors.h / Kconfig компонента)
    };
    esp_err_t err = uac_device_init(&cfg);   // R3: exact install-call name in 1.3.2
    if (err != ESP_OK) { ESP_LOGE(TAG, "uac_device_install: %s", esp_err_to_name(err)); return err; }
      xTaskCreate(uac_svc, "uac_svc", UAC_SVC_STACK, NULL, 5, NULL);
    ESP_LOGI(TAG, "UAC2 stage 1 up: composite with MSC, 48000 Hz (fixed)");
    return ESP_OK;
}
