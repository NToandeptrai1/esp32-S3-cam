#pragma once

#include <stdbool.h>
#include "task_common.h"

// Initialize MQTT client (call before mqtt_task starts)
void mqtt_app_init(const char *token);

// Check if MQTT is connected
bool mqtt_app_is_connected(void);

// Publish telemetry message
void mqtt_app_publish_telemetry(const telemetry_msg_t *telem);

// Send RPC response to ThingsBoard
void mqtt_app_send_rpc_response(int request_id, bool success, const char *message);

// MQTT task function (run as FreeRTOS task)
void mqtt_task(void *pvParameter);

// Legacy start function (for backward compatibility during transition)
void mqtt_app_start(const char *token);
