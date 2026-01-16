#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

// Frame message passed from camera task to uploader task
typedef struct {
    uint8_t *data;          // Pointer to JPEG data (allocated in PSRAM)
    size_t   len;           // Frame size in bytes
    uint32_t timestamp_ms;  // Capture timestamp
    uint32_t sequence;      // Monotonic frame counter
} frame_msg_t;

// MQTT command types from ThingsBoard
typedef enum {
    MQTT_CMD_NONE = 0,
    MQTT_CMD_OTA_START,           // Start OTA firmware update
    MQTT_CMD_CAMERA_RESOLUTION,   // Change camera resolution (framesize)
    MQTT_CMD_CAMERA_QUALITY,      // Change JPEG quality
    MQTT_CMD_CAPTURE_INTERVAL,    // Change capture interval
    MQTT_CMD_REBOOT,              // Reboot device
} mqtt_cmd_type_t;

// MQTT command message (sent from MQTT task to other tasks)
typedef struct {
    mqtt_cmd_type_t cmd;
    int request_id;         // ThingsBoard RPC request ID for response
    union {
        struct {
            char url[256];  // OTA firmware URL
        } ota;
        struct {
            int framesize;  // FRAMESIZE_* enum value
        } resolution;
        struct {
            int quality;    // 0-63 (lower = better quality)
        } quality;
        struct {
            int interval_ms;
        } interval;
    } payload;
} mqtt_cmd_msg_t;

// Health telemetry data collected by health task
typedef struct {
    uint32_t free_heap;
    uint32_t min_free_heap;
    int8_t   wifi_rssi;
    uint32_t frame_count;
    uint32_t send_success;
    uint32_t send_fail;
    uint32_t uptime_sec;
    bool     camera_ok;
    bool     mqtt_connected;
    bool     net_error;
} health_telemetry_t;

// Telemetry message type
typedef enum {
    TELEMETRY_HEALTH = 0,
    TELEMETRY_STATUS,
    TELEMETRY_EVENT,
} telemetry_type_t;

// Telemetry message sent from health task to MQTT task
typedef struct {
    telemetry_type_t type;
    union {
        health_telemetry_t health;
        struct {
            char status[32];
        } status;
        struct {
            char event[64];
            char details[128];
        } event;
    } data;
} telemetry_msg_t;

// Queue depths
#define FRAME_QUEUE_DEPTH       3
#define MQTT_CMD_QUEUE_DEPTH    4
#define TELEMETRY_QUEUE_DEPTH   8

// Task stack sizes (in bytes)
#define CAMERA_TASK_STACK_SIZE    4096
#define UPLOADER_TASK_STACK_SIZE  8192
#define MQTT_TASK_STACK_SIZE      6144
#define HEALTH_TASK_STACK_SIZE    3072
#define BUTTON_TASK_STACK_SIZE    2048

// Task priorities (higher = more important)
#define CAMERA_TASK_PRIORITY      7
#define UPLOADER_TASK_PRIORITY    6
#define MQTT_TASK_PRIORITY        5
#define HEALTH_TASK_PRIORITY      4
#define BUTTON_TASK_PRIORITY      8

// Health check intervals (ms)
#define HEALTH_CHECK_INTERVAL_MS  5000
#define TELEMETRY_INTERVAL_MS     30000
#define WATCHDOG_TIMEOUT_SEC      60

// Network retry settings
#define HTTP_MAX_RETRY_COUNT      3
#define HTTP_RETRY_DELAY_MS       1000
