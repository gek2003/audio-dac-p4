idf_component_register(
    SRCS "src/xiaozhi_client.c" "src/xz_afe.c" "src/xz_opus.c"
         "src/xz_protocol.c" "src/xz_nvs.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_websocket_client nvs_flash
    PRIV_REQUIRES esp-sr 78__esp-opus)
