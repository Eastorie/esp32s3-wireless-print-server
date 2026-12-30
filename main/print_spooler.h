#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "raster_decoder.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SPOOL_CHUNK_SIZE       (32u * 1024u)
#define SPOOL_MAX_TOTAL_BYTES  (6u * 1024u * 1024u)
#define SPOOL_MAX_JOBS         8

typedef struct spool_job spool_job_t;

typedef void (*spool_job_state_cb_t)(uint32_t job_id, int ipp_state,
                                     uint32_t pages, uint64_t bytes,
                                     esp_err_t err);

typedef struct {
    bool job_active;
    uint32_t queued_jobs;
    uint64_t queued_bytes;
    uint32_t max_bytes;
} spool_stats_t;

esp_err_t print_spooler_init(spool_job_state_cb_t state_cb);
spool_job_t *print_spooler_begin(uint32_t job_id, raster_format_t fmt,
                                 const char *job_name, int copies);
esp_err_t print_spooler_write(spool_job_t *job, const uint8_t *data, size_t len);
esp_err_t print_spooler_commit(spool_job_t *job);
void print_spooler_abort(spool_job_t *job);
void print_spooler_get_stats(spool_stats_t *out_stats);

#ifdef __cplusplus
}
#endif
