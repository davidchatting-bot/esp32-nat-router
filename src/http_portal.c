#include "http_portal.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "wifi_net.h"

static const char *TAG = "http_portal";

/* Self-contained setup page: status banner, scanned network list, connect
 * form. No double-quote characters appear in the markup/JS below so this
 * can live as a single C string literal (built via adjacent-literal
 * concatenation) without any escaping. */
static const char PORTAL_HTML[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>esp32-nat-router</title><style>"
    "body{font-family:sans-serif;max-width:420px;margin:2em auto;padding:0 1em;background:#111;color:#eee}"
    "h1{font-size:1.1em}"
    "#status{padding:.6em;border-radius:6px;margin-bottom:1em}"
    ".ok{background:#164}"
    ".bad{background:#622}"
    ".mid{background:#640}"
    "ul{list-style:none;padding:0;margin:0}"
    "li{padding:.5em;border-bottom:1px solid #333;cursor:pointer}"
    "li:hover{background:#222}"
    "input,button{width:100%;padding:.6em;margin:.4em 0;box-sizing:border-box}"
    "</style></head><body>"
    "<h1>esp32-nat-router</h1>"
    "<div id='status'>checking status...</div>"
    "<div id='networks'>scanning...</div>"
    "<form id='form' style='display:none'>"
    "<input id='ssid' readonly>"
    "<input id='pass' type='password' placeholder='password, leave blank if open'>"
    "<button type='submit'>Connect</button>"
    "</form>"
    "<script>"
    "function refreshStatus(){"
    "fetch('/status').then(function(r){return r.json()}).then(function(s){"
    "var el=document.getElementById('status');"
    "el.className = s.state==='connected' ? 'ok' : (s.state==='connecting' ? 'mid' : 'bad');"
    "if(s.state==='connected'){el.textContent='Connected to '+s.ssid+' at '+s.ip+' - open network '+s.ap_ssid+' is now bridging to the internet';}"
    "else if(s.state==='connecting'){el.textContent='Connecting to '+s.ssid+' ...';}"
    "else {el.textContent='Not connected yet - pick a network below';}"
    "});"
    "}"
    "function scan(){"
    "document.getElementById('networks').textContent='scanning...';"
    "fetch('/scan').then(function(r){return r.json()}).then(function(list){"
    "list.sort(function(a,b){return b.rssi-a.rssi});"
    "var ul=document.createElement('ul');"
    "list.forEach(function(n){"
    "if(!n.ssid) return;"
    "var li=document.createElement('li');"
    "li.textContent=n.ssid+' ('+n.rssi+' dBm)'+(n.open?' - open':'');"
    "li.onclick=function(){"
    "document.getElementById('ssid').value=n.ssid;"
    "document.getElementById('form').style.display='block';"
    "};"
    "ul.appendChild(li);"
    "});"
    "var container=document.getElementById('networks');"
    "container.textContent='';"
    "container.appendChild(ul);"
    "});"
    "}"
    "document.getElementById('form').addEventListener('submit',function(e){"
    "e.preventDefault();"
    "fetch('/connect',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:document.getElementById('ssid').value,password:document.getElementById('pass').value})}).then(refreshStatus);"
    "});"
    "refreshStatus();"
    "scan();"
    "setInterval(refreshStatus,3000);"
    "</script>"
    "</body></html>";

static esp_err_t root_get_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, PORTAL_HTML);
    return ESP_OK;
}

static esp_err_t scan_get_handler(httpd_req_t *req) {
    char *json = NULL;
    if (wifi_net_scan_json(&json) != ESP_OK || !json) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

static esp_err_t status_get_handler(httpd_req_t *req) {
    char *json = NULL;
    if (wifi_net_status_json(&json) != ESP_OK || !json) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    free(json);
    return ESP_OK;
}

static esp_err_t connect_post_handler(httpd_req_t *req) {
    char buf[256];
    size_t total = req->content_len < sizeof(buf) - 1 ? req->content_len : sizeof(buf) - 1;
    size_t received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, buf + received, total - received);
        if (r <= 0) {
            httpd_resp_send_500(req);
            return ESP_FAIL;
        }
        received += (size_t)r;
    }
    buf[received] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_FAIL;
    }

    cJSON *ssid_item = cJSON_GetObjectItem(root, "ssid");
    cJSON *pass_item = cJSON_GetObjectItem(root, "password");
    const char *ssid = cJSON_IsString(ssid_item) ? ssid_item->valuestring : NULL;
    const char *pass = cJSON_IsString(pass_item) ? pass_item->valuestring : NULL;

    esp_err_t err = wifi_net_connect(ssid, pass);
    cJSON_Delete(root);

    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid ssid or password");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* Android checks for exactly HTTP 204 on real internet; anything else pops
 * the captive-portal notification. */
static esp_err_t generate204_handler(httpd_req_t *req) {
    if (wifi_net_is_sta_connected()) {
        httpd_resp_set_status(req, "204 No Content");
        httpd_resp_send(req, NULL, 0);
    } else {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        httpd_resp_send(req, NULL, 0);
    }
    return ESP_OK;
}

/* iOS/macOS expect this exact body on real internet; any other body (we
 * serve the portal page) triggers the Captive Network Assistant popup. */
static esp_err_t apple_probe_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    if (wifi_net_is_sta_connected()) {
        httpd_resp_sendstr(req, "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
    } else {
        httpd_resp_sendstr(req, PORTAL_HTML);
    }
    return ESP_OK;
}

/* Shared handler for the two Windows NCSI probe endpoints; user_ctx carries
 * the exact body text Windows expects once there's real internet. */
static esp_err_t win_probe_handler(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/plain");
    if (wifi_net_is_sta_connected()) {
        httpd_resp_sendstr(req, (const char *)req->user_ctx);
    } else {
        httpd_resp_sendstr(req, "esp32-nat-router setup required - open http://192.168.4.1/");
    }
    return ESP_OK;
}

/* iOS requires a response body alongside a redirect to recognize the
 * captive portal, so the 404 handler doubles as the fallback trigger for
 * any URL we haven't explicitly mapped. */
static esp_err_t http_404_handler(httpd_req_t *req, httpd_err_code_t err) {
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, "Redirecting to the esp32-nat-router setup page", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

esp_err_t http_portal_start(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 16;
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    static const httpd_uri_t root_uri = {.uri = "/", .method = HTTP_GET, .handler = root_get_handler};
    static const httpd_uri_t scan_uri = {.uri = "/scan", .method = HTTP_GET, .handler = scan_get_handler};
    static const httpd_uri_t status_uri = {.uri = "/status", .method = HTTP_GET, .handler = status_get_handler};
    static const httpd_uri_t connect_uri = {.uri = "/connect", .method = HTTP_POST, .handler = connect_post_handler};
    static const httpd_uri_t android_uri = {.uri = "/generate_204", .method = HTTP_GET, .handler = generate204_handler};
    static const httpd_uri_t android_uri2 = {.uri = "/gen_204", .method = HTTP_GET, .handler = generate204_handler};
    static const httpd_uri_t apple_uri = {.uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = apple_probe_handler};
    static const httpd_uri_t win_test_uri = {
        .uri = "/connecttest.txt", .method = HTTP_GET, .handler = win_probe_handler, .user_ctx = (void *)"Microsoft Connect Test"};
    static const httpd_uri_t win_ncsi_uri = {
        .uri = "/ncsi.txt", .method = HTTP_GET, .handler = win_probe_handler, .user_ctx = (void *)"Microsoft NCSI"};

    httpd_register_uri_handler(server, &root_uri);
    httpd_register_uri_handler(server, &scan_uri);
    httpd_register_uri_handler(server, &status_uri);
    httpd_register_uri_handler(server, &connect_uri);
    httpd_register_uri_handler(server, &android_uri);
    httpd_register_uri_handler(server, &android_uri2);
    httpd_register_uri_handler(server, &apple_uri);
    httpd_register_uri_handler(server, &win_test_uri);
    httpd_register_uri_handler(server, &win_ncsi_uri);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, http_404_handler);

    ESP_LOGI(TAG, "Portal HTTP server started");
    return ESP_OK;
}
