#pragma once

#include <stdbool.h>

// Configure uploader auth token (Bearer)
void uploader_set_token(const char *token);

// Configure legacy HTTP server and camera id
void uploader_set_server(const char *host, int camera_id);

// Configure MinIO/S3 settings (set any field to NULL to keep current)
// To clear a field, pass empty string "".
// use_tls: 1 = https, 0 = http, -1 = keep current
void uploader_set_minio_config(const char *endpoint,
                               const char *access_key,
                               const char *secret_key,
                               const char *bucket,
                               const char *region,
                               int use_tls);
