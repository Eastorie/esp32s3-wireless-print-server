#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RASTER_FMT_AUTO = 0,
    RASTER_FMT_URF,
    RASTER_FMT_PWG,
    RASTER_FMT_RAW,
} raster_format_t;

typedef struct raster_ctx raster_ctx_t;

raster_ctx_t *raster_decoder_create(raster_format_t fmt, const char *job_name, int copies);
esp_err_t raster_decoder_feed(raster_ctx_t *ctx, const uint8_t *data, size_t len);
esp_err_t raster_decoder_finish(raster_ctx_t *ctx, uint32_t *out_pages);
void raster_decoder_destroy(raster_ctx_t *ctx);

#ifdef __cplusplus
}
#endif
