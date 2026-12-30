#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_wifi_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool ap_mode;
    bool sta_connected;
    char ssid[33];
    char ap_ssid[33];
    char ip[16];
    char hostname[33];
} wifi_status_t;

typedef void (*wifi_ready_cb_t)(const wifi_status_t *status);

typedef struct {
    char ssid[33];
    int8_t rssi;
} wifi_scan_item_t;

esp_err_t wifi_manager_init(wifi_ready_cb_t ready_cb);
void wifi_manager_get_status(wifi_status_t *out_status);
esp_err_t wifi_manager_save_config(const char *ssid, const char *password, const char *hostname);
esp_err_t wifi_manager_clear_config(void);
esp_err_t wifi_manager_start_scan(void);
void wifi_manager_get_scan_results(wifi_scan_item_t *items, uint16_t max_items,
                                   uint16_t *out_count, bool *out_scanning,
                                   char *out_err, size_t err_size);

#ifdef __cplusplus
}
#endif
