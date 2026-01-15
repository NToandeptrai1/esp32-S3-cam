#include "mqtt_app.h"

#include "esp_log.h"
#include "mqtt_client.h"
#include "freertos/FreeRTOS.h"
#include "esp_event.h"

static const char *TAG_MQTT = "mqtt_app";
static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static bool s_mqtt_connected = false;

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    switch (event_id) {
    case MQTT_EVENT_CONNECTED:
        s_mqtt_connected = true;
        ESP_LOGI(TAG_MQTT, "MQTT connected");
        esp_mqtt_client_publish(event->client, "v1/devices/me/telemetry", "{\"status\":\"online\"}", 0, 1, 0);
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_mqtt_connected = false;
        ESP_LOGW(TAG_MQTT, "MQTT disconnected");
        break;
    default:
        break;
    }
}

void mqtt_app_start(const char *token)
{
    if (!token || token[0] == '\0') {
        ESP_LOGW(TAG_MQTT, "MQTT skipped: no token configured");
        return;
    }
    const char *uri = "mqtt://103.249.117.212:1883";
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = uri,
        .credentials = {
            .username = token,
        },
        .session.keepalive = 30,
    };
    s_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (!s_mqtt_client) {
        ESP_LOGE(TAG_MQTT, "MQTT client init failed");
        return;
    }
    esp_mqtt_client_register_event(s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_err_t err = esp_mqtt_client_start(s_mqtt_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG_MQTT, "MQTT start failed: %s", esp_err_to_name(err));
    }
}

bool mqtt_app_is_connected(void)
{
    return s_mqtt_connected;
}
