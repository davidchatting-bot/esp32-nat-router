#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "esp_netif.h"

#define WIFI_NET_AP_SSID "esp32-nat-router"

/* Brings up WIFI_MODE_APSTA: open AP (always on) + STA (auto-connects from
 * saved NVS credentials, if any). Must be called once at startup. */
void wifi_net_init(void);

esp_netif_t *wifi_net_ap_netif(void);
esp_netif_t *wifi_net_sta_netif(void);

bool wifi_net_is_sta_connected(void);

/* Fills *out with the DNS server handed to us by the upstream router (via
 * STA-side DHCP). Returns false if STA isn't connected or has no DNS info
 * yet. */
bool wifi_net_get_upstream_dns(esp_ip4_addr_t *out);

/* Saves credentials to NVS and attempts to join as STA. */
esp_err_t wifi_net_connect(const char *ssid, const char *password);

/* Caller must free() the returned string. */
esp_err_t wifi_net_scan_json(char **out_json);
esp_err_t wifi_net_status_json(char **out_json);
