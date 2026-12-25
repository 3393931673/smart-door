idf_component_register(
    SRCS         "bemfa_mqtt.c"
    INCLUDE_DIRS "include"
    REQUIRES     mqtt esp_event mbedtls
)
