#include "task_manager.h"
#include "esp_camera.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

static const char *TAG = "camera_task";

void camera_task(void *pvParameter)
{
    (void)pvParameter;
    static uint32_t frame_seq = 0;
    TickType_t last_wake = xTaskGetTickCount();

    ESP_LOGI(TAG, "Camera task started");

    while (g_system_running) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGE(TAG, "Camera capture failed");
            g_camera_ok = false;
            vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(100));
            continue;
        }

        g_camera_ok = true;
        g_frame_count++;

        // Allocate frame copy in PSRAM for sender task
        uint8_t *frame_copy = heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM);
        if (frame_copy) {
            memcpy(frame_copy, fb->buf, fb->len);

            frame_msg_t msg = {
                .data = frame_copy,
                .len = fb->len,
                .timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS,
                .sequence = frame_seq++,
            };

            // Non-blocking send; if queue full, free and skip
            if (xQueueSend(g_frame_queue, &msg, 0) != pdTRUE) {
                heap_caps_free(frame_copy);
                ESP_LOGW(TAG, "Frame queue full, dropping frame %lu", (unsigned long)(frame_seq - 1));
            }
        } else {
            ESP_LOGW(TAG, "Failed to allocate PSRAM for frame copy (%u bytes)", (unsigned)fb->len);
        }

        // Update latest frame for HTTP server (with mutex)
        update_latest_frame_shared(fb->buf, fb->len);

        esp_camera_fb_return(fb);

        // Precise timing using vTaskDelayUntil for consistent intervals
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(g_capture_interval_ms));
    }

    ESP_LOGI(TAG, "Camera task exiting");
    vTaskDelete(NULL);
}
