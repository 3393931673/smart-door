idf_component_register(
    SRCS         "wifi_service.c"
    INCLUDE_DIRS "include"
    REQUIRES     esp_wifi esp_event esp_netif nvs_flash esp_timer
)
