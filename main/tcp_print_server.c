#include "tcp_print_server.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb_printer.h"

#define TAG "tcp_9100"
#define RECV_BUF_SIZE      4096
#define CLIENT_RCV_TIMEOUT 30

static uint16_t s_port = 9100;
static SemaphoreHandle_t s_stats_mutex;
static tcp_print_stats_t s_stats;

static void set_error(const char *msg)
{
    xSemaphoreTake(s_stats_mutex, portMAX_DELAY);
    strncpy(s_stats.last_error, msg, sizeof(s_stats.last_error) - 1);
    s_stats.last_error[sizeof(s_stats.last_error) - 1] = '\0';
    xSemaphoreGive(s_stats_mutex);
}

static void tcp_server_task(void *arg)
{
    (void)arg;
    uint8_t *buf = malloc(RECV_BUF_SIZE);
    if (!buf) {
        ESP_LOGE(TAG, "Failed to allocate receive buffer");
        vTaskDelete(NULL);
        return;
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d", errno);
        free(buf);
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(s_port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind(%u) failed: errno=%d", s_port, errno);
        close(listen_fd);
        free(buf);
        vTaskDelete(NULL);
        return;
    }

    if (listen(listen_fd, 4) != 0) {
        ESP_LOGE(TAG, "listen() failed: errno=%d", errno);
        close(listen_fd);
        free(buf);
        vTaskDelete(NULL);
        return;
    }

    xSemaphoreTake(s_stats_mutex, portMAX_DELAY);
    s_stats.running = true;
    xSemaphoreGive(s_stats_mutex);

    ESP_LOGI(TAG, "Raw TCP print server listening on port %u", s_port);

    while (true) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            ESP_LOGW(TAG, "accept() failed: errno=%d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (!usb_printer_is_connected()) {
            ESP_LOGW(TAG, "Rejected print job: no USB printer connected");
            set_error("No USB printer connected");
            close(client_fd);
            continue;
        }

        struct timeval tv = {
            .tv_sec = CLIENT_RCV_TIMEOUT,
            .tv_usec = 0,
        };
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        xSemaphoreTake(s_stats_mutex, portMAX_DELAY);
        s_stats.job_active = true;
        s_stats.total_jobs++;
        s_stats.last_error[0] = '\0';
        uint32_t job_id = s_stats.total_jobs;
        xSemaphoreGive(s_stats_mutex);

        ESP_LOGI(TAG, "Job #%lu started", (unsigned long)job_id);
        uint64_t job_bytes = 0;

        while (true) {
            int n = recv(client_fd, buf, RECV_BUF_SIZE, 0);
            if (n == 0) {
                break;
            }
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    ESP_LOGW(TAG, "Job #%lu idle timeout", (unsigned long)job_id);
                    set_error("Client idle timeout");
                } else {
                    ESP_LOGW(TAG, "Job #%lu recv errno=%d", (unsigned long)job_id, errno);
                    set_error("Socket receive error");
                }
                break;
            }

            esp_err_t err = usb_printer_write(buf, (size_t)n, 10000);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Job #%lu USB write failed: %s", (unsigned long)job_id, esp_err_to_name(err));
                set_error(esp_err_to_name(err));
                break;
            }

            job_bytes += (uint64_t)n;
            xSemaphoreTake(s_stats_mutex, portMAX_DELAY);
            s_stats.total_bytes += (uint64_t)n;
            xSemaphoreGive(s_stats_mutex);
        }

        close(client_fd);
        xSemaphoreTake(s_stats_mutex, portMAX_DELAY);
        s_stats.job_active = false;
        xSemaphoreGive(s_stats_mutex);

        ESP_LOGI(TAG, "Job #%lu finished (%llu bytes)", (unsigned long)job_id, (unsigned long long)job_bytes);
    }
}

esp_err_t tcp_print_server_start(uint16_t port)
{
    s_port = port;
    if (!s_stats_mutex) {
        s_stats_mutex = xSemaphoreCreateMutex();
        if (!s_stats_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }
    BaseType_t ok = xTaskCreate(tcp_server_task, "tcp_9100", 6144, NULL, 4, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

void tcp_print_server_get_stats(tcp_print_stats_t *out_stats)
{
    if (!out_stats) {
        return;
    }
    xSemaphoreTake(s_stats_mutex, portMAX_DELAY);
    *out_stats = s_stats;
    xSemaphoreGive(s_stats_mutex);
}
