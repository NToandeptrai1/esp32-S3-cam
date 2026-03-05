idf_component_register(
    SRCS
        "main.c"
    INCLUDE_DIRS "." "../include"
    REQUIRES
        esp_http_server
        esp_wifi
        nvs_flash
        esp_timer
        esp_psram
        esp_driver_cam
        driver
        mqtt
        esp_https_ota
        json
        esp_http_client
        mbedtls
)
