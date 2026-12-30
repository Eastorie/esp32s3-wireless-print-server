#include "wsd_service.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "usb_printer.h"
#include "wifi_manager.h"

#define TAG "wsd_svc"
#define WSD_MCAST_ADDR "239.255.255.250"
#define WSD_MCAST_PORT 3702

static bool s_started = false;
static uint16_t s_http_port = 80;
static uint16_t s_ipp_port = 631;
static char s_uuid[48] = {0};

void wsd_service_get_uuid(char *buf, size_t buf_len)
{
    if (!buf || buf_len == 0) {
        return;
    }
    if (s_uuid[0] == '\0') {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(s_uuid, sizeof(s_uuid),
                 "urn:uuid:e5320001-7c24-4000-8000-%02x%02x%02x%02x%02x%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    strncpy(buf, s_uuid, buf_len - 1);
    buf[buf_len - 1] = '\0';
}

static bool extract_xml_tag_value(const char *xml, const char *tag_suffix, char *out, size_t out_len)
{
    char open_pat[64];
    snprintf(open_pat, sizeof(open_pat), ":%s>", tag_suffix);
    const char *p = strstr(xml, open_pat);
    if (!p) {
        snprintf(open_pat, sizeof(open_pat), "<%s>", tag_suffix);
        p = strstr(xml, open_pat);
        if (!p) {
            return false;
        }
    }
    p += strlen(open_pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    const char *end = strchr(p, '<');
    if (!end || end <= p) {
        return false;
    }
    size_t len = (size_t)(end - p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n')) {
        len--;
    }
    if (len >= out_len) {
        len = out_len - 1;
    }
    memcpy(out, p, len);
    out[len] = '\0';
    return len > 0;
}

static void wsd_task(void *arg)
{
    (void)arg;
    char *rx_buf = malloc(2048);
    char *tx_buf = malloc(2048);
    if (!rx_buf || !tx_buf) {
        free(rx_buf);
        free(tx_buf);
        vTaskDelete(NULL);
        return;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to create WSD UDP socket");
        free(rx_buf);
        free(tx_buf);
        vTaskDelete(NULL);
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(WSD_MCAST_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "WSD bind failed");
        close(sock);
        free(rx_buf);
        free(tx_buf);
        vTaskDelete(NULL);
        return;
    }

    struct ip_mreq mreq = {
        .imr_multiaddr.s_addr = inet_addr(WSD_MCAST_ADDR),
        .imr_interface.s_addr = htonl(INADDR_ANY),
    };
    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        ESP_LOGW(TAG, "WSD multicast join failed (retrying silently on receive)");
    }

    ESP_LOGI(TAG, "WS-Discovery responder listening on %s:%d", WSD_MCAST_ADDR, WSD_MCAST_PORT);

    char uuid[48];
    wsd_service_get_uuid(uuid, sizeof(uuid));
    uint32_t msg_seq = 1;

    while (true) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(sock, rx_buf, 2047, 0, (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            continue;
        }
        rx_buf[n] = '\0';

        if (!strstr(rx_buf, "Probe") || strstr(rx_buf, "ProbeMatches")) {
            continue;
        }
        if (!strstr(rx_buf, "Device") && !strstr(rx_buf, "PrintDeviceType") &&
            !strstr(rx_buf, "Types/>") && !strstr(rx_buf, ":Types></")) {
            continue;
        }

        char relates_to[96] = {0};
        if (!extract_xml_tag_value(rx_buf, "MessageID", relates_to, sizeof(relates_to))) {
            continue;
        }

        wifi_status_t wifi;
        wifi_manager_get_status(&wifi);
        if (!wifi.sta_connected || !wifi.ip[0]) {
            continue;
        }

        int len = snprintf(tx_buf, 2048,
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\" "
            "xmlns:wsa=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
            "xmlns:wsd=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
            "xmlns:wsdp=\"http://schemas.xmlsoap.org/ws/2006/02/devprof\" "
            "xmlns:wprt=\"http://schemas.microsoft.com/windows/2006/08/wdp/print\">"
            "<soap:Header>"
            "<wsa:To>http://schemas.xmlsoap.org/ws/2004/08/addressing/role/anonymous</wsa:To>"
            "<wsa:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/ProbeMatches</wsa:Action>"
            "<wsa:MessageID>urn:uuid:e5320002-7c24-4000-8000-%012lu</wsa:MessageID>"
            "<wsa:RelatesTo>%s</wsa:RelatesTo>"
            "<wsd:AppSequence InstanceId=\"1\" MessageNumber=\"%lu\"/>"
            "</soap:Header>"
            "<soap:Body>"
            "<wsd:ProbeMatches>"
            "<wsd:ProbeMatch>"
            "<wsa:EndpointReference><wsa:Address>%s</wsa:Address></wsa:EndpointReference>"
            "<wsd:Types>wsdp:Device wprt:PrintDeviceType</wsd:Types>"
            "<wsd:XAddrs>http://%s:%u/wsd ipp://%s:%u/ipp/print</wsd:XAddrs>"
            "<wsd:MetadataVersion>1</wsd:MetadataVersion>"
            "</wsd:ProbeMatch>"
            "</wsd:ProbeMatches>"
            "</soap:Body>"
            "</soap:Envelope>",
            (unsigned long)msg_seq,
            relates_to,
            (unsigned long)msg_seq,
            uuid,
            wifi.ip, (unsigned)s_http_port,
            wifi.ip, (unsigned)s_ipp_port);

        if (len > 0 && len < 2048) {
            sendto(sock, tx_buf, (size_t)len, 0, (struct sockaddr *)&from, from_len);
            msg_seq++;
        }
    }
}

esp_err_t wsd_service_start(uint16_t http_port, uint16_t ipp_port)
{
    s_http_port = http_port;
    s_ipp_port = ipp_port;
    if (s_started) {
        return ESP_OK;
    }
    char uuid[48];
    wsd_service_get_uuid(uuid, sizeof(uuid));
    if (xTaskCreatePinnedToCore(wsd_task, "wsd_svc", 4096, NULL, 4, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start WSD task");
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}
