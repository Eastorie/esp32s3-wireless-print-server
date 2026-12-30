#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t wsd_service_start(uint16_t http_port, uint16_t ipp_port);
void wsd_service_get_uuid(char *buf, size_t buf_len);

#ifdef __cplusplus
}
#endif
