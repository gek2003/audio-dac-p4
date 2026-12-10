# P2-7, Stage 1: UAC2 composite with MSC

## Status: code assembled, NOT compiled, NOT run
Base: UAC2_overlay_v3_r2 (13 P2-8 files intact + UAC2 v3 skeleton).

## Files
- main/tusb/tusb_config.h - UAC options overlay + include_next to stock esp_tinyusb (MSC/MCU/EP0 untouched)
- main/tusb/usb_descriptors.c - composite: MSC ITF0 + AudioControl ITF1 + AudioStreaming OUT ITF2; VID 0x303A, PID 0x1001 (R4 placeholder)
- main/uac_dev.c/h - skip_tinyusb_init=true; output -> i2s_out_write; volume/mute applied from uac_svc task, not from USB context; fixed 48000 Hz (R5)
- main/main.c - uac_dev_init() after the MSC block (DLNA calls intact)
- main/CMakeLists.txt - SRCS/INCLUDE_DIRS/REQUIRES + CMP0079 (BEFORE, against R1)
- main/idf_component.yml - espressif/usb_device_uac "1.3.2"
- sdkconfig.defaults - composite mode, speaker 2 ch, microphone off

## Volume mapping (verified)
Component maps UAC2 units as (db+50)*2 in percent, its range is -50..0 dB (issues #505/#586/#525, PR #593). We take set_volume_cb in percent and convert: db = percent/2 - 50, step 1% = 0.5 dB = ES9039 quantum. Direct dB callback (PR #593, 1.3+) is a candidate for stage 2.

## Risks
- R1 include order (BEFORE in CMake)
- R2 duplicate tud_descriptor_*_cb with esp_tinyusb defaults
- R3 uac_device_config_t fields / Kconfig names per 1.3.2 - check at first build
- R4 PID placeholder 0x1001
- R5 48 kHz fixed until stage 2 (component has no dynamic rate change)
- R6 source arbitration (MSC / UAC / adc://)

## Bring-up (after the P2-8 test run - it is paused)
1. idf.py fullclean && idf.py build
2. log: "UAC2 stage 1 up: composite with MSC, 48000 Hz (fixed)"
3. Linux first: device = disk + sound card; OS volume moves the ES9039 volume
4. Windows separately (known limitation of the component)
