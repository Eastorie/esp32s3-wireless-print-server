#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool running;
    bool job_active;
    uint32_t total_jobs;
    uint64_t total_bytes;
    char last_error[64];
} tcp_print_stats_t;

esp_err_t tcp_print_server_start(uint16_t port);
void tcp_print_server_get_stats(tcp_print_stats_t *out_stats);

#ifdef __cplusplus
}
#endif
