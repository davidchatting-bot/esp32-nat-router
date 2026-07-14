#include "captive_dns.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "wifi_net.h"

static const char *TAG = "captive_dns";

#define DNS_PORT 53
#define DNS_MAX_LEN 512

/* The AP's own address - every A query gets answered with this. */
static const uint8_t s_ap_ip[4] = {192, 168, 4, 1};

#pragma pack(push, 1)
typedef struct {
    uint16_t id;
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t nscount;
    uint16_t arcount;
} dns_header_t;
#pragma pack(pop)

/* Parses a single-question DNS query and writes a response that echoes the
 * question and, for A queries, appends one answer record pointing at
 * s_ap_ip. Returns the response length, or -1 if the request couldn't be
 * parsed. */
static int build_response(const uint8_t *req, int req_len, uint8_t *resp, int resp_cap) {
    if (req_len < (int)sizeof(dns_header_t)) {
        return -1;
    }

    dns_header_t hdr;
    memcpy(&hdr, req, sizeof(hdr));
    if (ntohs(hdr.qdcount) != 1) {
        return -1;
    }

    int pos = sizeof(dns_header_t);
    while (pos < req_len && req[pos] != 0) {
        uint8_t label_len = req[pos];
        if (label_len & 0xC0) {
            return -1; /* compression pointer in a question - not expected */
        }
        pos += 1 + label_len;
    }
    if (pos >= req_len) {
        return -1;
    }
    pos += 1; /* terminating zero byte of QNAME */
    if (pos + 4 > req_len) {
        return -1;
    }

    uint16_t qtype;
    memcpy(&qtype, req + pos, 2);
    pos += 4; /* QTYPE + QCLASS */

    if (pos > resp_cap) {
        return -1;
    }
    memcpy(resp, req, pos); /* header + echoed question */

    dns_header_t *rhdr = (dns_header_t *)resp;
    rhdr->flags = htons(0x8180); /* standard response, recursion available, no error */
    rhdr->qdcount = htons(1);

    int out_len = pos;

    if (ntohs(qtype) == 1 /* A */) {
        uint8_t answer[16];
        int a = 0;
        answer[a++] = 0xC0;
        answer[a++] = 0x0C; /* name = pointer to offset 12 */
        answer[a++] = 0x00;
        answer[a++] = 0x01; /* TYPE A */
        answer[a++] = 0x00;
        answer[a++] = 0x01; /* CLASS IN */
        answer[a++] = 0x00;
        answer[a++] = 0x00;
        answer[a++] = 0x00;
        answer[a++] = 0x3C; /* TTL 60s */
        answer[a++] = 0x00;
        answer[a++] = 0x04; /* RDLENGTH 4 */
        memcpy(answer + a, s_ap_ip, 4);
        a += 4;

        if (out_len + a > resp_cap) {
            return -1;
        }
        memcpy(resp + out_len, answer, a);
        out_len += a;
        rhdr->ancount = htons(1);
    } else {
        /* Non-A queries (e.g. AAAA) get an empty answer section so the
         * client falls back to IPv4 quickly instead of waiting/erroring. */
        rhdr->ancount = htons(0);
    }

    return out_len;
}

/* Once STA is connected, we stop hijacking and instead proxy the raw query
 * to the real upstream DNS server (learned via STA-side DHCP), relaying its
 * reply back verbatim. Without this, every domain - including real
 * websites - would keep resolving to our own IP forever, which is what
 * makes the AP look "connected" but unable to actually reach the internet. */
static int forward_to_upstream(const uint8_t *req, int req_len, uint8_t *resp, int resp_cap) {
    esp_ip4_addr_t upstream;
    if (!wifi_net_get_upstream_dns(&upstream)) {
        return -1;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return -1;
    }

    struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dest = {0};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(DNS_PORT);
    dest.sin_addr.s_addr = upstream.addr;

    if (sendto(sock, req, req_len, 0, (struct sockaddr *)&dest, sizeof(dest)) < 0) {
        close(sock);
        return -1;
    }

    int len = recvfrom(sock, resp, resp_cap, 0, NULL, NULL);
    close(sock);
    return len;
}

static void dns_task(void *arg) {
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to create DNS socket");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DNS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind DNS socket to port %d", DNS_PORT);
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Captive-portal DNS hijack listening on :%d", DNS_PORT);

    static uint8_t req[DNS_MAX_LEN];
    static uint8_t resp[DNS_MAX_LEN];
    while (1) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock, req, sizeof(req), 0, (struct sockaddr *)&from, &from_len);
        if (len <= 0) {
            continue;
        }

        int resp_len = wifi_net_is_sta_connected() ? forward_to_upstream(req, len, resp, sizeof(resp))
                                                     : build_response(req, len, resp, sizeof(resp));
        if (resp_len > 0) {
            sendto(sock, resp, resp_len, 0, (struct sockaddr *)&from, from_len);
        }
    }
}

esp_err_t captive_dns_start(void) {
    BaseType_t ok = xTaskCreate(dns_task, "captive_dns", 4096, NULL, 5, NULL);
    return ok == pdPASS ? ESP_OK : ESP_FAIL;
}
