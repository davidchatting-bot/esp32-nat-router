idf_component_register(
    SRCS "main.c" "wifi_net.c" "captive_dns.c" "http_portal.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_server json lwip
)
