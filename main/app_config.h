#pragma once

#define APP_DEFAULT_HOSTNAME      "printer"
#define APP_TCP_PRINT_PORT        9100
#define APP_IPP_PORT              631
#define APP_HTTP_PORT             80
#define APP_AP_SSID_PREFIX        "ESP32-PrintServer-"
#define APP_AP_MAX_CONN           4
#define APP_STA_MAX_RETRY         6
#define APP_RESET_BUTTON_GPIO     0
#define APP_RESET_HOLD_MS         3000

#define APP_NVS_NAMESPACE         "printcfg"
#define APP_NVS_KEY_SSID          "ssid"
#define APP_NVS_KEY_PASS          "pass"
#define APP_NVS_KEY_HOST          "host"
