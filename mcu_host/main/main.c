/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Native eh_host_* API; legacy compat under main/legacy/main.c. */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "eh_host.h"
#include "eh_host_core.h"
#include "eh_host_cp_ota.h"
#include "eh_host_api_types.h"
#include "eh_host_sys.h"
#include "esp_hosted_host_fw_ver.h"
#include "esp_hosted_ota.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "esp_hosted_bt_host_stack.h"

#if CONFIG_OTA_METHOD_HTTPS
#include "ota_https.h"
#elif CONFIG_OTA_METHOD_LITTLEFS
#include "ota_littlefs.h"
#elif CONFIG_OTA_METHOD_PARTITION
#include "ota_partition.h"
#endif

static const char *TAG = "host_performs_slave_ota";

#ifdef CONFIG_OTA_VERSION_CHECK_HOST_SLAVE
/* 0 = match, -1 = host newer, 1 = slave newer.  major.minor only. */
static int compare_versions(uint32_t slave_version)
{
        uint32_t host_version = ESP_HOSTED_VERSION_VAL(ESP_HOSTED_VERSION_MAJOR_1,
                        ESP_HOSTED_VERSION_MINOR_1,
                        ESP_HOSTED_VERSION_PATCH_1);

        slave_version &= 0xFFFFFF00;
        host_version &= 0xFFFFFF00;

        if (host_version == slave_version) {
                return 0;
        } else if (host_version > slave_version) {
#ifndef CONFIG_ESP_HOSTED_FW_VERSION_MISMATCH_WARNING_SUPPRESS
                ESP_LOGW(TAG, "Version mismatch: Host [%u.%u.%u] > Co-proc [%u.%u.%u] ==> Upgrade co-proc to avoid RPC timeouts",
                                ESP_HOSTED_VERSION_PRINTF_ARGS(host_version), ESP_HOSTED_VERSION_PRINTF_ARGS(slave_version));
#endif
                return -1;
        } else {
#ifndef CONFIG_ESP_HOSTED_FW_VERSION_MISMATCH_WARNING_SUPPRESS
                ESP_LOGW(TAG, "Version mismatch: Host [%u.%u.%u] < Co-proc [%u.%u.%u] ==> Upgrade host to avoid compatibility issues",
                                ESP_HOSTED_VERSION_PRINTF_ARGS(host_version), ESP_HOSTED_VERSION_PRINTF_ARGS(slave_version));
#endif
                return 1;
        }
}

static int check_version_compatibility(void)
{
        eh_host_coprocessor_fwver_t slave_version = {0};
        esp_err_t ret = eh_host_sys_get_cp_fw_version(&slave_version);

        if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Could not get slave firmware version (error: %s)", esp_err_to_name(ret));
                ESP_LOGW(TAG, "Proceeding without version compatibility check");
                return -1;
        }

        ESP_LOGI(TAG, "Host firmware version: %d.%d.%d",
                        ESP_HOSTED_VERSION_MAJOR_1, ESP_HOSTED_VERSION_MINOR_1, ESP_HOSTED_VERSION_PATCH_1);
        ESP_LOGI(TAG, "Slave firmware version: %" PRIu32 ".%" PRIu32 ".%" PRIu32,
                        slave_version.major1, slave_version.minor1, slave_version.patch1);

        uint32_t slave_ver = ESP_HOSTED_VERSION_VAL(slave_version.major1,
                        slave_version.minor1,
                        slave_version.patch1);
        return compare_versions(slave_ver);
}
#endif

static int perform_slave_ota(void)
{
#if CONFIG_OTA_METHOD_HTTPS
        ESP_LOGW(TAG, "Starting OTA via HTTPS");
        ESP_LOGW(TAG, "URL: %s", CONFIG_OTA_SERVER_URL);
        return ota_https_perform(CONFIG_OTA_SERVER_URL);

#elif CONFIG_OTA_METHOD_LITTLEFS
        uint8_t delete_after_flash = 0;

        ESP_LOGW(TAG, "Starting OTA via LittleFS");
  #ifdef CONFIG_OTA_DELETE_FILE_AFTER_FLASH
        delete_after_flash = 1;
  #endif
        return ota_littlefs_perform(delete_after_flash);

#elif CONFIG_OTA_METHOD_PARTITION
        ESP_LOGW(TAG, "Starting OTA via Partition");
        ESP_LOGW(TAG, "Partition label: %s", CONFIG_OTA_PARTITION_LABEL);
        return ota_partition_perform(CONFIG_OTA_PARTITION_LABEL);

#else
        ESP_LOGE(TAG, "No OTA method configured!");
        return ESP_FAIL;
#endif
}

/* Activates new firmware (slave v2.6.0+) and restarts host to resync. */
static void activate_and_restart(void)
{
        bool activate_supported = false;
        eh_host_coprocessor_fwver_t slave_version = {0};

        if (eh_host_sys_get_cp_fw_version(&slave_version) == ESP_OK) {
                ESP_LOGI(TAG, "Slave firmware version: %" PRIu32 ".%" PRIu32 ".%" PRIu32,
                                slave_version.major1, slave_version.minor1, slave_version.patch1);

                if ((slave_version.major1 > 2) ||
                                (slave_version.major1 == 2 && slave_version.minor1 > 5)) {
                        activate_supported = true;
                }
        } else {
                ESP_LOGW(TAG, "Could not detect slave version");
        }

        if (activate_supported) {
                esp_err_t ret = eh_host_cp_ota_activate();
                if (ret == ESP_OK) {
                        ESP_LOGI(TAG, "New firmware activated - slave will reboot");
                } else {
                        ESP_LOGE(TAG, "Failed to activate firmware: %s", esp_err_to_name(ret));
                }
        } else {
                ESP_LOGI(TAG, "Activate API not supported (requires v2.6.0+)");
        }

        ESP_LOGW(TAG, "Restarting host to resync with slave...");

        esp_err_t deinit_rc = eh_host_deinit();
        if (deinit_rc != ESP_OK) {
                ESP_LOGW(TAG, "eh_host_deinit failed before restart: %s",
                                esp_err_to_name(deinit_rc));
        }

        /* Must outlast the coprocessor's OTA_ACTIVATE_RESTART_TIMEOUT plus its
         * boot, measured at ~600 ms.  Resetting it inside the pending-verify
         * window makes BOOTLOADER_APP_ROLLBACK revert the update, and the OTA
         * silently does not stick. */
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_restart();
}

#if CONFIG_ESP_HOSTED_HOST_FEAT_WIFI
#include "freertos/semphr.h"

static SemaphoreHandle_t s_wifi_sem;

static void wifi_test_event_handler(void *arg, esp_event_base_t base,
                                    int32_t id, void *data)
{
        if (base == WIFI_EVENT) {
                switch (id) {
                case WIFI_EVENT_STA_START:
                        ESP_LOGI(TAG, "STA started");
                        /* коннект запускаем явно, после скана */
                        break;
                case WIFI_EVENT_STA_DISCONNECTED:
                        ESP_LOGW(TAG, "STA disconnected, reconnecting...");
                        esp_wifi_connect();
                        break;
                default:
                        break;
                }
        } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
                ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
                ESP_LOGI(TAG, "GOT IP: " IPSTR, IP2STR(&evt->ip_info.ip));
                xSemaphoreGive(s_wifi_sem);
        }
}

static void wifi_test_start(void)
{
        esp_err_t err;

        ESP_ERROR_CHECK(esp_netif_init());
        (void)esp_netif_create_default_wifi_sta();

        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&cfg));

        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                        wifi_test_event_handler, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                        wifi_test_event_handler, NULL));

        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
        wifi_config_t wc = { 0 };
        strlcpy((char *)wc.sta.ssid, CONFIG_WIFI_TEST_SSID, sizeof(wc.sta.ssid));
        strlcpy((char *)wc.sta.password, CONFIG_WIFI_TEST_PASSWORD,
                        sizeof(wc.sta.password));
        wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
        ESP_ERROR_CHECK(esp_wifi_start());

        /* Скан на свободном радио: ещё не подключены */
        wifi_scan_config_t scan_cfg = { 0 };
        err = esp_wifi_scan_start(&scan_cfg, true); /* блокирующий */
        if (err == ESP_OK) {
                uint16_t num = 12;
                wifi_ap_record_t aps[12];
                ESP_ERROR_CHECK(esp_wifi_scan_get_ap_records(&num, aps));
                ESP_LOGI(TAG, "Scan found %u APs", num);
                for (int i = 0; i < num; i++) {
                        ESP_LOGI(TAG, "  [%2d] %s ch=%d rssi=%d", i,
                                        aps[i].ssid, aps[i].primary, aps[i].rssi);
                }
        } else {
                ESP_LOGW(TAG, "Scan failed: %s", esp_err_to_name(err));
        }

        /* Теперь подключаемся */
        ESP_LOGI(TAG, "Connecting to %s ...", CONFIG_WIFI_TEST_SSID);
        ESP_ERROR_CHECK(esp_wifi_connect());

        /* Ждём IP до 20 секунд */
        s_wifi_sem = xSemaphoreCreateBinary();
        if (xSemaphoreTake(s_wifi_sem, pdMS_TO_TICKS(20000))) {
                ESP_LOGI(TAG, "Wi-Fi test: OK");
        } else {
                ESP_LOGE(TAG, "Wi-Fi test: no IP in 20 s");
        }
}
#endif /* CONFIG_ESP_HOSTED_HOST_FEAT_WIFI */

/* ===================== BLE: GATT-периферия (приёмник команд) ============== */

static const char *TAG_BLE = "ble";
static uint8_t  s_own_addr_type;
static uint16_t s_conn_handle = 0xFFFF;

/* Команда от пульта: пульт пишет байты сюда */
static uint8_t s_cmd_buf[32];

/* ---- Медиа-контроллер: заготовка, сюда позже встанет аудио-движок ---- */
enum { MEDIA_IDLE = 0, MEDIA_PLAYING = 1, MEDIA_PAUSED = 2 };

static uint8_t  s_media_state  = MEDIA_IDLE;
static uint8_t  s_media_volume = 50;

static void media_play(void)
{
        s_media_state = MEDIA_PLAYING;
        ESP_LOGI(TAG_BLE, "media: play");
        /* TODO: media_engine_play(); */
}
static void media_pause(void)
{
        s_media_state = MEDIA_PAUSED;
        ESP_LOGI(TAG_BLE, "media: pause");
        /* TODO: media_engine_pause(); */
}
static void media_toggle(void)
{
        if (s_media_state == MEDIA_PLAYING) media_pause(); else media_play();
}
static void media_next(void)
{
        ESP_LOGI(TAG_BLE, "media: next");
        /* TODO: media_engine_next(); */
}
static void media_prev(void)
{
        ESP_LOGI(TAG_BLE, "media: prev");
        /* TODO: media_engine_prev(); */
}
static void media_set_volume(uint8_t vol)
{
        if (vol > 100) vol = 100;
        s_media_volume = vol;
        ESP_LOGI(TAG_BLE, "media: volume=%u", vol);
        /* TODO: media_engine_set_volume(vol); */
}

/* ---- Статус-чара: [state(1), volume(1)] ---- */
static uint16_t s_stat_val_handle;   /* заполнит NimBLE при регистрации */
static uint8_t  s_stat_subscribed;   /* CCCD включён текущим клиентом */

static void stat_notify(void)
{
        if (s_conn_handle == 0xFFFF || !s_stat_subscribed) return;

        uint8_t v[2] = { s_media_state, s_media_volume };
        struct os_mbuf *om = ble_hs_mbuf_from_flat(v, sizeof v);
        if (!om) { ESP_LOGE(TAG_BLE, "notify: no mbuf"); return; }
        int rc = ble_gatts_notify_custom(s_conn_handle, s_stat_val_handle, om);
        if (rc) ESP_LOGW(TAG_BLE, "notify: rc=%d", rc);
}

static int gatt_access_cmd(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle; (void)arg;
    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_WRITE_CHR: {
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (len < 1 || len > sizeof(s_cmd_buf)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        int rc = ble_hs_mbuf_to_flat(ctxt->om, s_cmd_buf, len, NULL);
        if (rc) return BLE_ATT_ERR_INSUFFICIENT_RES;

        switch (s_cmd_buf[0]) {
        case 0x01: media_play();   break;            /* play            */
        case 0x02: media_pause();  break;            /* pause           */
        case 0x03: media_toggle(); break;            /* play/pause      */
        case 0x04: media_next();   break;            /* next track      */
        case 0x05: media_prev();   break;            /* prev track      */
        case 0x10: if (len < 2) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
                   media_set_volume(s_cmd_buf[1]); break;
        case 0x20: break;                            /* status request  */
        default:   return BLE_ATT_ERR_UNLIKELY;      /* неизвестный код */
        }
        stat_notify();   /* после любой команды репортим статус */
        ESP_LOGI(TAG_BLE, "cmd op=0x%02x len=%u", s_cmd_buf[0], len);
        return 0;
    }
    case BLE_GATT_ACCESS_OP_READ_CHR:
        return os_mbuf_append(ctxt->om, s_cmd_buf, sizeof(s_cmd_buf));
    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static int gatt_access_stat(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle; (void)attr_handle; (void)arg;
    uint8_t v[2] = { s_media_state, s_media_volume };
    return os_mbuf_append(ctxt->om, v, sizeof v) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
}

/* Custom 128-bit service + char UUIDs */
static const ble_uuid128_t SVC_UUID = BLE_UUID128_INIT(
    0x00, 0x00, 0x00, 0xCC, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb);
static const ble_uuid128_t CMD_CHAR_UUID = BLE_UUID128_INIT(
    0x01, 0xFF, 0x00, 0xCC, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb);
static const ble_uuid128_t STAT_CHAR_UUID = BLE_UUID128_INIT(
    0x02, 0xFF, 0x00, 0xCC, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb);

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type            = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid            = &SVC_UUID.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid      = &CMD_CHAR_UUID.u,
                .access_cb = gatt_access_cmd,
                .flags     = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP
                           | BLE_GATT_CHR_F_READ,
            },
            {
                .uuid      = &STAT_CHAR_UUID.u,
                .access_cb = gatt_access_stat,
                .val_handle = &s_stat_val_handle,
                .flags     = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                /* CCCD NimBLE добавляет сам - явный дескриптор не нужен */
            },
            { 0 },
        },
    },
    { 0 },
};

static int bleprph_gap_event(struct ble_gap_event *event, void *arg);

static void bleprph_advertise(void)
{
    struct ble_gap_adv_params adv_params = {0};

    struct ble_hs_adv_fields fields = {0};
    const char *name = "ESP32-P4-mediacenter";
    int rc;

    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)name;
    fields.name_len = strlen(name);
    fields.name_is_complete = 1;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc) { ESP_LOGE(TAG_BLE, "adv_set_fields: %d", rc); return; }
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min = 160;   /* 160 * 0.625 ms = 100 ms */
    adv_params.itvl_max = 320;   /* 320 * 0.625 ms = 200 ms */
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                           &adv_params, bleprph_gap_event, NULL);
    if (rc) { ESP_LOGE(TAG_BLE, "adv_start: %d", rc); return; }
    ESP_LOGI(TAG_BLE, "advertising as \"%s\"", name);
}

static int bleprph_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG_BLE, "connected, handle=%u", s_conn_handle);
        } else {
            ESP_LOGE(TAG_BLE, "connect failed: %d", event->connect.status);
            bleprph_advertise();
        }
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG_BLE, "disconnected, reason=%d", event->disconnect.reason);
        s_conn_handle = 0xFFFF;
        s_stat_subscribed = 0;
        bleprph_advertise();
        return 0;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_stat_val_handle) {
            s_stat_subscribed = event->subscribe.cur_notify;
            ESP_LOGI(TAG_BLE, "status notify %s",
                     s_stat_subscribed ? "on" : "off");
            if (s_stat_subscribed) stat_notify();  /* сразу текущий статус */
        }
        return 0;
    default:
        return 0;
    }
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc) { ESP_LOGE(TAG_BLE, "ensure_addr: %d", rc); return; }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc) { ESP_LOGE(TAG_BLE, "id_infer_auto: %d", rc); return; }
    bleprph_advertise();
}

static void ble_on_reset(int reason)
{
    ESP_LOGW(TAG_BLE, "NimBLE reset, reason=%d", reason);
}

static void nimble_host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ============================== app_main ================================= */

void app_main(void)
{
        ESP_LOGI(TAG, "Initializing ESP-Hosted...");
        ESP_ERROR_CHECK(nvs_flash_init());
        ESP_ERROR_CHECK(esp_event_loop_create_default());
        ESP_ERROR_CHECK(eh_host_init(NULL));
        ESP_ERROR_CHECK(eh_host_connect_to_slave());
        ESP_LOGI(TAG, "ESP-Hosted initialized successfully");
        ESP_LOGI(TAG, "Starting slave OTA update...");
        int ret = perform_slave_ota();

        if (ret == ESP_HOSTED_SLAVE_OTA_COMPLETED) {
                ESP_LOGI(TAG, "OTA completed successfully!");
                activate_and_restart();
        } else if (ret == ESP_HOSTED_SLAVE_OTA_NOT_REQUIRED) {
                ESP_LOGI(TAG, "OTA not required - slave firmware is up to date");
        } else {
                ESP_LOGE(TAG, "OTA failed with error: %s", esp_err_to_name(ret));
        }

#if CONFIG_ESP_HOSTED_HOST_FEAT_WIFI
        wifi_test_start();
#endif

#if CONFIG_ESP_HOSTED_HOST_FEAT_BT
    /* --- BT: NimBLE поверх esp-hosted HCI (SDIO) --- */
    {
        esp_hosted_bt_host_stack_cfg_t bt_cfg = ESP_HOSTED_BT_HOST_STACK_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_hosted_bt_host_stack_setup(&bt_cfg));
        ESP_ERROR_CHECK(nimble_port_init());
        ble_hs_cfg.sync_cb  = ble_on_sync;
        ble_hs_cfg.reset_cb = ble_on_reset;
        ble_svc_gap_init();
        ble_svc_gatt_init();
        if (ble_gatts_count_cfg(s_gatt_svcs) != 0 ||
            ble_gatts_add_svcs(s_gatt_svcs) != 0) {
            ESP_LOGE(TAG_BLE, "GATT service registration failed");
        }
        ble_svc_gap_device_name_set("ESP32-P4-mediacenter");
        nimble_port_freertos_init(nimble_host_task);
        ESP_LOGI(TAG, "NimBLE init done");
    }
#endif

#ifdef CONFIG_OTA_VERSION_CHECK_HOST_SLAVE
        int version_check = check_version_compatibility();
        if (version_check == 0) {
                ESP_LOGI(TAG, "Versions compatible - OTA not required");
                return;
        }
#endif
}
