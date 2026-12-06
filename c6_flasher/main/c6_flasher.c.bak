#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_loader.h"
#include "esp32_port.h"

static const char *TAG = "c6_flasher";

// Если в основном проекте GPIO4/5/2 заняты I2S — замените здесь
#define FLASH_TX_PIN     GPIO_NUM_3    // P4 TX  -> J7 RX  (GPIO4 занят automute DAC)
#define FLASH_RX_PIN     GPIO_NUM_5    // P4 RX  <- J7 TX
#define FLASH_BOOT_PIN   GPIO_NUM_2    // P4     -> J7 IO9 (boot C6)
#define FLASH_RESET_PIN  GPIO_NUM_54   // C6 EN — уже разведено на плате

extern const uint8_t fw_start[] asm("_binary_network_adapter_esp32c6_bin_start");
extern const uint8_t fw_end[]   asm("_binary_network_adapter_esp32c6_bin_end");

void app_main(void)
{
    const size_t fw_size = fw_end - fw_start;
    ESP_LOGI(TAG, "Образ C6: %zu байт", fw_size);

    esp32_port_t port = {
        .port.ops = &esp32_uart_ops,
        .baud_rate = 115200,
        .uart_port = UART_NUM_1,
        .uart_rx_pin = FLASH_RX_PIN,
        .uart_tx_pin = FLASH_TX_PIN,
        .reset_pin = FLASH_RESET_PIN,
        .boot_pin = FLASH_BOOT_PIN,
    };

    esp_loader_t loader;
    if (esp_loader_init_serial(&loader, &port.port) != ESP_LOADER_SUCCESS) {
        ESP_LOGE(TAG, "UART не инициализировался");
        return;
    }

    esp_loader_connect_args_t connect_args = ESP_LOADER_CONNECT_DEFAULT();
    int i;
    for (i = 1; i <= 5; i++) {
        ESP_LOGI(TAG, "Подключение к C6, попытка %d...", i);
        if (esp_loader_connect(&loader, &connect_args) == ESP_LOADER_SUCCESS) break;
        ESP_LOGW(TAG, "Нет ответа: проверьте провода TX<->RX, GND, IO9");
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    if (i > 5) {
        ESP_LOGE(TAG, "C6 не отвечает на 115200 — прошивка прервана");
        return;
    }
    ESP_LOGI(TAG, "C6 в download-режиме. Пишу прошивку на 0x0 (это займёт ~3-5 минут)...");

    esp_loader_flash_cfg_t flash_cfg = {
        .offset = 0x0,
        .image_size = fw_size,
        .block_size = 4096,
    };
    if (esp_loader_flash_start(&loader, &flash_cfg) != ESP_LOADER_SUCCESS) {
        ESP_LOGE(TAG, "esp_loader_flash_start: ошибка");
        return;
    }

    size_t offset = 0, step = fw_size / 10;
    while (offset < fw_size) {
        size_t chunk = fw_size - offset;
        if (chunk > flash_cfg.block_size) chunk = flash_cfg.block_size;
        if (esp_loader_flash_write(&loader, &flash_cfg,
                (void *)(fw_start + offset), chunk) != ESP_LOADER_SUCCESS) {
            ESP_LOGE(TAG, "Ошибка записи на смещении %zu", offset);
            return;
        }
        offset += chunk;
        if (offset == fw_size || offset / step != (offset - chunk) / step)
            ESP_LOGI(TAG, "Прогресс: %zu/%zu (%d%%)", offset, fw_size,
                     (int)(offset * 100 / fw_size));
    }

    if (esp_loader_flash_finish(&loader, &flash_cfg) != ESP_LOADER_SUCCESS) {
        ESP_LOGE(TAG, "esp_loader_flash_finish: ошибка");
        return;
    }

    ESP_LOGI(TAG, "ГОТОВО: прошивка 3.1.0 записана в C6 по адресу 0x0");
    ESP_LOGI(TAG, "Снимите провода и нажмите RESET на плате");
}
