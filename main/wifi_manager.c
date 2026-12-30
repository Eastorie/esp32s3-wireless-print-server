#include "wifi_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app_config.h"
#include "dns_portal.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define TAG "wifi_mgr"
#define MAX_SCAN_RECORDS 24
#define MAX_SCAN_ITEMS   16

static SemaphoreHandle_t s_mutex;
static wifi_status_t s_status;
static wifi_ready_cb_t s_ready_cb;
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static int s_retry_count = 0;
static bool s_scanning = false;
static wifi_scan_item_t s_scan_items[MAX_SCAN_ITEMS];
static uint16_t s_scan_item_count = 0;
static char s_scan_err[48];

static void sanitize_hostname(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] != '\0' && j + 1 < dst_size; i++) {
        char c = src[i];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') {
            dst[j++] = c;
        } else if (c >= 'A' && c <= 'Z') {
            dst[j++] = (char)(c - 'A' + 'a');
        }
    }
    dst[j] = '\0';
    if (j == 0) {
        strncpy(dst, APP_DEFAULT_HOSTNAME, dst_size - 1);
        dst[dst_size - 1] = '\0';
    }
}

static void load_config(char *ssid, size_t ssid_len,
                        char *pass, size_t pass_len,
                        char *host, size_t host_len)
{
    ssid[0] = '\0';
    pass[0] = '\0';
    strncpy(host, APP_DEFAULT_HOSTNAME, host_len - 1);
    host[host_len - 1] = '\0';

    nvs_handle_t nvs;
    if (nvs_open(APP_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return;
    }
    size_t len = ssid_len;
    nvs_get_str(nvs, APP_NVS_KEY_SSID, ssid, &len);
    len = pass_len;
    nvs_get_str(nvs, APP_NVS_KEY_PASS, pass, &len);
    char raw_host[33] = {0};
    len = sizeof(raw_host);
    if (nvs_get_str(nvs, APP_NVS_KEY_HOST, raw_host, &len) == ESP_OK && raw_host[0] != '\0') {
        sanitize_hostname(raw_host, host, host_len);
    }
    nvs_close(nvs);
}

static void start_setup_ap(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    char ap_ssid[33];
    snprintf(ap_ssid, sizeof(ap_ssid), "%s%02X%02X", APP_AP_SSID_PREFIX, mac[4], mac[5]);

    wifi_config_t ap_cfg = {0};
    strncpy((char *)ap_cfg.ap.ssid, ap_ssid, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(ap_ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = APP_AP_MAX_CONN;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_status.ap_mode = true;
    s_status.sta_connected = false;
    strncpy(s_status.ap_ssid, ap_ssid, sizeof(s_status.ap_ssid) - 1);
    strncpy(s_status.ip, "192.168.4.1", sizeof(s_status.ip) - 1);
    wifi_status_t snapshot = s_status;
    xSemaphoreGive(s_mutex);

    dns_portal_start("192.168.4.1");
    ESP_LOGI(TAG, "Setup AP started: SSID='%s' IP=192.168.4.1", ap_ssid);
    if (s_ready_cb) {
        s_ready_cb(&snapshot);
    }
}

static int cmp_scan_item_rssi(const void *a, const void *b)
{
    const wifi_scan_item_t *ia = (const wifi_scan_item_t *)a;
    const wifi_scan_item_t *ib = (const wifi_scan_item_t *)b;
    return (int)ib->rssi - (int)ia->rssi;
}

static void process_scan_done(void)
{
    uint16_t ap_num = 0;
    esp_err_t err = esp_wifi_scan_get_ap_num(&ap_num);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_scan_get_ap_num failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_scanning = false;
        snprintf(s_scan_err, sizeof(s_scan_err), "%s", esp_err_to_name(err));
        xSemaphoreGive(s_mutex);
        return;
    }

    if (ap_num > MAX_SCAN_RECORDS) {
        ap_num = MAX_SCAN_RECORDS;
    }

    wifi_scan_item_t dedup[MAX_SCAN_ITEMS];
    uint16_t dedup_count = 0;
    char err_buf[48] = {0};

    if (ap_num > 0) {
        wifi_ap_record_t *records = calloc(ap_num, sizeof(wifi_ap_record_t));
        if (!records) {
            snprintf(err_buf, sizeof(err_buf), "ESP_ERR_NO_MEM");
        } else {
            err = esp_wifi_scan_get_ap_records(&ap_num, records);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "esp_wifi_scan_get_ap_records failed: %s", esp_err_to_name(err));
                snprintf(err_buf, sizeof(err_buf), "%s", esp_err_to_name(err));
            } else {
                for (uint16_t i = 0; i < ap_num; i++) {
                    const char *ssid = (const char *)records[i].ssid;
                    if (ssid[0] == '\0') {
                        continue;
                    }
                    bool merged = false;
                    for (uint16_t j = 0; j < dedup_count; j++) {
                        if (strcmp(dedup[j].ssid, ssid) == 0) {
                            if (records[i].rssi > dedup[j].rssi) {
                                dedup[j].rssi = records[i].rssi;
                            }
                            merged = true;
                            break;
                        }
                    }
                    if (!merged && dedup_count < MAX_SCAN_ITEMS) {
                        strncpy(dedup[dedup_count].ssid, ssid, sizeof(dedup[dedup_count].ssid) - 1);
                        dedup[dedup_count].ssid[sizeof(dedup[dedup_count].ssid) - 1] = '\0';
                        dedup[dedup_count].rssi = records[i].rssi;
                        dedup_count++;
                    }
                }
                if (dedup_count > 1) {
                    qsort(dedup, dedup_count, sizeof(dedup[0]), cmp_scan_item_rssi);
                }
                ESP_LOGI(TAG, "Wi-Fi scan done: %u raw, %u unique SSIDs", ap_num, dedup_count);
            }
            free(records);
        }
    } else {
        ESP_LOGI(TAG, "Wi-Fi scan done: 0 APs found");
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_scanning = false;
    if (err_buf[0] != '\0') {
        snprintf(s_scan_err, sizeof(s_scan_err), "%s", err_buf);
    } else {
        s_scan_err[0] = '\0';
        s_scan_item_count = dedup_count;
        if (dedup_count > 0) {
            memcpy(s_scan_items, dedup, dedup_count * sizeof(wifi_scan_item_t));
        }
    }
    xSemaphoreGive(s_mutex);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_status.ap_mode) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        process_scan_done();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.sta_connected = false;
        bool in_ap = s_status.ap_mode;
        xSemaphoreGive(s_mutex);

        if (!in_ap) {
            if (s_retry_count < APP_STA_MAX_RETRY) {
                s_retry_count++;
                ESP_LOGW(TAG, "Wi-Fi disconnected, retrying (%d/%d)...", s_retry_count, APP_STA_MAX_RETRY);
                esp_wifi_connect();
            } else {
                ESP_LOGW(TAG, "Failed to connect to Wi-Fi, falling back to Setup AP mode");
                start_setup_ap();
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        s_retry_count = 0;

        char ip_buf[16];
        snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&event->ip_info.ip));

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_status.ap_mode = false;
        s_status.sta_connected = true;
        strncpy(s_status.ip, ip_buf, sizeof(s_status.ip) - 1);
        wifi_status_t snapshot = s_status;
        xSemaphoreGive(s_mutex);

        dns_portal_stop();
        ESP_LOGI(TAG, "Connected to Wi-Fi '%s', IP=%s", snapshot.ssid, snapshot.ip);
        if (s_ready_cb) {
            s_ready_cb(&snapshot);
        }
    }
}

static void reset_button_task(void *arg)
{
    (void)arg;
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << APP_RESET_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_cfg);

    int held_ms = 0;
    while (true) {
        if (gpio_get_level(APP_RESET_BUTTON_GPIO) == 0) {
            held_ms += 100;
            if (held_ms >= APP_RESET_HOLD_MS) {
                ESP_LOGW(TAG, "BOOT button held %dms -> clearing Wi-Fi config & rebooting", APP_RESET_HOLD_MS);
                wifi_manager_clear_config();
                vTaskDelay(pdMS_TO_TICKS(200));
                esp_restart();
            }
        } else {
            held_ms = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

esp_err_t wifi_manager_init(wifi_ready_cb_t ready_cb)
{
    s_ready_cb = ready_cb;
    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) {
        return ESP_ERR_NO_MEM;
    }

    char ssid[33] = {0};
    char pass[65] = {0};
    char host[33] = {0};
    load_config(ssid, sizeof(ssid), pass, sizeof(pass), host, sizeof(host));

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strncpy(s_status.ssid, ssid, sizeof(s_status.ssid) - 1);
    strncpy(s_status.hostname, host, sizeof(s_status.hostname) - 1);
    xSemaphoreGive(s_mutex);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (s_sta_netif) {
        esp_netif_set_hostname(s_sta_netif, host);
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    xTaskCreate(reset_button_task, "btn_reset", 2560, NULL, 2, NULL);

    if (ssid[0] != '\0') {
        wifi_config_t sta_cfg = {0};
        strncpy((char *)sta_cfg.sta.ssid, ssid, sizeof(sta_cfg.sta.ssid) - 1);
        strncpy((char *)sta_cfg.sta.password, pass, sizeof(sta_cfg.sta.password) - 1);
        sta_cfg.sta.threshold.authmode = (pass[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

        ESP_LOGI(TAG, "Connecting to saved Wi-Fi '%s' (host=%s.local)...", ssid, host);
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
        ESP_ERROR_CHECK(esp_wifi_start());
    } else {
        ESP_LOGI(TAG, "No saved Wi-Fi credentials, starting Setup AP mode");
        start_setup_ap();
    }

    return ESP_OK;
}

void wifi_manager_get_status(wifi_status_t *out_status)
{
    if (!out_status) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out_status = s_status;
    xSemaphoreGive(s_mutex);
}

esp_err_t wifi_manager_save_config(const char *ssid, const char *password, const char *hostname)
{
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    char clean_host[33];
    sanitize_hostname(hostname, clean_host, sizeof(clean_host));

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(APP_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, APP_NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, APP_NVS_KEY_PASS, password ? password : "");
    }
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, APP_NVS_KEY_HOST, clean_host);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

esp_err_t wifi_manager_clear_config(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(APP_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    nvs_erase_key(nvs, APP_NVS_KEY_SSID);
    nvs_erase_key(nvs, APP_NVS_KEY_PASS);
    err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

esp_err_t wifi_manager_start_scan(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_scanning) {
        xSemaphoreGive(s_mutex);
        return ESP_OK;
    }
    s_scanning = true;
    s_scan_err[0] = '\0';
    xSemaphoreGive(s_mutex);

    wifi_scan_config_t scan_cfg = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = {
            .min = 60,
            .max = 120,
        },
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_scanning = false;
        snprintf(s_scan_err, sizeof(s_scan_err), "%s", esp_err_to_name(err));
        xSemaphoreGive(s_mutex);
        return err;
    }
    ESP_LOGI(TAG, "Started async Wi-Fi scan");
    return ESP_OK;
}

void wifi_manager_get_scan_results(wifi_scan_item_t *items, uint16_t max_items,
                                   uint16_t *out_count, bool *out_scanning,
                                   char *out_err, size_t err_size)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (out_scanning) {
        *out_scanning = s_scanning;
    }
    if (out_err && err_size > 0) {
        strncpy(out_err, s_scan_err, err_size - 1);
        out_err[err_size - 1] = '\0';
    }
    uint16_t count = s_scan_item_count;
    if (items && max_items > 0) {
        if (count > max_items) {
            count = max_items;
        }
        if (count > 0) {
            memcpy(items, s_scan_items, count * sizeof(wifi_scan_item_t));
        }
    }
    if (out_count) {
        *out_count = count;
    }
    xSemaphoreGive(s_mutex);
}
