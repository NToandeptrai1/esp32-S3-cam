#pragma once

#include <stdbool.h>
#include "app_config.h"

// ThingsBoard provisioning URL
#define TB_PROVISION_URL "https://tcm-iot.imespro.ai/api/v1/provision"

// Provision device and get access token
// Returns true if token was obtained successfully
// Token is stored in cfg->token and saved to NVS
bool tb_provision_device(app_config_t *cfg);

// Check if provisioning credentials are available
bool tb_has_prov_credentials(const app_config_t *cfg);

// Check if access token is available
bool tb_has_token(const app_config_t *cfg);
