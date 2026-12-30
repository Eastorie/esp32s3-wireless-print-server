#include "dns_portal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "dns_portal"
#define DNS_PORT 53

static volatile bool s_running = false;
static int s_sock = -1;
static uint32_t s_ap_ip_nbo = 0;

static void dns_task(void *arg)
{
    (void)arg;
    uint8_t rx[512];
    uint8_t tx[512];

    while (s_running) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int len = recvfrom(s_sock, rx, sizeof(rx), 0, (struct sockaddr *)&client_addr, &client_len);
        if (len < 12) {
            if (!s_running) {
                break;
            }
            continue;
        }

        if ((size_t)len + 16 > sizeof(tx)) {
            continue;
        }

        memcpy(tx, rx, (size_t)len);
        tx[2] = 0x81;
        tx[3] = 0x80;
        tx[6] = 0x00;
        tx[7] = 0x01;
        tx[8] = 0x00;
        tx[9] = 0x00;
        tx[10] = 0x00;
        tx[11] = 0x00;

        int pos = len;
        tx[pos++] = 0xC0;
        tx[pos++] = 0x0C;
        tx[pos++] = 0x00;
        tx[pos++] = 0x01;
        tx[pos++] = 0x00;
        tx[pos++] = 0x01;
        tx[pos++] = 0x00;
        tx[pos++] = 0x00;
        tx[pos++] = 0x00;
        tx[pos++] = 0x3C;
        tx[pos++] = 0x00;
        tx[pos++] = 0x04;
        memcpy(&tx[pos], &s_ap_ip_nbo, 4);
        pos += 4;

        sendto(s_sock, tx, (size_t)pos, 0, (struct sockaddr *)&client_addr, client_len);
    }

    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    vTaskDelete(NULL);
}

esp_err_t dns_portal_start(const char *ap_ip)
{
    if (s_running) {
        return ESP_OK;
    }
    struct in_addr addr;
    if (inet_aton(ap_ip, &addr) == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    s_ap_ip_nbo = addr.s_addr;

    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0) {
        ESP_LOGE(TAG, "socket failed: errno=%d", errno);
        return ESP_FAIL;
    }

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(s_sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        ESP_LOGE(TAG, "bind failed: errno=%d", errno);
        close(s_sock);
        s_sock = -1;
        return ESP_FAIL;
    }

    s_running = true;
    xTaskCreate(dns_task, "dns_portal", 3072, NULL, 3, NULL);
    ESP_LOGI(TAG, "Captive portal DNS started -> %s", ap_ip);
    return ESP_OK;
}

void dns_portal_stop(void)
{
    s_running = false;
    if (s_sock >= 0) {
        shutdown(s_sock, SHUT_RDWR);
    }
}
