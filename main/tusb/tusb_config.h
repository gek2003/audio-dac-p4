#pragma once
// P2-7 stage 1: overlay tusb_config.h for the composite MSC+UAC2 build.
// R3: option names follow usb_device_uac 1.3.2 docs - re-check against its Kconfig.
#include "tusb_config_uac.h"
#include "uac_descriptors.h"
// TinyUSB 0.19: tusb_init() без аргументов требует явно заданный RHPORT.
// esp_tinyusb 3.x задаёт только CFG_TUD_ENABLED/CFG_TUD_MAX_SPEED —
// RHPORT0 добираем сами: device на OTG HS (UAC2 + MSC в одном конфиге).
#ifndef CFG_TUSB_RHPORT0_MODE
#define CFG_TUSB_RHPORT0_MODE   (OPT_MODE_DEVICE | OPT_MODE_HIGH_SPEED)
#endif
// Hand control back to the stock esp_tinyusb config: MSC/MCU/EP0 stay untouched.
#include_next "tusb_config.h"
