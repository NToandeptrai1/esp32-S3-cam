#include "task_manager.h"
#include "app_config.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "task_mgr";

// Task handles
TaskHandle_t g_camera_task_handle = NULL;
TaskHandle_t g_uploader_task_handle = NULL;
TaskHandle_t g_mqtt_task_handle = NULL;
TaskHandle_t g_health_task_handle = NULL;
TaskHandle_t g_button_task_handle = NULL;

// Queue handles
QueueHandle_t g_frame_queue = NULL;
QueueHandle_t g_mqtt_cmd_queue = NULL;
QueueHandle_t g_telemetry_queue = NULL;

// Mutex
SemaphoreHandle_t g_latest_frame_mutex = NULL;

// Shared state
volatile uint32_t g_capture_interval_ms = 1000;
volatile bool g_save_img = true;
volatile int g_camera_id = 1;
volatile uint16_t g_frames_per_upload = APP_CONFIG_DEFAULT_FRAMES_PER_UPLOAD;
volatile uint32_t g_frames_upload_epoch = 0;
volatile bool g_system_running = false;

// Statistics
volatile uint32_t g_frame_count = 0;
volatile uint32_t g_send_success = 0;
volatile uint32_t g_send_fail = 0;
volatile bool g_camera_ok = true;
volatile bool g_net_error = false;

// Latest frame buffer
uint8_t *g_latest_buf = NULL;
size_t g_latest_len = 0;

// Forward declarations for task functions (defined in their own files)
extern void camera_task(void *pvParameter);
extern void uploader_task(void *pvParameter);
extern void mqtt_task(void *pvParameter);
extern void health_task(void *pvParameter);
extern void button_task(void *pvParameter);

// Token storage for MQTT
static char s_mqtt_token[128] = {0};

esp_err_t task_manager_init(const char *token)
{
    ESP_LOGI(TAG, "Initializing task manager...");

    // Store token for MQTT task
    if (token && strlen(token) > 0) {
        strncpy(s_mqtt_token, token, sizeof(s_mqtt_token) - 1);
    }

    // Create mutex for latest frame buffer
    g_latest_frame_mutex = xSemaphoreCreateMutex();
    if (!g_latest_frame_mutex) {
        ESP_LOGE(TAG, "Failed to create latest frame mutex");
        return ESP_FAIL;
    }

    // Create queues
    g_frame_queue = xQueueCreate(FRAME_QUEUE_DEPTH, sizeof(frame_msg_t));
    if (!g_frame_queue) {
        ESP_LOGE(TAG, "Failed to create frame queue");
        return ESP_FAIL;
    }

    g_mqtt_cmd_queue = xQueueCreate(MQTT_CMD_QUEUE_DEPTH, sizeof(mqtt_cmd_msg_t));
    if (!g_mqtt_cmd_queue) {
        ESP_LOGE(TAG, "Failed to create MQTT command queue");
        return ESP_FAIL;
    }

    g_telemetry_queue = xQueueCreate(TELEMETRY_QUEUE_DEPTH, sizeof(telemetry_msg_t));
    if (!g_telemetry_queue) {
        ESP_LOGE(TAG, "Failed to create telemetry queue");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Queues created: frame=%d, cmd=%d, telemetry=%d",
             FRAME_QUEUE_DEPTH, MQTT_CMD_QUEUE_DEPTH, TELEMETRY_QUEUE_DEPTH);

    // Set running flag before starting tasks
    g_system_running = true;

    // Start tasks in dependency order
    // MQTT first (so it can receive telemetry from start)
    BaseType_t ret = xTaskCreatePinnedToCore(
        mqtt_task,
        "mqtt",
        MQTT_TASK_STACK_SIZE,
        s_mqtt_token,
        MQTT_TASK_PRIORITY,
        &g_mqtt_task_handle,
        0  // Core 0
    );
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create MQTT task");
        return ESP_FAIL;
    }

    // Health task (monitoring starts immediately)
    ret = xTaskCreatePinnedToCore(
        health_task,
        "health",
        HEALTH_TASK_STACK_SIZE,
        NULL,
        HEALTH_TASK_PRIORITY,
        &g_health_task_handle,
        tskNO_AFFINITY
    );
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create health task");
        return ESP_FAIL;
    }

    // Button task (independent input handling)
    ret = xTaskCreatePinnedToCore(
        button_task,
        "button",
        BUTTON_TASK_STACK_SIZE,
        NULL,
        BUTTON_TASK_PRIORITY,
        &g_button_task_handle,
        tskNO_AFFINITY
    );
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create button task");
        return ESP_FAIL;
    }

    // Uploader task (ready to receive frames)
    ret = xTaskCreatePinnedToCore(
        uploader_task,
        "uploader",
        UPLOADER_TASK_STACK_SIZE,
        NULL,
        UPLOADER_TASK_PRIORITY,
        &g_uploader_task_handle,
        0  // Core 0
    );
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create uploader task");
        return ESP_FAIL;
    }

    // Camera task (starts producing frames - highest priority)
    ret = xTaskCreatePinnedToCore(
        camera_task,
        "camera",
        CAMERA_TASK_STACK_SIZE,
        NULL,
        CAMERA_TASK_PRIORITY,
        &g_camera_task_handle,
        1  // Core 1
    );
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create camera task");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "All tasks started successfully");
    return ESP_OK;
}

void task_manager_stop(void)
{
    ESP_LOGI(TAG, "Stopping task manager...");
    g_system_running = false;

    // Give tasks time to notice and exit
    vTaskDelay(pdMS_TO_TICKS(500));

    // Delete tasks if still running
    if (g_camera_task_handle) {
        vTaskDelete(g_camera_task_handle);
        g_camera_task_handle = NULL;
    }
    if (g_uploader_task_handle) {
        vTaskDelete(g_uploader_task_handle);
        g_uploader_task_handle = NULL;
    }
    if (g_mqtt_task_handle) {
        vTaskDelete(g_mqtt_task_handle);
        g_mqtt_task_handle = NULL;
    }
    if (g_health_task_handle) {
        vTaskDelete(g_health_task_handle);
        g_health_task_handle = NULL;
    }
    if (g_button_task_handle) {
        vTaskDelete(g_button_task_handle);
        g_button_task_handle = NULL;
    }

    // Clean up queues
    if (g_frame_queue) {
        vQueueDelete(g_frame_queue);
        g_frame_queue = NULL;
    }
    if (g_mqtt_cmd_queue) {
        vQueueDelete(g_mqtt_cmd_queue);
        g_mqtt_cmd_queue = NULL;
    }
    if (g_telemetry_queue) {
        vQueueDelete(g_telemetry_queue);
        g_telemetry_queue = NULL;
    }

    // Clean up mutex
    if (g_latest_frame_mutex) {
        vSemaphoreDelete(g_latest_frame_mutex);
        g_latest_frame_mutex = NULL;
    }

    // Free latest buffer
    free(g_latest_buf);
    g_latest_buf = NULL;
    g_latest_len = 0;

    ESP_LOGI(TAG, "Task manager stopped");
}

void update_latest_frame_shared(const uint8_t *data, size_t len)
{
    if (!g_latest_frame_mutex || !data || len == 0) return;

    if (xSemaphoreTake(g_latest_frame_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        free(g_latest_buf);
        g_latest_buf = NULL;
        g_latest_len = 0;

        g_latest_buf = malloc(len);
        if (g_latest_buf) {
            memcpy(g_latest_buf, data, len);
            g_latest_len = len;
        }
        xSemaphoreGive(g_latest_frame_mutex);
    }
}

int8_t get_wifi_rssi(void)
{
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return ap_info.rssi;
    }
    return -127;  // Error value
}

void task_manager_report_event(const char *event, const char *details)
{
    if (!g_telemetry_queue || !event || event[0] == '\0') return;

    telemetry_msg_t msg = { 0 };
    msg.type = TELEMETRY_EVENT;
    strncpy(msg.data.event.event, event, sizeof(msg.data.event.event) - 1);
    if (details && details[0] != '\0') {
        strncpy(msg.data.event.details, details, sizeof(msg.data.event.details) - 1);
    }

    if (xQueueSend(g_telemetry_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Telemetry queue full, dropping event: %s", event);
    }
}
