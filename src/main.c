#include "esp_log.h"
#include "captive_dns.h"
#include "http_portal.h"
#include "wifi_net.h"

static const char *TAG = "main";

void app_main(void) {
    wifi_net_init();

    ESP_ERROR_CHECK(captive_dns_start());
    ESP_ERROR_CHECK(http_portal_start());

    ESP_LOGI(TAG, "esp32-nat-router ready - join \"%s\" (open) at 192.168.4.1 to configure", WIFI_NET_AP_SSID);
}
