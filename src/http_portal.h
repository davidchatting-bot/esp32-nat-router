#pragma once

#include "esp_err.h"

/* Starts esp_http_server with the setup page, JSON API, and the standard
 * per-OS captive-portal probe endpoints. */
esp_err_t http_portal_start(void);
