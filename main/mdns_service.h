#pragma once

#include "esp_err.h"
#include "usb_printer.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t mdns_service_start(const char *hostname, uint16_t tcp_port, uint16_t ipp_port, uint16_t http_port, const char *ip_str);
void mdns_service_update_printer(const usb_printer_info_t *info);

#ifdef __cplusplus
}
#endif
