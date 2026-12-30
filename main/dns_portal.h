#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t dns_portal_start(const char *ap_ip);
void dns_portal_stop(void);

#ifdef __cplusplus
}
#endif
