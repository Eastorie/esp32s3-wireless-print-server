#include "ipp_server.h"

#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "print_spooler.h"
#include "printer_proto.h"
#include "raster_decoder.h"
#include "usb_printer.h"
#include "wifi_manager.h"

#define TAG "ipp_srv"

#define IPP_OP_PRINT_JOB             0x0002
#define IPP_OP_VALIDATE_JOB          0x0004
#define IPP_OP_CREATE_JOB            0x0005
#define IPP_OP_SEND_DOCUMENT         0x0006
#define IPP_OP_CANCEL_JOB            0x0008
#define IPP_OP_GET_JOB_ATTRIBUTES    0x0009
#define IPP_OP_GET_JOBS              0x000A
#define IPP_OP_GET_PRINTER_ATTRS     0x000B

#define IPP_TAG_OPERATION            0x01
#define IPP_TAG_JOB                  0x02
#define IPP_TAG_END                  0x03
#define IPP_TAG_PRINTER              0x04

#define IPP_TAG_INTEGER              0x21
#define IPP_TAG_BOOLEAN              0x22
#define IPP_TAG_ENUM                 0x23
#define IPP_TAG_RESOLUTION           0x32
#define IPP_TAG_RANGE                0x33
#define IPP_TAG_TEXT                 0x41
#define IPP_TAG_NAME                 0x42
#define IPP_TAG_KEYWORD              0x44
#define IPP_TAG_URI                  0x45
#define IPP_TAG_CHARSET              0x47
#define IPP_TAG_LANGUAGE             0x48
#define IPP_TAG_MIME                 0x49

#define IPP_STATUS_OK                0x0000
#define IPP_STATUS_BAD_REQ           0x0400
#define IPP_STATUS_NOT_FOUND         0x0406
#define IPP_STATUS_OP_NOT_SUPPORTED  0x0501
#define IPP_STATUS_BUSY              0x0507

static uint16_t s_port = 631;
static SemaphoreHandle_t s_mutex;
static ipp_stats_t s_stats;
static uint32_t s_next_job_id = 1;
static char s_printer_uuid[48];

#define JOB_HISTORY_SIZE 16
typedef struct {
    uint32_t job_id;
    int state;
} job_hist_entry_t;
static job_hist_entry_t s_job_hist[JOB_HISTORY_SIZE];

static void record_job_state(uint32_t job_id, int state)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    job_hist_entry_t *e = &s_job_hist[job_id % JOB_HISTORY_SIZE];
    e->job_id = job_id;
    e->state = state;
    xSemaphoreGive(s_mutex);
}

static int lookup_job_state(uint32_t job_id)
{
    int state = 9; /* default completed */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    job_hist_entry_t *e = &s_job_hist[job_id % JOB_HISTORY_SIZE];
    if (e->job_id == job_id) {
        state = e->state;
    }
    xSemaphoreGive(s_mutex);
    return state;
}

static void on_spool_job_state(uint32_t job_id, int ipp_state,
                               uint32_t pages, uint64_t bytes,
                               esp_err_t err)
{
    record_job_state(job_id, ipp_state);
    if (ipp_state == 8 || ipp_state == 9) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_stats.total_pages += pages;
        if (ipp_state == 8 && err != ESP_OK) {
            strncpy(s_stats.last_error, esp_err_to_name(err), sizeof(s_stats.last_error) - 1);
            s_stats.last_error[sizeof(s_stats.last_error) - 1] = '\0';
        }
        xSemaphoreGive(s_mutex);
    }
    (void)bytes;
}

static void set_error(const char *msg)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strncpy(s_stats.last_error, msg ? msg : "", sizeof(s_stats.last_error) - 1);
    s_stats.last_error[sizeof(s_stats.last_error) - 1] = '\0';
    xSemaphoreGive(s_mutex);
}

static void init_uuid(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_printer_uuid, sizeof(s_printer_uuid),
             "urn:uuid:35334553-5033-4149-5250-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/* Buffered HTTP body reader supporting Content-Length and Transfer-Encoding: chunked */
typedef struct {
    int fd;
    uint8_t buf[2048];
    size_t pos;
    size_t len;
    bool chunked;
    bool eof;
    int64_t content_remaining;
    size_t chunk_remaining;
} http_reader_t;

static int hr_refill(http_reader_t *r)
{
    if (r->pos < r->len) {
        return (int)(r->len - r->pos);
    }
    r->pos = 0;
    r->len = 0;
    int n = recv(r->fd, r->buf, sizeof(r->buf), 0);
    if (n <= 0) {
        r->eof = true;
        return n;
    }
    r->len = (size_t)n;
    return n;
}

static int hr_read_raw_byte(http_reader_t *r, uint8_t *out)
{
    if (r->pos >= r->len) {
        if (hr_refill(r) <= 0) {
            return -1;
        }
    }
    *out = r->buf[r->pos++];
    return 1;
}

static int hr_read_line(http_reader_t *r, char *line, size_t cap)
{
    size_t pos = 0;
    while (pos + 1 < cap) {
        uint8_t c;
        if (hr_read_raw_byte(r, &c) <= 0) {
            return -1;
        }
        if (c == '\n') {
            if (pos > 0 && line[pos - 1] == '\r') {
                pos--;
            }
            line[pos] = '\0';
            return (int)pos;
        }
        line[pos++] = (char)c;
    }
    line[pos] = '\0';
    return (int)pos;
}

static int hr_read_body(http_reader_t *r, uint8_t *dst, size_t max_len)
{
    if (r->eof || max_len == 0) {
        return 0;
    }

    if (!r->chunked) {
        if (r->content_remaining == 0) {
            return 0;
        }
        size_t want = max_len;
        if (r->content_remaining > 0 && (int64_t)want > r->content_remaining) {
            want = (size_t)r->content_remaining;
        }
        size_t got = 0;
        if (r->pos < r->len) {
            size_t avail = r->len - r->pos;
            size_t take = (avail < want) ? avail : want;
            memcpy(dst, r->buf + r->pos, take);
            r->pos += take;
            got += take;
        } else {
            int n = recv(r->fd, dst, want, 0);
            if (n <= 0) {
                r->eof = true;
                return (n < 0) ? -1 : 0;
            }
            got = (size_t)n;
        }
        if (r->content_remaining > 0) {
            r->content_remaining -= (int64_t)got;
        }
        return (int)got;
    }

    /* Chunked decoding */
    if (r->chunk_remaining == 0) {
        char sz_line[32];
        if (hr_read_line(r, sz_line, sizeof(sz_line)) < 0) {
            r->eof = true;
            return -1;
        }
        char *endp = NULL;
        unsigned long chunk_sz = strtoul(sz_line, &endp, 16);
        if (chunk_sz == 0) {
            /* Consume trailing CRLF */
            hr_read_line(r, sz_line, sizeof(sz_line));
            r->eof = true;
            return 0;
        }
        r->chunk_remaining = (size_t)chunk_sz;
    }

    size_t want = (max_len < r->chunk_remaining) ? max_len : r->chunk_remaining;
    size_t got = 0;
    if (r->pos < r->len) {
        size_t avail = r->len - r->pos;
        size_t take = (avail < want) ? avail : want;
        memcpy(dst, r->buf + r->pos, take);
        r->pos += take;
        got = take;
    } else {
        int n = recv(r->fd, dst, want, 0);
        if (n <= 0) {
            r->eof = true;
            return (n < 0) ? -1 : 0;
        }
        got = (size_t)n;
    }
    r->chunk_remaining -= got;
    if (r->chunk_remaining == 0) {
        char crlf[8];
        hr_read_line(r, crlf, sizeof(crlf));
    }
    return (int)got;
}

static int hr_read_exact_body(http_reader_t *r, uint8_t *dst, size_t n)
{
    size_t got = 0;
    while (got < n) {
        int k = hr_read_body(r, dst + got, n - got);
        if (k <= 0) {
            return -1;
        }
        got += (size_t)k;
    }
    return (int)got;
}

/* IPP response builder */
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
} ipp_buf_t;

static void ib_u8(ipp_buf_t *b, uint8_t v)
{
    if (b->len < b->cap) b->buf[b->len++] = v;
}

static void ib_u16(ipp_buf_t *b, uint16_t v)
{
    ib_u8(b, (uint8_t)(v >> 8));
    ib_u8(b, (uint8_t)(v & 0xFF));
}

static void ib_u32(ipp_buf_t *b, uint32_t v)
{
    ib_u8(b, (uint8_t)(v >> 24));
    ib_u8(b, (uint8_t)((v >> 16) & 0xFF));
    ib_u8(b, (uint8_t)((v >> 8) & 0xFF));
    ib_u8(b, (uint8_t)(v & 0xFF));
}

static void ib_str(ipp_buf_t *b, uint8_t tag, const char *name, const char *val)
{
    size_t nlen = name ? strlen(name) : 0;
    size_t vlen = val ? strlen(val) : 0;
    if (b->len + 5 + nlen + vlen > b->cap) return;
    ib_u8(b, tag);
    ib_u16(b, (uint16_t)nlen);
    if (nlen) { memcpy(b->buf + b->len, name, nlen); b->len += nlen; }
    ib_u16(b, (uint16_t)vlen);
    if (vlen) { memcpy(b->buf + b->len, val, vlen); b->len += vlen; }
}

static void ib_int(ipp_buf_t *b, uint8_t tag, const char *name, uint32_t val)
{
    size_t nlen = name ? strlen(name) : 0;
    if (b->len + 9 + nlen > b->cap) return;
    ib_u8(b, tag);
    ib_u16(b, (uint16_t)nlen);
    if (nlen) { memcpy(b->buf + b->len, name, nlen); b->len += nlen; }
    ib_u16(b, 4);
    ib_u32(b, val);
}

static void ib_bool(ipp_buf_t *b, const char *name, bool val)
{
    size_t nlen = name ? strlen(name) : 0;
    if (b->len + 6 + nlen > b->cap) return;
    ib_u8(b, IPP_TAG_BOOLEAN);
    ib_u16(b, (uint16_t)nlen);
    if (nlen) { memcpy(b->buf + b->len, name, nlen); b->len += nlen; }
    ib_u16(b, 1);
    ib_u8(b, val ? 1 : 0);
}

static void ib_range(ipp_buf_t *b, const char *name, uint32_t lo, uint32_t hi)
{
    size_t nlen = name ? strlen(name) : 0;
    if (b->len + 13 + nlen > b->cap) return;
    ib_u8(b, IPP_TAG_RANGE);
    ib_u16(b, (uint16_t)nlen);
    if (nlen) { memcpy(b->buf + b->len, name, nlen); b->len += nlen; }
    ib_u16(b, 8);
    ib_u32(b, lo);
    ib_u32(b, hi);
}

static void ib_res(ipp_buf_t *b, const char *name, uint32_t xdpi, uint32_t ydpi)
{
    size_t nlen = name ? strlen(name) : 0;
    if (b->len + 14 + nlen > b->cap) return;
    ib_u8(b, IPP_TAG_RESOLUTION);
    ib_u16(b, (uint16_t)nlen);
    if (nlen) { memcpy(b->buf + b->len, name, nlen); b->len += nlen; }
    ib_u16(b, 9);
    ib_u32(b, xdpi);
    ib_u32(b, ydpi);
    ib_u8(b, 3); /* dpi */
}

static void send_http_ipp(int fd, uint8_t *ipp_data, size_t ipp_len)
{
    char hdr[192];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: application/ipp\r\n"
                        "Content-Length: %u\r\n"
                        "Connection: close\r\n\r\n",
                        (unsigned)ipp_len);
    send(fd, hdr, (size_t)hlen, 0);
    send(fd, ipp_data, ipp_len, 0);
}

static void begin_ipp_response(ipp_buf_t *b, uint8_t maj, uint8_t min,
                               uint16_t status, uint32_t req_id)
{
    b->len = 0;
    ib_u8(b, maj);
    ib_u8(b, min);
    ib_u16(b, status);
    ib_u32(b, req_id);
    ib_u8(b, IPP_TAG_OPERATION);
    ib_str(b, IPP_TAG_CHARSET, "attributes-charset", "utf-8");
    ib_str(b, IPP_TAG_LANGUAGE, "attributes-natural-language", "en");
}

static void build_printer_attrs(ipp_buf_t *b)
{
    wifi_status_t wifi;
    usb_printer_info_t printer;
    wifi_manager_get_status(&wifi);
    usb_printer_get_info(&printer);

    char uri[96];
    char model_str[140];
    snprintf(uri, sizeof(uri), "ipp://%s:%u/ipp/print",
             wifi.ip[0] ? wifi.ip : "printer.local", s_port);
    if (printer.connected) {
        snprintf(model_str, sizeof(model_str), "%s %s", printer.manufacturer, printer.model);
    } else {
        snprintf(model_str, sizeof(model_str), "ESP32-S3 USB Print Server");
    }

    ib_u8(b, IPP_TAG_PRINTER);
    ib_str(b, IPP_TAG_URI, "printer-uri-supported", uri);
    ib_str(b, IPP_TAG_KEYWORD, "uri-security-supported", "none");
    ib_str(b, IPP_TAG_KEYWORD, "uri-authentication-supported", "none");
    ib_str(b, IPP_TAG_NAME, "printer-name", "ESP32-PrintServer");
    ib_str(b, IPP_TAG_TEXT, "printer-info", model_str);
    ib_str(b, IPP_TAG_TEXT, "printer-make-and-model", model_str);
    ib_str(b, IPP_TAG_URI, "printer-uuid", s_printer_uuid);
    ib_int(b, IPP_TAG_ENUM, "printer-state", printer.connected ? 3 : 4); /* 3=idle, 4=stopped */
    ib_str(b, IPP_TAG_KEYWORD, "printer-state-reasons", printer.connected ? "none" : "media-needed");
    ib_bool(b, "printer-is-accepting-jobs", printer.connected);
    spool_stats_t sp;
    print_spooler_get_stats(&sp);
    ib_int(b, IPP_TAG_INTEGER, "queued-job-count", sp.queued_jobs + (sp.job_active ? 1u : 0u));
    ib_int(b, IPP_TAG_INTEGER, "printer-up-time", (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ));
    ib_str(b, IPP_TAG_CHARSET, "charset-configured", "utf-8");
    ib_str(b, IPP_TAG_CHARSET, "charset-supported", "utf-8");
    ib_str(b, IPP_TAG_LANGUAGE, "natural-language-configured", "en");
    ib_str(b, IPP_TAG_LANGUAGE, "generated-natural-language-supported", "en");
    ib_str(b, IPP_TAG_KEYWORD, "ipp-versions-supported", "1.1");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "2.0");

    ib_int(b, IPP_TAG_ENUM, "operations-supported", IPP_OP_PRINT_JOB);
    ib_int(b, IPP_TAG_ENUM, NULL, IPP_OP_VALIDATE_JOB);
    ib_int(b, IPP_TAG_ENUM, NULL, IPP_OP_CREATE_JOB);
    ib_int(b, IPP_TAG_ENUM, NULL, IPP_OP_SEND_DOCUMENT);
    ib_int(b, IPP_TAG_ENUM, NULL, IPP_OP_CANCEL_JOB);
    ib_int(b, IPP_TAG_ENUM, NULL, IPP_OP_GET_JOB_ATTRIBUTES);
    ib_int(b, IPP_TAG_ENUM, NULL, IPP_OP_GET_JOBS);
    ib_int(b, IPP_TAG_ENUM, NULL, IPP_OP_GET_PRINTER_ATTRS);

    ib_str(b, IPP_TAG_MIME, "document-format-default", "image/pwg-raster");
    ib_str(b, IPP_TAG_MIME, "document-format-supported", "image/urf");
    ib_str(b, IPP_TAG_MIME, NULL, "image/pwg-raster");
    ib_str(b, IPP_TAG_MIME, NULL, "application/octet-stream");
    ib_str(b, IPP_TAG_MIME, NULL, "text/plain");
    printer_caps_t caps;
    printer_proto_detect(&printer, &caps);
    if (caps.has_pdf) {
        ib_str(b, IPP_TAG_MIME, NULL, "application/pdf");
    }
    if (caps.has_ps) {
        ib_str(b, IPP_TAG_MIME, NULL, "application/postscript");
    }
    if (caps.has_pcl) {
        ib_str(b, IPP_TAG_MIME, NULL, "application/vnd.hp-pcl");
    }

    ib_str(b, IPP_TAG_KEYWORD, "urf-supported", "V1.4");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "W8");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "SRGB24");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "RS300");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "DM1");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "IS1");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "PQ4");

    ib_str(b, IPP_TAG_KEYWORD, "pwg-raster-document-type-supported", "sgray_8");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "srgb_8");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "black_1");
    ib_res(b, "pwg-raster-document-resolution-supported", 300, 300);
    ib_res(b, NULL, 600, 600);
    ib_str(b, IPP_TAG_KEYWORD, "pwg-raster-document-sheet-back", "normal");

    ib_str(b, IPP_TAG_KEYWORD, "media-default", "iso_a4_210x297mm");
    ib_str(b, IPP_TAG_KEYWORD, "media-supported", "iso_a4_210x297mm");
    ib_str(b, IPP_TAG_KEYWORD, NULL, "na_letter_8.5x11in");

    ib_bool(b, "color-supported", false);
    ib_str(b, IPP_TAG_KEYWORD, "print-color-mode-default", "monochrome");
    ib_str(b, IPP_TAG_KEYWORD, "print-color-mode-supported", "monochrome");
    ib_str(b, IPP_TAG_KEYWORD, "sides-default", "one-sided");
    ib_str(b, IPP_TAG_KEYWORD, "sides-supported", "one-sided");
    ib_str(b, IPP_TAG_KEYWORD, "compression-supported", "none");
    ib_str(b, IPP_TAG_KEYWORD, "pdl-override-supported", "attempted");
    ib_int(b, IPP_TAG_ENUM, "print-quality-default", 4);
    ib_int(b, IPP_TAG_ENUM, "print-quality-supported", 4);
    ib_int(b, IPP_TAG_INTEGER, "copies-default", 1);
    ib_range(b, "copies-supported", 1, 99);
    ib_res(b, "printer-resolution-default", 300, 300);
    ib_res(b, "printer-resolution-supported", 300, 300);
    ib_res(b, NULL, 600, 600);
    ib_str(b, IPP_TAG_KEYWORD, "printer-kind", "document");
    ib_int(b, IPP_TAG_INTEGER, "media-left-margin-supported", 420);
    ib_int(b, IPP_TAG_INTEGER, "media-right-margin-supported", 420);
    ib_int(b, IPP_TAG_INTEGER, "media-top-margin-supported", 420);
    ib_int(b, IPP_TAG_INTEGER, "media-bottom-margin-supported", 420);
}

static void add_job_status_attrs(ipp_buf_t *b, uint32_t job_id, int job_state)
{
    wifi_status_t wifi;
    wifi_manager_get_status(&wifi);
    char job_uri[128];
    snprintf(job_uri, sizeof(job_uri), "ipp://%s:%u/jobs/%lu",
             wifi.ip[0] ? wifi.ip : "printer.local", s_port, (unsigned long)job_id);

    ib_u8(b, IPP_TAG_JOB);
    ib_str(b, IPP_TAG_URI, "job-uri", job_uri);
    ib_int(b, IPP_TAG_INTEGER, "job-id", job_id);
    ib_int(b, IPP_TAG_ENUM, "job-state", (uint32_t)job_state);
    const char *reason = (job_state == 9) ? "job-completed-successfully" :
                         (job_state == 3) ? "none" : "job-printing";
    ib_str(b, IPP_TAG_KEYWORD, "job-state-reasons", reason);
}

typedef struct {
    char doc_format[64];
    char job_name[64];
    int copies;
    uint32_t job_id;
} ipp_req_meta_t;

static bool parse_ipp_attributes(http_reader_t *r, ipp_req_meta_t *meta)
{
    memset(meta, 0, sizeof(*meta));
    meta->copies = 1;
    char cur_name[64] = {0};

    while (true) {
        uint8_t tag;
        if (hr_read_exact_body(r, &tag, 1) < 0) {
            return false;
        }
        if (tag == IPP_TAG_END) {
            return true;
        }
        if (tag <= 0x0F) {
            /* Group delimiter */
            cur_name[0] = '\0';
            continue;
        }

        uint8_t len_buf[2];
        if (hr_read_exact_body(r, len_buf, 2) < 0) return false;
        uint16_t nlen = (uint16_t)((len_buf[0] << 8) | len_buf[1]);
        if (nlen > 0) {
            size_t read_n = (nlen < sizeof(cur_name) - 1) ? nlen : (sizeof(cur_name) - 1);
            if (hr_read_exact_body(r, (uint8_t *)cur_name, read_n) < 0) return false;
            cur_name[read_n] = '\0';
            for (uint16_t s = read_n; s < nlen; s++) {
                uint8_t junk;
                if (hr_read_exact_body(r, &junk, 1) < 0) return false;
            }
        }

        if (hr_read_exact_body(r, len_buf, 2) < 0) return false;
        uint16_t vlen = (uint16_t)((len_buf[0] << 8) | len_buf[1]);

        uint8_t val[96];
        size_t keep = (vlen < sizeof(val) - 1) ? vlen : (sizeof(val) - 1);
        if (keep > 0 && hr_read_exact_body(r, val, keep) < 0) return false;
        val[keep] = '\0';
        for (uint16_t s = keep; s < vlen; s++) {
            uint8_t junk;
            if (hr_read_exact_body(r, &junk, 1) < 0) return false;
        }

        if (strcmp(cur_name, "document-format") == 0) {
            strncpy(meta->doc_format, (const char *)val, sizeof(meta->doc_format) - 1);
        } else if (strcmp(cur_name, "job-name") == 0) {
            strncpy(meta->job_name, (const char *)val, sizeof(meta->job_name) - 1);
        } else if (strcmp(cur_name, "copies") == 0 && vlen == 4) {
            int c = (int)(((uint32_t)val[0] << 24) | ((uint32_t)val[1] << 16) |
                          ((uint32_t)val[2] << 8) | val[3]);
            if (c >= 1 && c <= 99) {
                meta->copies = c;
            }
        } else if (strcmp(cur_name, "job-id") == 0 && vlen == 4) {
            meta->job_id = ((uint32_t)val[0] << 24) | ((uint32_t)val[1] << 16) |
                           ((uint32_t)val[2] << 8) | val[3];
        }
    }
}

static void handle_client(int client_fd)
{
    struct timeval tv = {.tv_sec = 30, .tv_usec = 0};
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    http_reader_t *r = calloc(1, sizeof(http_reader_t));
    uint8_t *resp_buf = malloc(4096);
    if (!r || !resp_buf) {
        free(r);
        free(resp_buf);
        close(client_fd);
        return;
    }
    r->fd = client_fd;
    r->content_remaining = -1;

    char line[256];
    if (hr_read_line(r, line, sizeof(line)) <= 0) {
        goto done;
    }

    char method[16] = {0}, path[64] = {0};
    sscanf(line, "%15s %63s", method, path);

    bool expect_100 = false;
    while (hr_read_line(r, line, sizeof(line)) > 0) {
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            r->content_remaining = strtoll(line + 15, NULL, 10);
        } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
            if (strcasestr(line + 18, "chunked") != NULL) {
                r->chunked = true;
            }
        } else if (strncasecmp(line, "Expect:", 7) == 0) {
            if (strcasestr(line + 7, "100-continue") != NULL) {
                expect_100 = true;
            }
        }
    }

    if (strcasecmp(method, "GET") == 0) {
        const char *body = "ESP32-S3 IPP/AirPrint Server Ready\n";
        char hdr[160];
        int hlen = snprintf(hdr, sizeof(hdr),
                            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                            "Content-Length: %u\r\nConnection: close\r\n\r\n",
                            (unsigned)strlen(body));
        send(client_fd, hdr, (size_t)hlen, 0);
        send(client_fd, body, strlen(body), 0);
        goto done;
    }

    if (expect_100) {
        const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
        send(client_fd, cont, strlen(cont), 0);
    }

    uint8_t ipp_hdr[8];
    if (hr_read_exact_body(r, ipp_hdr, 8) < 0) {
        goto done;
    }
    uint8_t ver_maj = ipp_hdr[0];
    uint8_t ver_min = ipp_hdr[1];
    uint16_t op_id = (uint16_t)((ipp_hdr[2] << 8) | ipp_hdr[3]);
    uint32_t req_id = ((uint32_t)ipp_hdr[4] << 24) | ((uint32_t)ipp_hdr[5] << 16) |
                      ((uint32_t)ipp_hdr[6] << 8) | ipp_hdr[7];

    ipp_req_meta_t meta;
    if (!parse_ipp_attributes(r, &meta)) {
        goto done;
    }

    ipp_buf_t out = {.buf = resp_buf, .cap = 4096, .len = 0};

    switch (op_id) {
    case IPP_OP_GET_PRINTER_ATTRS:
        begin_ipp_response(&out, ver_maj, ver_min, IPP_STATUS_OK, req_id);
        build_printer_attrs(&out);
        ib_u8(&out, IPP_TAG_END);
        send_http_ipp(client_fd, out.buf, out.len);
        break;

    case IPP_OP_VALIDATE_JOB:
        begin_ipp_response(&out, ver_maj, ver_min, IPP_STATUS_OK, req_id);
        ib_u8(&out, IPP_TAG_END);
        send_http_ipp(client_fd, out.buf, out.len);
        break;

    case IPP_OP_CREATE_JOB: {
        uint32_t job_id = s_next_job_id++;
        record_job_state(job_id, 3);
        begin_ipp_response(&out, ver_maj, ver_min, IPP_STATUS_OK, req_id);
        add_job_status_attrs(&out, job_id, 3); /* pending */
        ib_u8(&out, IPP_TAG_END);
        send_http_ipp(client_fd, out.buf, out.len);
        break;
    }

    case IPP_OP_GET_JOB_ATTRIBUTES: {
        uint32_t jid = meta.job_id ? meta.job_id : ((s_next_job_id > 1) ? (s_next_job_id - 1) : 1);
        begin_ipp_response(&out, ver_maj, ver_min, IPP_STATUS_OK, req_id);
        add_job_status_attrs(&out, jid, lookup_job_state(jid));
        ib_u8(&out, IPP_TAG_END);
        send_http_ipp(client_fd, out.buf, out.len);
        break;
    }

    case IPP_OP_GET_JOBS:
    case IPP_OP_CANCEL_JOB:
        begin_ipp_response(&out, ver_maj, ver_min, IPP_STATUS_OK, req_id);
        ib_u8(&out, IPP_TAG_END);
        send_http_ipp(client_fd, out.buf, out.len);
        break;

    case IPP_OP_PRINT_JOB:
    case IPP_OP_SEND_DOCUMENT: {
        if (!usb_printer_is_connected()) {
            set_error("No USB printer connected");
            begin_ipp_response(&out, ver_maj, ver_min, IPP_STATUS_BUSY, req_id);
            ib_u8(&out, IPP_TAG_END);
            send_http_ipp(client_fd, out.buf, out.len);
            break;
        }

        uint32_t job_id = s_next_job_id++;
        ESP_LOGI(TAG, "IPP Job #%lu started: fmt='%s' name='%s' copies=%d chunked=%d clen=%lld",
                 (unsigned long)job_id,
                 meta.doc_format[0] ? meta.doc_format : "(auto)",
                 meta.job_name[0] ? meta.job_name : "(unnamed)",
                 meta.copies,
                 r->chunked ? 1 : 0,
                 (long long)r->content_remaining);

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_stats.total_jobs++;
        s_stats.last_error[0] = '\0';
        xSemaphoreGive(s_mutex);
        record_job_state(job_id, 3); /* pending */

        raster_format_t fmt = RASTER_FMT_AUTO;
        if (strcasecmp(meta.doc_format, "image/urf") == 0) {
            fmt = RASTER_FMT_URF;
        } else if (strcasecmp(meta.doc_format, "image/pwg-raster") == 0) {
            fmt = RASTER_FMT_PWG;
        } else if (strcasecmp(meta.doc_format, "application/pdf") == 0 ||
                   strcasecmp(meta.doc_format, "application/postscript") == 0 ||
                   strcasecmp(meta.doc_format, "application/vnd.hp-pcl") == 0 ||
                   strcasecmp(meta.doc_format, "text/plain") == 0) {
            fmt = RASTER_FMT_RAW;
        }

        spool_job_t *sp = print_spooler_begin(job_id, fmt, meta.job_name, meta.copies);
        uint8_t *io_buf = malloc(8192);
        esp_err_t job_err = ESP_OK;
        uint64_t bytes = 0;

        if (!sp || !io_buf) {
            job_err = ESP_ERR_NO_MEM;
        } else {
            while (true) {
                int n = hr_read_body(r, io_buf, 8192);
                if (n < 0) {
                    ESP_LOGW(TAG, "IPP Job #%lu recv ended/err", (unsigned long)job_id);
                    break;
                }
                if (n == 0) {
                    break;
                }
                bytes += (uint64_t)n;
                job_err = print_spooler_write(sp, io_buf, (size_t)n);
                if (job_err != ESP_OK) {
                    ESP_LOGE(TAG, "IPP Job #%lu spool err: %s",
                             (unsigned long)job_id, esp_err_to_name(job_err));
                    break;
                }
            }
            if (job_err == ESP_OK) {
                job_err = print_spooler_commit(sp);
                sp = NULL; /* ownership transferred to spool worker */
            } else {
                print_spooler_abort(sp);
                sp = NULL;
            }
        }

        if (sp) {
            print_spooler_abort(sp);
        }
        free(io_buf);

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_stats.total_bytes += bytes;
        if (job_err != ESP_OK) {
            strncpy(s_stats.last_error, esp_err_to_name(job_err), sizeof(s_stats.last_error) - 1);
            s_stats.last_error[sizeof(s_stats.last_error) - 1] = '\0';
        }
        xSemaphoreGive(s_mutex);

        if (job_err != ESP_OK) {
            record_job_state(job_id, 8);
        }
        ESP_LOGI(TAG, "IPP Job #%lu spooled: %llu bytes, err=%s",
                 (unsigned long)job_id,
                 (unsigned long long)bytes,
                 esp_err_to_name(job_err));

        begin_ipp_response(&out, ver_maj, ver_min,
                           (job_err == ESP_OK) ? IPP_STATUS_OK : IPP_STATUS_BUSY, req_id);
        add_job_status_attrs(&out, job_id, (job_err == ESP_OK) ? 3 : 8);
        ib_u8(&out, IPP_TAG_END);
        send_http_ipp(client_fd, out.buf, out.len);
        break;
    }

    default:
        ESP_LOGW(TAG, "Unsupported IPP op: 0x%04x", op_id);
        begin_ipp_response(&out, ver_maj, ver_min, IPP_STATUS_OP_NOT_SUPPORTED, req_id);
        ib_u8(&out, IPP_TAG_END);
        send_http_ipp(client_fd, out.buf, out.len);
        break;
    }

done:
    free(r);
    free(resp_buf);
    close(client_fd);
}

static void ipp_server_task(void *arg)
{
    (void)arg;
    int listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d", errno);
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(s_port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(listen_fd, 4) != 0) {
        ESP_LOGE(TAG, "bind/listen(%u) failed: errno=%d", s_port, errno);
        close(listen_fd);
        vTaskDelete(NULL);
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_stats.running = true;
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "IPP/AirPrint server listening on port %u (/ipp/print)", s_port);

    while (true) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        handle_client(client_fd);
    }
}

esp_err_t ipp_server_start(uint16_t port)
{
    s_port = port;
    init_uuid();
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        if (!s_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }
    esp_err_t sp_err = print_spooler_init(on_spool_job_state);
    if (sp_err != ESP_OK) {
        return sp_err;
    }
    BaseType_t ok = xTaskCreate(ipp_server_task, "ipp_631", 8192, NULL, 4, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

void ipp_server_get_stats(ipp_stats_t *out_stats)
{
    if (!out_stats) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out_stats = s_stats;
    xSemaphoreGive(s_mutex);

    spool_stats_t sp;
    print_spooler_get_stats(&sp);
    out_stats->job_active = sp.job_active;
    out_stats->queued_jobs = sp.queued_jobs;
    out_stats->queued_bytes = sp.queued_bytes;
}
