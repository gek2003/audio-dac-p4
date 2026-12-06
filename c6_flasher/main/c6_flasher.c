#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_loader.h"
#include "esp32_port.h"

static const char *TAG = "c6_flasher";

#define FLASH_TX_PIN     GPIO_NUM_3    // P4 TX  -> J7 RX
#define FLASH_RX_PIN     GPIO_NUM_5    // P4 RX  <- J7 TX
#define FLASH_BOOT_PIN   GPIO_NUM_2    // P4     -> J7 IO9
#define FLASH_RESET_PIN  GPIO_NUM_54   // C6 EN — уже разведено на плате

extern const uint8_t fw_start[] asm("_binary_network_adapter_esp32c6_bin_start");
extern const uint8_t fw_end[]   asm("_binary_network_adapter_esp32c6_bin_end");

static void out_pin(gpio_num_t pin)
{
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, 1);
}

static void pulse_reset(void)
{
    gpio_set_level(FLASH_RESET_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(FLASH_RESET_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(150));
}

static void dump_line(const uint8_t *d, int m)
{
    char hex[4 * 64 + 1] = {0};
    char txt[64 + 1] = {0};
    for (int k = 0; k < m; k++) {
        sprintf(hex + 4 * k, "%02X ", d[k]);
        txt[k] = (d[k] >= 0x20 && d[k] < 0x7F) ? d[k] : '.';
    }
    ESP_LOGI(TAG, "  %s", hex);
    ESP_LOGI(TAG, "  |%s|", txt);
}

static void diag_listen(const char *label, int ms)
{
    uint8_t buf[512];
    size_t total = 0;
    int64_t deadline = esp_timer_get_time() + ms * 1000LL;
    ESP_LOGI(TAG, "%s: слушаю UART1 %d мс...", label, ms);
    while (esp_timer_get_time() < deadline) {
        int n = uart_read_bytes(UART_NUM_1, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (n > 0) {
            total += n;
            for (int i = 0; i < n; i += 64) {
                int m = (n - i > 64) ? 64 : (n - i);
                dump_line(buf + i, m);
            }
        }
    }
    if (total == 0)
        ESP_LOGW(TAG, "  тишина за %d мс", ms);
}

void app_main(void)
{
    const size_t fw_size = fw_end - fw_start;
    ESP_LOGI(TAG, "Образ C6: %zu байт", fw_size);

    /* Тест C: EN держим в единице, GPIO2 не трогаем — C6 стартует как получится */
    gpio_reset_pin(FLASH_RESET_PIN);
    gpio_set_direction(FLASH_RESET_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(FLASH_RESET_PIN, 1);

    uart_config_t cfg = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_param_config(UART_NUM_1, &cfg);
    uart_set_pin(UART_NUM_1, FLASH_TX_PIN, FLASH_RX_PIN,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    uart_driver_install(UART_NUM_1, 2048, 0, 0, NULL, 0);

    diag_listen("C (холодный старт, без вмешательства)", 5000);

    out_pin(FLASH_BOOT_PIN);
    gpio_set_level(FLASH_BOOT_PIN, 0);
    pulse_reset();
    diag_listen("A (boot=0, download)", 5000);

    gpio_set_level(FLASH_BOOT_PIN, 1);
    pulse_reset();
    diag_listen("B (boot=1, обычный старт)", 15000);

    uart_driver_delete(UART_NUM_1);
    ESP_LOGI(TAG, "Диагностика завершена, продолжаю цикл подключения");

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
    ESP_LOGI(TAG, "C6 в download-режиме. Пишу прошивку на 0x0 (~3-5 минут)...");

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
