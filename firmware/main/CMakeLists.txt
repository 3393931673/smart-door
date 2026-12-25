idf_component_register(
    SRCS         "main.c" "app_servo.c" "cmd_auth.c"
    INCLUDE_DIRS "."
    REQUIRES     servo_driver wifi_service bemfa_mqtt ota_service fingerprint_driver nvs_flash diag_log mbedtls
)
