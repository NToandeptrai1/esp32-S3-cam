idf_component_register(
    SRCS "main.c" "goouuu_camera.c" "led_strip_encoder.c" "app_config.c"
    INCLUDE_DIRS "." "../include"
    REQUIRES esp_driver_cam driver nvs_flash
)
