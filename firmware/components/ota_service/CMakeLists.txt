idf_component_register(
    SRCS         "ota_service.c"
    INCLUDE_DIRS "."
    REQUIRES     app_update esp_http_client esp_partition mbedtls bemfa_mqtt wifi_service diag_log
)
