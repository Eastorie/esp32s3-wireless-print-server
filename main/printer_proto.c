#include "printer_proto.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"

#define TAG "printer_proto"

static bool cmd_contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               toupper((unsigned char)p[i]) == toupper((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

void printer_proto_detect(const usb_printer_info_t *info, printer_caps_t *out_caps)
{
    if (!out_caps) {
        return;
    }
    memset(out_caps, 0, sizeof(*out_caps));
    if (!info || !info->connected) {
        out_caps->raster_backend = RASTER_BACKEND_HBP;
        return;
    }

    const char *cmd = info->command_set;
    const char *mdl = info->model;

    out_caps->has_ipp_usb = (info->protocol == 0x04 && info->ep_in != 0 && info->ep_out != 0);
    out_caps->has_pjl = cmd_contains_ci(cmd, "PJL");
    out_caps->has_hbp = cmd_contains_ci(cmd, "HBP");
    out_caps->has_pcl = cmd_contains_ci(cmd, "PCL");
    out_caps->has_pclxl = cmd_contains_ci(cmd, "PCLXL") ||
                          cmd_contains_ci(cmd, "PCL6") ||
                          cmd_contains_ci(cmd, "PCL 6");
    out_caps->has_ps = cmd_contains_ci(cmd, "POSTSCRIPT") ||
                       cmd_contains_ci(cmd, "PS3") ||
                       cmd_contains_ci(cmd, "PS2") ||
                       cmd_contains_ci(cmd, ",PS") ||
                       cmd_contains_ci(cmd, "PS,") ||
                       (cmd[0] == 'P' && cmd[1] == 'S' && (cmd[2] == '\0' || cmd[2] == ';'));
    out_caps->has_pdf = cmd_contains_ci(cmd, "PDF");
    out_caps->has_escpos = cmd_contains_ci(cmd, "ESCPOS") ||
                           cmd_contains_ci(cmd, "ESC/POS") ||
                           cmd_contains_ci(cmd, "THERMAL") ||
                           cmd_contains_ci(mdl, "TM-T") ||
                           cmd_contains_ci(mdl, "POS-") ||
                           cmd_contains_ci(mdl, "RP80") ||
                           cmd_contains_ci(mdl, "XP-");
    out_caps->has_tspl = cmd_contains_ci(cmd, "TSPL");
    out_caps->has_zpl = cmd_contains_ci(cmd, "ZPL");
    out_caps->has_cpcl = cmd_contains_ci(cmd, "CPCL");

    if (out_caps->has_hbp) {
        out_caps->raster_backend = RASTER_BACKEND_HBP;
    } else if (out_caps->has_pcl) {
        out_caps->raster_backend = RASTER_BACKEND_PCL5;
    } else if (out_caps->has_escpos) {
        out_caps->raster_backend = RASTER_BACKEND_ESCPOS;
    } else {
        out_caps->raster_backend = RASTER_BACKEND_HBP;
    }
}

const char *printer_proto_backend_name(raster_backend_t backend)
{
    switch (backend) {
    case RASTER_BACKEND_PCL5:   return "PCL5";
    case RASTER_BACKEND_ESCPOS: return "ESC/POS";
    case RASTER_BACKEND_HBP:
    default:                    return "HBP";
    }
}

void printer_proto_format_summary(const printer_caps_t *caps, char *buf, size_t buf_len)
{
    if (!caps || !buf || buf_len == 0) {
        return;
    }
    size_t pos = 0;
    buf[0] = '\0';

    const char *items[12];
    size_t count = 0;
    items[count++] = printer_proto_backend_name(caps->raster_backend);
    if (caps->has_ipp_usb) items[count++] = "IPP-USB";
    if (caps->has_pclxl)   items[count++] = "PCLXL";
    else if (caps->has_pcl && caps->raster_backend != RASTER_BACKEND_PCL5) items[count++] = "PCL5";
    if (caps->has_pdf)     items[count++] = "PDF";
    if (caps->has_ps)      items[count++] = "PS";
    if (caps->has_tspl)    items[count++] = "TSPL";
    if (caps->has_zpl)     items[count++] = "ZPL";
    if (caps->has_cpcl)    items[count++] = "CPCL";
    items[count++] = "RAW9100";
    items[count++] = "WSD";

    for (size_t i = 0; i < count && pos + 1 < buf_len; i++) {
        int n = snprintf(buf + pos, buf_len - pos, "%s%s", (i > 0) ? "," : "", items[i]);
        if (n < 0 || (size_t)n >= buf_len - pos) {
            break;
        }
        pos += (size_t)n;
    }
}

/* ---------- PCL 5 / PCL 3 Raster (TIFF PackBits) ---------- */

static size_t packbits_encode(const uint8_t *src, size_t len, uint8_t *dst)
{
    size_t i = 0;
    size_t o = 0;
    while (i < len) {
        size_t run = 1;
        while (i + run < len && run < 128 && src[i + run] == src[i]) {
            run++;
        }
        if (run >= 3) {
            dst[o++] = (uint8_t)(257 - run);
            dst[o++] = src[i];
            i += run;
            continue;
        }
        size_t lit_start = i;
        size_t lit_len = 0;
        while (i < len && lit_len < 128) {
            if (i + 2 < len && src[i] == src[i + 1] && src[i] == src[i + 2]) {
                break;
            }
            i++;
            lit_len++;
        }
        dst[o++] = (uint8_t)(lit_len - 1);
        memcpy(dst + o, src + lit_start, lit_len);
        o += lit_len;
    }
    return o;
}

esp_err_t pcl_job_begin(pcl_job_t *job, bool use_pjl, const char *job_name)
{
    if (!job) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(job, 0, sizeof(*job));
    job->pack_cap = 2048;
    job->pack_buf = malloc(job->pack_cap);
    if (!job->pack_buf) {
        return ESP_ERR_NO_MEM;
    }

    char hdr[256];
    int len;
    if (use_pjl) {
        len = snprintf(hdr, sizeof(hdr),
                       "\033%%-12345X@PJL JOB NAME=\"%s\"\r\n"
                       "@PJL ENTER LANGUAGE = PCL\r\n"
                       "\033E\033&l0O\033&l0E\033&u600D",
                       (job_name && job_name[0]) ? job_name : "AirPrint");
        job->pjl_wrapped = true;
    } else {
        len = snprintf(hdr, sizeof(hdr), "\033E\033&l0O\033&l0E");
    }
    esp_err_t err = usb_printer_write((const uint8_t *)hdr, (size_t)len, 5000);
    if (err != ESP_OK) {
        free(job->pack_buf);
        job->pack_buf = NULL;
        return err;
    }
    job->job_started = true;
    ESP_LOGI(TAG, "PCL5 job started (pjl=%d)", use_pjl ? 1 : 0);
    return ESP_OK;
}

esp_err_t pcl_page_begin(pcl_job_t *job, int dpi, int copies)
{
    if (!job || !job->job_started) {
        return ESP_ERR_INVALID_STATE;
    }
    job->dpi = (dpi >= 500) ? 600 : 300;
    job->comp_mode_sent = false;
    if (copies < 1) copies = 1;
    if (copies > 99) copies = 99;

    char cmd[128];
    int len = snprintf(cmd, sizeof(cmd),
                       "\033*t%dR\033&l26A\033&l%dX\033*p0x0Y\033*r1A",
                       job->dpi, copies);
    esp_err_t err = usb_printer_write((const uint8_t *)cmd, (size_t)len, 5000);
    if (err == ESP_OK) {
        job->page_started = true;
    }
    return err;
}

esp_err_t pcl_page_write_line(pcl_job_t *job, const uint8_t *mono_line, size_t line_bytes)
{
    if (!job || !job->page_started || !mono_line) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Trim trailing zero bytes for faster PCL transmission */
    size_t trimmed = line_bytes;
    while (trimmed > 0 && mono_line[trimmed - 1] == 0) {
        trimmed--;
    }

    if (trimmed == 0) {
        /* Empty row: advance raster Y by 1 row */
        static const uint8_t empty_row[] = "\033*b0W";
        return usb_printer_write(empty_row, sizeof(empty_row) - 1, 5000);
    }

    size_t need = trimmed + (trimmed / 64) + 32;
    if (need > job->pack_cap) {
        uint8_t *nb = realloc(job->pack_buf, need);
        if (!nb) {
            return ESP_ERR_NO_MEM;
        }
        job->pack_buf = nb;
        job->pack_cap = need;
    }

    size_t hdr_len = 0;
    char hdr[32];
    if (!job->comp_mode_sent) {
        hdr_len += (size_t)snprintf(hdr, sizeof(hdr), "\033*b2M");
        job->comp_mode_sent = true;
    }
    size_t enc_len = packbits_encode(mono_line, trimmed, job->pack_buf);
    hdr_len += (size_t)snprintf(hdr + hdr_len, sizeof(hdr) - hdr_len, "\033*b%uW", (unsigned)enc_len);

    esp_err_t err = usb_printer_write((const uint8_t *)hdr, hdr_len, 5000);
    if (err != ESP_OK) {
        return err;
    }
    return usb_printer_write(job->pack_buf, enc_len, 5000);
}

esp_err_t pcl_page_end(pcl_job_t *job)
{
    if (!job || !job->page_started) {
        return ESP_OK;
    }
    static const uint8_t end_page[] = "\033*rC\f";
    job->page_started = false;
    return usb_printer_write(end_page, sizeof(end_page) - 1, 5000);
}

esp_err_t pcl_job_end(pcl_job_t *job)
{
    if (!job) {
        return ESP_OK;
    }
    esp_err_t err = ESP_OK;
    if (job->page_started) {
        err = pcl_page_end(job);
    }
    if (job->job_started) {
        static const uint8_t end_pcl[] = "\033E";
        static const uint8_t end_pjl[] = "\033E\033%-12345X@PJL EOJ\r\n\033%-12345X";
        esp_err_t e2 = job->pjl_wrapped
            ? usb_printer_write(end_pjl, sizeof(end_pjl) - 1, 5000)
            : usb_printer_write(end_pcl, sizeof(end_pcl) - 1, 5000);
        if (err == ESP_OK) {
            err = e2;
        }
        job->job_started = false;
    }
    free(job->pack_buf);
    job->pack_buf = NULL;
    job->pack_cap = 0;
    return err;
}

/* ---------- ESC/POS Thermal Raster (GS v 0, 80mm / 576 dots) ---------- */

static esp_err_t escpos_flush_band(escpos_job_t *job)
{
    if (!job || job->band_rows <= 0) {
        return ESP_OK;
    }
    uint8_t hdr[8] = {
        0x1D, 0x76, 0x30, 0x00,
        (uint8_t)(ESCPOS_WIDTH_BYTES & 0xFF),
        (uint8_t)((ESCPOS_WIDTH_BYTES >> 8) & 0xFF),
        (uint8_t)(job->band_rows & 0xFF),
        (uint8_t)((job->band_rows >> 8) & 0xFF),
    };
    esp_err_t err = usb_printer_write(hdr, sizeof(hdr), 5000);
    if (err == ESP_OK) {
        err = usb_printer_write(job->band_buf, (size_t)job->band_rows * ESCPOS_WIDTH_BYTES, 5000);
    }
    job->band_rows = 0;
    return err;
}

esp_err_t escpos_job_begin(escpos_job_t *job)
{
    if (!job) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(job, 0, sizeof(*job));
    static const uint8_t init_seq[] = {0x1B, 0x40}; /* ESC @ */
    esp_err_t err = usb_printer_write(init_seq, sizeof(init_seq), 3000);
    if (err == ESP_OK) {
        job->job_started = true;
        ESP_LOGI(TAG, "ESC/POS thermal job started (576px / 80mm)");
    }
    return err;
}

esp_err_t escpos_page_begin(escpos_job_t *job)
{
    if (!job || !job->job_started) {
        return ESP_ERR_INVALID_STATE;
    }
    job->band_rows = 0;
    job->page_started = true;
    return ESP_OK;
}

esp_err_t escpos_page_write_line(escpos_job_t *job, const uint8_t *mono_line,
                                 size_t src_width_px, size_t src_line_bytes)
{
    if (!job || !job->page_started || !mono_line) {
        return ESP_ERR_INVALID_STATE;
    }
    const size_t dst_w = ESCPOS_WIDTH_BYTES * 8;
    uint8_t *row = job->band_buf + (size_t)job->band_rows * ESCPOS_WIDTH_BYTES;
    memset(row, 0, ESCPOS_WIDTH_BYTES);

    if (src_width_px == 0) {
        src_width_px = src_line_bytes * 8;
    }
    for (size_t dx = 0; dx < dst_w; dx++) {
        size_t sx = (dx * src_width_px) / dst_w;
        size_t sb = sx >> 3;
        if (sb < src_line_bytes && (mono_line[sb] & (0x80u >> (sx & 7)))) {
            row[dx >> 3] |= (uint8_t)(0x80u >> (dx & 7));
        }
    }
    job->band_rows++;
    if (job->band_rows >= ESCPOS_BAND_ROWS) {
        return escpos_flush_band(job);
    }
    return ESP_OK;
}

esp_err_t escpos_page_end(escpos_job_t *job)
{
    if (!job || !job->page_started) {
        return ESP_OK;
    }
    esp_err_t err = escpos_flush_band(job);
    if (err == ESP_OK) {
        static const uint8_t feed_cut[] = {'\n', '\n', '\n', '\n', 0x1D, 0x56, 0x42, 0x00};
        err = usb_printer_write(feed_cut, sizeof(feed_cut), 3000);
    }
    job->page_started = false;
    return err;
}

esp_err_t escpos_job_end(escpos_job_t *job)
{
    if (!job) {
        return ESP_OK;
    }
    esp_err_t err = ESP_OK;
    if (job->page_started) {
        err = escpos_page_end(job);
    }
    job->job_started = false;
    return err;
}
