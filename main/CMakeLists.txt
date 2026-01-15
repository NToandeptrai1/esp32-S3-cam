idf_component_register(
    SRCS "main.c" "goouuu_camera.c" "led_strip_encoder.c" "app_config.c" "led_status.c" "wifi_manager.c" "provisioning.c" "mqtt_app.c"
    INCLUDE_DIRS "." "../include"
    REQUIRES esp_driver_cam driver nvs_flash mqtt
)
