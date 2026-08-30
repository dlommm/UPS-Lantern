// Minimal DNS responder for the captive portal: answers every A query with the
// provisioning AP's own address so any hostname the client tries lands on the
// setup page.

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "lwip/sockets.h"

#include "net_wifi.h"

static const char *TAG = "dns_hijack";

#define DNS_PORT 53
#define DNS_MAX_PKT 512

static TaskHandle_t s_task;
static volatile bool s_run;
static uint32_t s_resolve_ip_be;

// DNS header is 12 bytes: id(2) flags(2) qd(2) an(2) ns(2) ar(2)
static int build_response(const uint8_t *req, int req_len, uint8_t *resp, int cap)
{
    if (req_len < 12 || cap < req_len + 16) return 0;

    // Copy the request (header + question) and patch it into a response.
    memcpy(resp, req, req_len);
    resp[2] = 0x81; // QR=1 (response), opcode 0, AA=1
    resp[3] = 0x80; // RA=1, rcode 0
    resp[6] = 0x00; resp[7] = 0x01; // ANCOUNT = 1
    resp[8] = 0x00; resp[9] = 0x00; // NSCOUNT = 0
    resp[10] = 0x00; resp[11] = 0x00; // ARCOUNT = 0

    // Find the end of the question section (single question assumed).
    int i = 12;
    while (i < req_len && req[i] != 0) i += req[i] + 1;
    i += 5; // null label + QTYPE(2) + QCLASS(2)
    if (i > req_len) return 0;

    int n = i;
    // Answer: pointer to name at offset 12, TYPE A, CLASS IN, TTL 60, RDLEN 4, IP
    resp[n++] = 0xC0; resp[n++] = 0x0C;
    resp[n++] = 0x00; resp[n++] = 0x01; // TYPE A
    resp[n++] = 0x00; resp[n++] = 0x01; // CLASS IN
    resp[n++] = 0x00; resp[n++] = 0x00; resp[n++] = 0x00; resp[n++] = 0x3C; // TTL 60
    resp[n++] = 0x00; resp[n++] = 0x04; // RDLENGTH
    memcpy(&resp[n], &s_resolve_ip_be, 4);
    n += 4;
    return n;
}

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket failed");
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind failed");
        close(sock);
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = {.tv_sec = 1};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t req[DNS_MAX_PKT], resp[DNS_MAX_PKT + 16];
    while (s_run) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock, req, sizeof(req), 0,
                           (struct sockaddr *)&from, &from_len);
        if (len <= 0) continue;
        int resp_len = build_response(req, len, resp, sizeof(resp));
        if (resp_len > 0) {
            sendto(sock, resp, resp_len, 0, (struct sockaddr *)&from, from_len);
        }
    }
    close(sock);
    s_task = NULL;
    vTaskDelete(NULL);
}

void dns_hijack_start(uint32_t resolve_ip_be)
{
    if (s_task) return;
    s_resolve_ip_be = resolve_ip_be;
    s_run = true;
    xTaskCreate(dns_task, "dns_hijack", 3072, NULL, 5, &s_task);
    ESP_LOGI(TAG, "captive DNS up");
}

void dns_hijack_stop(void)
{
    s_run = false;
}
