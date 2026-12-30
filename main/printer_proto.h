#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb_printer.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RASTER_BACKEND_HBP = 0,
    RASTER_BACKEND_PCL5,
    RASTER_BACKEND_ESCPOS,
} raster_backend_t;

typedef struct {
    bool has_ipp_usb;
    bool has_pjl;
    bool has_hbp;
    bool has_pcl;
    bool has_pclxl;
    bool has_ps;
    bool has_pdf;
    bool has_escpos;
    bool has_tspl;
    bool has_zpl;
    bool has_cpcl;
    raster_backend_t raster_backend;
} printer_caps_t;

typedef struct {
    bool job_started;
    bool page_started;
    bool pjl_wrapped;
    bool comp_mode_sent;
    int dpi;
    size_t line_bytes;
    uint8_t *pack_buf;
    size_t pack_cap;
} pcl_job_t;

#define ESCPOS_WIDTH_BYTES 72
#define ESCPOS_BAND_ROWS   24

typedef struct {
    bool job_started;
    bool page_started;
    int band_rows;
    uint8_t band_buf[ESCPOS_BAND_ROWS * ESCPOS_WIDTH_BYTES];
} escpos_job_t;

void printer_proto_detect(const usb_printer_info_t *info, printer_caps_t *out_caps);
const char *printer_proto_backend_name(raster_backend_t backend);
void printer_proto_format_summary(const printer_caps_t *caps, char *buf, size_t buf_len);

esp_err_t pcl_job_begin(pcl_job_t *job, bool use_pjl, const char *job_name);
esp_err_t pcl_page_begin(pcl_job_t *job, int dpi, int copies);
esp_err_t pcl_page_write_line(pcl_job_t *job, const uint8_t *mono_line, size_t line_bytes);
esp_err_t pcl_page_end(pcl_job_t *job);
esp_err_t pcl_job_end(pcl_job_t *job);

esp_err_t escpos_job_begin(escpos_job_t *job);
esp_err_t escpos_page_begin(escpos_job_t *job);
esp_err_t escpos_page_write_line(escpos_job_t *job, const uint8_t *mono_line,
                                 size_t src_width_px, size_t src_line_bytes);
esp_err_t escpos_page_end(escpos_job_t *job);
esp_err_t escpos_job_end(escpos_job_t *job);

#ifdef __cplusplus
}
#endif
