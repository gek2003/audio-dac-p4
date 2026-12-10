#pragma once
// P2-7 stage 1: UAC2 composite with MSC (skip_tinyusb_init=true).
// R3: field names of uac_device_config_t must be re-checked against usb_device_uac 1.3.2 sources.
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

esp_err_t uac_dev_init(void);
bool uac_dev_active(void);
