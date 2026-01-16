#include "task_manager.h"
#include "mqtt_app.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"

static const char *TAG = "health_task";

void health_task(void *pvParameter)
{
    (void)pvParameter;
    TickType_t last_telemetry = 0;
    TickType_t last_health = 0;

    ESP_LOGI(TAG, "Health task started");

    // Add this task to the watchdog
    esp_err_t wdt_err = esp_task_wdt_add(NULL);
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to add task to watchdog: %s", esp_err_to_name(wdt_err));
    }

    while (g_system_running) {
        TickType_t now = xTaskGetTickCount();

        // Feed watchdog
        esp_task_wdt_reset();

        // Periodic health check (every 5 seconds)
        if ((now - last_health) >= pdMS_TO_TICKS(HEALTH_CHECK_INTERVAL_MS)) {
            last_health = now;

            uint32_t free_heap = esp_get_free_heap_size();
            uint32_t min_free_heap = esp_get_minimum_free_heap_size();
            int8_t wifi_rssi = get_wifi_rssi();

            // Log warnings for concerning conditions
            if (free_heap < 50000) {
                ESP_LOGW(TAG, "Low heap: %lu bytes", (unsigned long)free_heap);
            }
            if (wifi_rssi < -80 && wifi_rssi > -127) {
                ESP_LOGW(TAG, "Weak WiFi signal: %d dBm", wifi_rssi);
            }

            // Check task stack watermarks (for debugging)
            if (g_camera_task_handle) {
                UBaseType_t stack_remaining = uxTaskGetStackHighWaterMark(g_camera_task_handle);
                if (stack_remaining < 256) {
                    ESP_LOGW(TAG, "Camera task stack low: %u bytes", (unsigned)stack_remaining);
                }
            }
            if (g_uploader_task_handle) {
                UBaseType_t stack_remaining = uxTaskGetStackHighWaterMark(g_uploader_task_handle);
                if (stack_remaining < 256) {
                    ESP_LOGW(TAG, "Uploader task stack low: %u bytes", (unsigned)stack_remaining);
                }
            }

            // Send telemetry to MQTT at configured interval
            if ((now - last_telemetry) >= pdMS_TO_TICKS(TELEMETRY_INTERVAL_MS)) {
                last_telemetry = now;

                health_telemetry_t health = {
                    .free_heap = free_heap,
                    .min_free_heap = min_free_heap,
                    .wifi_rssi = wifi_rssi,
                    .frame_count = g_frame_count,
                    .send_success = g_send_success,
                    .send_fail = g_send_fail,
                    .uptime_sec = (now * portTICK_PERIOD_MS) / 1000,
                    .camera_ok = g_camera_ok,
                    .mqtt_connected = mqtt_app_is_connected(),
                    .net_error = g_net_error,
                };

                telemetry_msg_t msg = {
                    .type = TELEMETRY_HEALTH,
                    .data.health = health,
                };

                // Non-blocking send to telemetry queue
                if (xQueueSend(g_telemetry_queue, &msg, 0) != pdTRUE) {
                    ESP_LOGW(TAG, "Telemetry queue full, dropping health update");
                } else {
                    ESP_LOGI(TAG, "Health: heap=%lu rssi=%d frames=%lu ok=%lu fail=%lu",
                             (unsigned long)free_heap, wifi_rssi,
                             (unsigned long)g_frame_count,
                             (unsigned long)g_send_success,
                             (unsigned long)g_send_fail);
                }
            }
        }

        // Check button every 100ms for responsive feedback
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    // Remove from watchdog before exit
    esp_task_wdt_delete(NULL);

    ESP_LOGI(TAG, "Health task exiting");
    vTaskDelete(NULL);
}
