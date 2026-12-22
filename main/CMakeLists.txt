# ============================================================================
#  main/CMakeLists.txt — ESP32-P4 + Arvin DAC (ES9039Q2M), ESP-IDF v6.1
#
#  В v6 компонент "driver" не тянет периферию по умолчанию —
#  esp_driver_i2c / esp_driver_gpio / esp_driver_i2s перечислены явно.
#
#  Wi-Fi: на P4 стандартный esp_wifi.h предоставляется esp_wifi_remote
#  (радио на ESP32-C6 через ESP-Hosted по SDIO). Сам esp_hosted тянется
#  как транзитивная зависимость esp_wifi_remote (см. idf_component.yml).
#
#  Декодеры: esp_audio_codec (MP3, FLAC, AAC, OGG, WAV) — managed-компонент
#  Espressif. FLAC требует PSRAM-буферы (P4 — ок, CONFIG_SPIRAM=y).
#
#  Сетевые источники (файлы с ПК/NAS и интернет-радио) — один и тот же стек:
#  esp_http_client (+ esp-tls для https) -> esp_audio_codec -> PCM -> I²S.
#
# FIR-модуль ES9039Q2M: es9039_fir.c + es9039_fir_coeff.c (коэффициенты
# генерируются tools/gen_fir_coeffs.py).
# UI: ui.c (LVGL, EN/RU) + ui_display.c (HX8394/MIPI-DSI) + ui_touch.c (GT911).
# ============================================================================

# P4d/P2-13: bench-тесты DSP (phono_dsp_test.c) собираются по флагу
# CONFIG_PHONO_DSP_TEST (main/Kconfig.projbuild, дефолт y — поведение прежнее;
# выключение убирает ~7 КБ из прошивки). Вызовов phono_run_all_tests() в коде нет.

set(PHONO_TEST_SRC "")
if(CONFIG_PHONO_DSP_TEST)
    list(APPEND PHONO_TEST_SRC "phono_dsp_test.c")
endif()

idf_component_register(
    SRCS uac_dev.c
        "es9039q2m_esp32p4_driver.c"
        "es9039_fir.c"
        "es9039_fir_coeff.c"
        "decoder.c"
        "codec_manager.c"     # опрос аудио-слотов по I2C (P2-15)
        "es_ai_codec.c"       # ИИ-тракт: ES8311 (DAC) на I2S1, GPIO13/12/10/9
        "i2s_out.c"
        "http_source.c"
        "wifi_connect.c"
        "sd_card.c"
        "playlist.c"
        "meta.c"
        "stations.c"
        "dsd_dec.c"
        "usb_msc.c"
        "phono_adc.c"
        ${PHONO_TEST_SRC}
        "dst_dec.c"
        "dsd_native.c"
        "web_ctrl.c"          # веб-пульт: HTTP-сервер порт 80
        "dlna_renderer.c"     # DLNA: SSDP+SOAP (P2-8)
        "dlna_hooks.c"        # DLNA: адаптер к аудиоконвейеру (P2-8)
        "ota_upd.c"           # OTA-обновление прошивки (SD/URL)
        "usb_flash.c"         # флешка на OTG FS (GPIO24/25) как источник
        "ui.c"
        "ui_ai_page.c"
        "ui_icon_ai.c"
        "ui_display.c"
        "ui_touch.c"
        "ui_icons.c"          # плитки лаунчера
        "main.c"
        # Спектроанализатор
        spectrum.c
        spectrum_fft.c
        # VU-метры
        vu_meter.c
        vu_dsd.c
        # Кириллические шрифты (Noto Sans, латиница+кириллица, 4bpp):
        "ui_font_ru_16.c"
        "ui_font_ru_28.c"
        "ui_font_ru_40.c"
    INCLUDE_DIRS "tusb"
        "\${CMAKE_SOURCE_DIR}/managed_components/lvgl__lvgl/include"
        "\${CMAKE_SOURCE_DIR}/managed_components/lvgl__lvgl/src/misc"
        "."
        EMBED_FILES
        "assets/vu_scale_583x270.png"
        "assets/douk_scale_524x270.png"
     REQUIRES lvgl  # <--- Имя должно совпадать с именем компонента (lvgl), а не с полным путем
        usb_device_uac
        # --- штатные компоненты IDF (короткие имена) ---
        esp_driver_i2c              # driver/i2c_master.h
        es8311                      # вендоренный компонент components/es8311 (ИИ-тракт DAC)
        es7210
        esp_driver_i2s              # driver/i2s_std.h
        esp_driver_gpio             # driver/gpio.h
        esp_driver_ledc             # driver/ledc.h (подсветка)
        esp_driver_jpeg             # аппаратный JPEG-декодер P4 (обложки альбомов)
        esp_hal_pmu                 # PMU/LDO (питание MIPI-D PHY, esp_ldo_channel.h)
        esp_ringbuf
        esp_timer
        esp_wifi                    # esp_wifi_remote (ESP-Hosted, ESP32-C6)
        efuse                       # esp_efuse.h (dlna_renderer.c: фолбэк MAC)
        esp_netif
        esp_event
        nvs_flash
        # --- источники и декодеры ---
        esp_http_client
        esp_http_server              # веб-пульт (web_ctrl.c)
        app_update                   # esp_ota_* (ota_upd.c)
        esp-tls
        # --- managed-компоненты (имена с префиксом, как в managed_components/) ---
        xiaozhi_client
        espressif__esp_audio_codec  # MP3/FLAC/WAV декодер
        lvgl__lvgl                  # LVGL 9.x
        espressif__esp_lvgl_port    # порт LVGL для esp_lcd
        esp_lcd                     # панель/IO (MIPI-DSI) — штатный IDF, без префикса
        espressif__esp_lcd_touch    # базовый esp_lcd_touch
        espressif__esp_lcd_touch_gt911  # GT911 (0x5D/0x14)
        waveshare__esp_lcd_hx8394   # дисплей HX8394, MIPI-DSI 2 lane
        esp_driver_sdmmc            # SDMMC-хост P4 (microSD слот платы)
        sdmmc                       # sdmmc_cmd (проба карты, print_info)
        fatfs                       # esp_vfs_fat (FatFS поверх SD)
        espressif__esp_tinyusb      # USB MSC: карта как USB-диск ПК
        espressif__usb_host_msc     # флешка как источник (usb_flash.c)
        espressif__usb              # usb_host стек (OTG FS)
)
# Suppress benign warnings in vendored / generated assets if any
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-function)

# P2-7 stage 1 (R1): our tusb_config.h / usb_descriptors.c must be picked up BEFORE
# the esp_tinyusb component own files (see docs/USB_STAGE1_integration.md)
# Note: the component library target is __idf_espressif__tinyusb, so a bare
# if(TARGET espressif__tinyusb) is always false — resolve via COMPONENT_LIB.
idf_component_get_property(tusb_lib espressif__tinyusb COMPONENT_LIB)
target_include_directories(${tusb_lib} BEFORE PUBLIC ${CMAKE_CURRENT_LIST_DIR}/tusb)
target_sources(${tusb_lib} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/tusb/usb_descriptors.c)

# P2-7 (R2): tusb_config.h включает tusb_config_uac.h из компонента
# espressif__usb_device_uac (каталог tusb_uac/, не входящий в публичные
# include) — добавляем его в цель tinyusb напрямую.
idf_component_get_property(uac_dir espressif__usb_device_uac COMPONENT_DIR)
target_include_directories(${tusb_lib} BEFORE PUBLIC ${uac_dir}/tusb_uac)

# P2-7 (R3): include_next из нашего оверлея ищет штатный tusb_config.h
# esp_tinyusb (include/) — добавляем его каталог ПОСЛЕ оверлея (без BEFORE).
idf_component_get_property(esp_tusb_dir espressif__esp_tinyusb COMPONENT_DIR)
target_include_directories(${tusb_lib} PUBLIC ${esp_tusb_dir}/include)

# P2-7 (R4): файлы main (usb_msc.c и др.) через tinyusb_msc.h -> tinyusb.h
# тянут наш tusb_config.h, а тот — tusb_config_uac.h из каталога компонента.
idf_component_get_property(uac_dir espressif__usb_device_uac COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PUBLIC ${uac_dir}/tusb_uac)
