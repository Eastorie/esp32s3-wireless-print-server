#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HBP_MAX_LINE_BYTES   800
#define HBP_MAX_BAND_BYTES   16350
#define HBP_BAND_HDR_RESERVE 24
#define HBP_LINES_PER_BAND   64

typedef struct {
    bool job_started;
    bool page_started;
    int pages;
    int dpi;
    int lines_in_page;
    size_t line_bytes;
    uint8_t *ref_line;
    uint8_t *enc_buf;
    size_t enc_cap;
    uint8_t *band_raw;
    uint8_t *band_buf;
    size_t band_len;
    int band_lines;
    char job_name[64];
    char paper[16];
    int copies;
} hbp_job_t;

esp_err_t hbp_job_begin(hbp_job_t *job, const char *job_name);
esp_err_t hbp_page_begin(hbp_job_t *job, int dpi, const char *paper, int copies);
esp_err_t hbp_page_write_line(hbp_job_t *job, const uint8_t *mono_line, size_t line_bytes);
esp_err_t hbp_page_end(hbp_job_t *job);
esp_err_t hbp_job_end(hbp_job_t *job);
esp_err_t hbp_print_test_page(const char *hostname, const char *ip_str,
                              const char *mfg, const char *model,
                              uint16_t vid, uint16_t pid, const char *cmd);

#ifdef __cplusplus
}
#endif
