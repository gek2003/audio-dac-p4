#include <string.h>
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_err.h"
#include "xiaozhi_client.h"

int xz_cfg_get(char *url, size_t url_len, char *token, size_t tok_len){
    nvs_handle_t h;
    if (nvs_open("xz_cfg", NVS_READONLY, &h) != ESP_OK) return -1;
    size_t l1 = url_len, l2 = tok_len;
    esp_err_t e1 = nvs_get_str(h, "url", url, &l1);
    esp_err_t e2 = nvs_get_str(h, "token", token, &l2);
    nvs_close(h);
    if (e1 != ESP_OK || e2 != ESP_OK) return -1;
    return 0;
}

esp_err_t xz_cfg_set(const char *url, const char *token){
    nvs_handle_t h;
    esp_err_t e = nvs_open("xz_cfg", NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    nvs_set_str(h, "url", url ? url : "");
    nvs_set_str(h, "token", token ? token : "");
    e = nvs_commit(h);
    nvs_close(h);
    return e;
}
