#pragma once

#include "esp_err.h"

/* Starts a background task that answers every DNS A query on :53 with the
 * AP's own IP (192.168.4.1), which is what makes phones/laptops pop the
 * captive-portal browser when they join the open AP. */
esp_err_t captive_dns_start(void);
