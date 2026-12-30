#include "app_config.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ipp_server.h"
#include "mdns_service.h"
#include "nvs_flash.h"
#include "tcp_print_server.h"
#include "usb_printer.h"
#include "web_server.h"
#include "wifi_manager.h"
#include "wsd_service.h"

#define TAG "app_main"

static TaskHandle_t s_main_task = NULL;

static void on_printer_state_change(const usb_printer_info_t *info)
{
    mdns_service_update_printer(info);
}

static void on_wifi_ready(const wifi_status_t *status)
{
    if (status->sta_connected && s_main_task != NULL) {
        xTaskNotifyGive(s_main_task);
    }
}

void app_main(void)
{
    s_main_task = xTaskGetCurrentTaskHandle();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "Starting ESP32-S3 Wireless Print Server");

    ESP_ERROR_CHECK(usb_printer_init(on_printer_state_change));
    ESP_ERROR_CHECK(wifi_manager_init(on_wifi_ready));
    ESP_ERROR_CHECK(tcp_print_server_start(APP_TCP_PRINT_PORT));
    ESP_ERROR_CHECK(ipp_server_start(APP_IPP_PORT));
    ESP_ERROR_CHECK(web_server_start(APP_HTTP_PORT));

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        wifi_status_t wifi;
        wifi_manager_get_status(&wifi);
        if (wifi.sta_connected) {
            mdns_service_start(wifi.hostname, APP_TCP_PRINT_PORT, APP_IPP_PORT, APP_HTTP_PORT, wifi.ip);
            wsd_service_start(APP_HTTP_PORT, APP_IPP_PORT);
            usb_printer_info_t info;
            usb_printer_get_info(&info);
            mdns_service_update_printer(&info);
        }
    }
}
