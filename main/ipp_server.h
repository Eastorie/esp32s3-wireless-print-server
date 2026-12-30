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
    uint32_t queued_jobs;
    uint64_t queued_bytes;
    uint32_t total_jobs;
    uint32_t total_pages;
    uint64_t total_bytes;
    char last_error[64];
} ipp_stats_t;

esp_err_t ipp_server_start(uint16_t port);
void ipp_server_get_stats(ipp_stats_t *out_stats);

#ifdef __cplusplus
}
#endif
