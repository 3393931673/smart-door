idf_component_register(
    SRCS         "diag_log.c" "diag_upload.c"
    INCLUDE_DIRS "include"
    REQUIRES     nvs_flash esp_http_client esp-tls esp_timer esp_rom bemfa_mqtt wifi_service
)
