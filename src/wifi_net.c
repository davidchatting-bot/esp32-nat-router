#include "wifi_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_net";

#define NVS_NAMESPACE "wifi_net"
#define NVS_KEY_SSID "ssid"
#define NVS_KEY_PASS "pass"

#define RETRY_BASE_MS 1000
#define RETRY_MAX_MS 30000

typedef enum {
    STA_STATE_IDLE,
    STA_STATE_CONNECTING,
    STA_STATE_CONNECTED,
    STA_STATE_FAILED,
} sta_state_t;

static esp_netif_t *s_ap_netif = NULL;
static esp_netif_t *s_sta_netif = NULL;

static SemaphoreHandle_t s_state_mutex = NULL;
static sta_state_t s_state = STA_STATE_IDLE;
static char s_sta_ssid[33] = {0};
static char s_sta_ip[16] = {0};

static uint32_t s_retry_delay_ms = RETRY_BASE_MS;
static esp_timer_handle_t s_retry_timer = NULL;

static void set_state(sta_state_t st) {
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_state = st;
    xSemaphoreGive(s_state_mutex);
}

static void save_credentials(const char *ssid, const char *password) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS to save credentials");
        return;
    }
    nvs_set_str(h, NVS_KEY_SSID, ssid);
    nvs_set_str(h, NVS_KEY_PASS, password ? password : "");
    nvs_commit(h);
    nvs_close(h);
}

static bool load_credentials(char *ssid_out, size_t ssid_cap, char *pass_out, size_t pass_cap) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t ssid_len = ssid_cap;
    size_t pass_len = pass_cap;
    esp_err_t err1 = nvs_get_str(h, NVS_KEY_SSID, ssid_out, &ssid_len);
    esp_err_t err2 = nvs_get_str(h, NVS_KEY_PASS, pass_out, &pass_len);
    nvs_close(h);
    return err1 == ESP_OK && err2 == ESP_OK && ssid_len > 1;
}

static void do_connect(const char *ssid, const char *password) {
    if (s_retry_timer) {
        esp_timer_stop(s_retry_timer);
    }
    s_retry_delay_ms = RETRY_BASE_MS;

    wifi_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strncpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid) - 1);
    if (password) {
        strncpy((char *)cfg.sta.password, password, sizeof(cfg.sta.password) - 1);
    }
    cfg.sta.threshold.authmode = (password && strlen(password) > 0) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    memset(s_sta_ssid, 0, sizeof(s_sta_ssid));
    strncpy(s_sta_ssid, ssid, sizeof(s_sta_ssid) - 1);
    s_sta_ip[0] = '\0';
    s_state = STA_STATE_CONNECTING;
    xSemaphoreGive(s_state_mutex);

    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_connect();
}

static void retry_timer_cb(void *arg) {
    ESP_LOGI(TAG, "Retrying STA connect to \"%s\"", s_sta_ssid);
    esp_wifi_connect();
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            char ssid[33] = {0};
            char pass[65] = {0};
            if (load_credentials(ssid, sizeof(ssid), pass, sizeof(pass))) {
                ESP_LOGI(TAG, "Auto-connecting to saved SSID \"%s\"", ssid);
                do_connect(ssid, pass);
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            esp_netif_napt_disable(s_ap_netif);
            set_state(STA_STATE_FAILED);
            if (strlen(s_sta_ssid) > 0) {
                ESP_LOGW(TAG, "STA disconnected, retrying in %lu ms", (unsigned long)s_retry_delay_ms);
                esp_timer_stop(s_retry_timer);
                esp_timer_start_once(s_retry_timer, (uint64_t)s_retry_delay_ms * 1000);
                s_retry_delay_ms *= 2;
                if (s_retry_delay_ms > RETRY_MAX_MS) {
                    s_retry_delay_ms = RETRY_MAX_MS;
                }
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&evt->ip_info.ip));

        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_state = STA_STATE_CONNECTED;
        strncpy(s_sta_ip, ip, sizeof(s_sta_ip) - 1);
        xSemaphoreGive(s_state_mutex);

        s_retry_delay_ms = RETRY_BASE_MS;
        ESP_LOGI(TAG, "STA got IP %s - enabling NAT on the open AP", ip);
        esp_err_t err = esp_netif_napt_enable(s_ap_netif);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_netif_napt_enable failed: %s", esp_err_to_name(err));
        }
    }
}

void wifi_net_init(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    s_state_mutex = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    strncpy((char *)ap_cfg.ap.ssid, WIFI_NET_AP_SSID, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = strlen(WIFI_NET_AP_SSID);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 8;
    ap_cfg.ap.ssid_hidden = 0;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

    const esp_timer_create_args_t timer_args = {
        .callback = &retry_timer_cb,
        .name = "sta_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_retry_timer));

    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Open AP \"%s\" up at 192.168.4.1", WIFI_NET_AP_SSID);
}

esp_netif_t *wifi_net_ap_netif(void) {
    return s_ap_netif;
}

esp_netif_t *wifi_net_sta_netif(void) {
    return s_sta_netif;
}

bool wifi_net_is_sta_connected(void) {
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    bool connected = (s_state == STA_STATE_CONNECTED);
    xSemaphoreGive(s_state_mutex);
    return connected;
}

bool wifi_net_get_upstream_dns(esp_ip4_addr_t *out) {
    esp_netif_dns_info_t dns;
    if (esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns) != ESP_OK) {
        return false;
    }
    if (dns.ip.type != ESP_IPADDR_TYPE_V4 || dns.ip.u_addr.ip4.addr == 0) {
        return false;
    }
    *out = dns.ip.u_addr.ip4;
    return true;
}

esp_err_t wifi_net_connect(const char *ssid, const char *password) {
    if (!ssid || strlen(ssid) == 0 || strlen(ssid) > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    if (password && strlen(password) > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    save_credentials(ssid, password);
    do_connect(ssid, password);
    return ESP_OK;
}

esp_err_t wifi_net_scan_json(char **out_json) {
    wifi_scan_config_t scan_cfg = {0};
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        return err;
    }

    uint16_t num = 0;
    esp_wifi_scan_get_ap_num(&num);
    if (num > 32) {
        num = 32;
    }

    wifi_ap_record_t *records = calloc(num, sizeof(wifi_ap_record_t));
    if (!records) {
        return ESP_ERR_NO_MEM;
    }
    esp_wifi_scan_get_ap_records(&num, records);

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < num; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", (const char *)records[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", records[i].rssi);
        cJSON_AddBoolToObject(item, "open", records[i].authmode == WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(arr, item);
    }
    free(records);

    *out_json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return *out_json ? ESP_OK : ESP_FAIL;
}

esp_err_t wifi_net_status_json(char **out_json) {
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    sta_state_t st = s_state;
    char ssid[33] = {0};
    char ip[16] = {0};
    strncpy(ssid, s_sta_ssid, sizeof(ssid) - 1);
    strncpy(ip, s_sta_ip, sizeof(ip) - 1);
    xSemaphoreGive(s_state_mutex);

    const char *state_str = "idle";
    switch (st) {
        case STA_STATE_CONNECTING:
            state_str = "connecting";
            break;
        case STA_STATE_CONNECTED:
            state_str = "connected";
            break;
        case STA_STATE_FAILED:
            state_str = "failed";
            break;
        default:
            break;
    }

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "state", state_str);
    cJSON_AddStringToObject(obj, "ssid", ssid);
    cJSON_AddStringToObject(obj, "ip", ip);
    cJSON_AddStringToObject(obj, "ap_ssid", WIFI_NET_AP_SSID);

    *out_json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return *out_json ? ESP_OK : ESP_FAIL;
}
