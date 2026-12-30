#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool connected;
    uint16_t vid;
    uint16_t pid;
    uint8_t interface_num;
    uint8_t alt_setting;
    uint8_t protocol;
    uint8_t ep_out;
    uint16_t ep_out_mps;
    uint8_t ep_in;
    char manufacturer[64];
    char model[64];
    char command_set[128];
    char device_class[32];
    char raw_device_id[256];
} usb_printer_info_t;

typedef void (*usb_printer_state_cb_t)(const usb_printer_info_t *info);

esp_err_t usb_printer_init(usb_printer_state_cb_t state_cb);
bool usb_printer_is_connected(void);
bool usb_printer_is_ipp_usb(void);
void usb_printer_get_info(usb_printer_info_t *out_info);
esp_err_t usb_printer_write(const uint8_t *data, size_t len, uint32_t timeout_ms);
esp_err_t usb_printer_read(uint8_t *buf, size_t max_len, size_t *out_len, uint32_t timeout_ms);
esp_err_t usb_printer_print_test_page(const char *hostname, const char *ip_str);

#ifdef __cplusplus
}
#endif
