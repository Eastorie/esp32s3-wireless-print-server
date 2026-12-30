#include "mdns_service.h"

#include <stdio.h>
#include "esp_mac.h"
#include "esp_log.h"
#include "mdns.h"

#define TAG "mdns_svc"
#define SVC_INSTANCE "ESP32-S3 AirPrint"

static bool s_started = false;
static uint16_t s_tcp_port = 9100;
static uint16_t s_ipp_port = 631;

esp_err_t mdns_service_start(const char *hostname, uint16_t tcp_port, uint16_t ipp_port, uint16_t http_port, const char *ip_str)
{
    if (s_started) {
        return ESP_OK;
    }
    s_tcp_port = tcp_port;
    s_ipp_port = ipp_port;

    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return err;
    }

    mdns_hostname_set(hostname);
    mdns_instance_name_set(SVC_INSTANCE);

    mdns_service_add(SVC_INSTANCE, "_http", "_tcp", http_port, NULL, 0);

    mdns_txt_item_t pdl_txt[] = {
        {"txtvers", "1"},
        {"qtotal", "1"},
        {"ty", "ESP32-S3 USB Print Server"},
        {"product", "(ESP32-S3 USB Print Server)"},
        {"pdl", "application/octet-stream"},
        {"priority", "50"},
    };
    mdns_service_add(SVC_INSTANCE, "_pdl-datastream", "_tcp",
                     tcp_port, pdl_txt, sizeof(pdl_txt) / sizeof(pdl_txt[0]));

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char uuid[48];
    snprintf(uuid, sizeof(uuid), "35334553-5033-4149-5250-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    char admin_url[64];
    snprintf(admin_url, sizeof(admin_url), "http://%s/", (ip_str && ip_str[0]) ? ip_str : "printer.local");

    mdns_txt_item_t ipp_txt[] = {
        {"txtvers", "1"},
        {"qtotal", "1"},
        {"rp", "ipp/print"},
        {"ty", "FX DocuPrint P225 db"},
        {"product", "(FX DocuPrint P225 db)"},
        {"pdl", "image/urf,image/pwg-raster,application/octet-stream"},
        {"URF", "V1.4,W8,SRGB24,RS300,DM1,IS1,PQ4"},
        {"Color", "F"},
        {"Duplex", "F"},
        {"Scan", "F"},
        {"Fax", "F"},
        {"Copies", "T"},
        {"kind", "document"},
        {"note", "ESP32-S3 AirPrint Bridge"},
        {"UUID", uuid},
        {"adminurl", admin_url},
        {"air", "none"},
    };
    mdns_service_add(SVC_INSTANCE, "_ipp", "_tcp",
                     ipp_port, ipp_txt, sizeof(ipp_txt) / sizeof(ipp_txt[0]));
    mdns_service_subtype_add_for_host(SVC_INSTANCE, "_ipp", "_tcp", NULL, "_universal");

    s_started = true;
    ESP_LOGI(TAG, "mDNS started: http://%s.local/ | ipp://%s.local:%u/ipp/print | socket://%s.local:%u",
             hostname, hostname, ipp_port, hostname, tcp_port);
    return ESP_OK;
}

void mdns_service_update_printer(const usb_printer_info_t *info)
{
    if (!s_started || !info) {
        return;
    }

    char ty[140];
    char product[150];
    if (info->connected) {
        snprintf(ty, sizeof(ty), "%s %s", info->manufacturer, info->model);
        snprintf(product, sizeof(product), "(%s %s)", info->manufacturer, info->model);
    } else {
        snprintf(ty, sizeof(ty), "ESP32-S3 USB Print Server (Offline)");
        snprintf(product, sizeof(product), "(ESP32-S3 USB Print Server)");
    }

    mdns_service_txt_item_set("_pdl-datastream", "_tcp", "ty", ty);
    mdns_service_txt_item_set("_pdl-datastream", "_tcp", "product", product);
    mdns_service_txt_item_set("_pdl-datastream", "_tcp", "pdl",
                              (info->connected && info->command_set[0]) ? info->command_set : "application/octet-stream");
    mdns_service_port_set("_pdl-datastream", "_tcp", s_tcp_port);

    mdns_service_txt_item_set("_ipp", "_tcp", "ty", ty);
    mdns_service_txt_item_set("_ipp", "_tcp", "product", product);
    mdns_service_port_set("_ipp", "_tcp", s_ipp_port);
}
