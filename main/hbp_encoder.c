#include "hbp_encoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "usb_printer.h"

#define TAG "hbp_enc"
#define HBP_USB_TIMEOUT_MS 10000

static esp_err_t write_all(const void *data, size_t len)
{
    if (!data || len == 0) {
        return ESP_OK;
    }
    return usb_printer_write((const uint8_t *)data, len, HBP_USB_TIMEOUT_MS);
}

static void sanitize_job_name(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] != '\0' && j + 1 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c < 32 || c >= 127 || c == '"' || c == '\\') {
            dst[j++] = ' ';
        } else {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
    if (j == 0) {
        strncpy(dst, "ESP32 AirPrint Job", dst_size - 1);
        dst[dst_size - 1] = '\0';
    }
}

static inline void append_byte(uint8_t *out, size_t cap, size_t *pos, uint8_t v)
{
    if (*pos < cap) {
        out[(*pos)++] = v;
    }
}

static void write_overflow(int value, uint8_t *out, size_t cap, size_t *pos)
{
    while (value >= 255) {
        append_byte(out, cap, pos, 255);
        value -= 255;
    }
    if (value >= 0) {
        append_byte(out, cap, pos, (uint8_t)value);
    }
}

static void write_substitute(int offset, const uint8_t *src, size_t count,
                             uint8_t *out, size_t cap, size_t *pos)
{
    const int offset_max = 15;
    const int count_max = 7;
    int c = (int)count - 1;
    int o_low = (offset < offset_max) ? offset : offset_max;
    int c_low = (c < count_max) ? c : count_max;

    append_byte(out, cap, pos, (uint8_t)((o_low << 3) | c_low));
    write_overflow(offset - offset_max, out, cap, pos);
    write_overflow(c - count_max, out, cap, pos);

    if (*pos + count <= cap) {
        memcpy(out + *pos, src, count);
        *pos += count;
    } else {
        *pos += count;
    }
}

static void write_repeat(int offset, int count, uint8_t value,
                         uint8_t *out, size_t cap, size_t *pos)
{
    const int offset_max = 3;
    const int count_max = 31;
    int c = count - 2;
    int o_low = (offset < offset_max) ? offset : offset_max;
    int c_low = (c < count_max) ? c : count_max;

    append_byte(out, cap, pos, (uint8_t)(0x80 | (o_low << 5) | c_low));
    write_overflow(offset - offset_max, out, cap, pos);
    write_overflow(c - count_max, out, cap, pos);
    append_byte(out, cap, pos, value);
}

static bool is_all_zeros(const uint8_t *buf, size_t len)
{
    size_t i = 0;
    while (i + sizeof(uint32_t) <= len && (((uintptr_t)(buf + i) & (sizeof(uint32_t) - 1)) == 0)) {
        uint32_t w;
        memcpy(&w, buf + i, sizeof(w));
        if (w != 0) {
            return false;
        }
        i += sizeof(uint32_t);
    }
    for (; i < len; i++) {
        if (buf[i] != 0) {
            return false;
        }
    }
    return true;
}

static size_t encode_line_key(const uint8_t *line, size_t len, uint8_t *out, size_t cap)
{
    if (is_all_zeros(line, len)) {
        out[0] = 0xFF;
        return 1;
    }
    size_t pos = 0;
    append_byte(out, cap, &pos, 1);
    write_substitute(0, line, len, out, cap, &pos);
    return pos;
}

static size_t encode_line_delta(const uint8_t *line, const uint8_t *ref, size_t len,
                                uint8_t *out, size_t cap)
{
    if (is_all_zeros(line, len)) {
        out[0] = 0xFF;
        return 1;
    }

    size_t end = len;
    while (end > 0 && line[end - 1] == ref[end - 1]) {
        end--;
    }

    size_t pos = 1;
    int num_edits = 0;
    const int max_edits = 254;
    size_t i = 0;

    while (i < end) {
        size_t offset = 0;
        while (i < end && line[i] == ref[i]) {
            i++;
            offset++;
        }
        if (i >= end) {
            break;
        }

        num_edits++;
        if (num_edits == max_edits) {
            write_substitute((int)offset, line + i, end - i, out, cap, &pos);
            break;
        }

        size_t sub_len = 0;
        size_t j = i;
        while (j + 1 < end) {
            if (line[j] == ref[j] && line[j + 1] == ref[j + 1]) {
                sub_len = j - i;
                break;
            }
            if (j > i && line[j] == line[j + 1] && line[j] == line[j - 1]) {
                sub_len = (j - 1) - i;
                break;
            }
            j++;
        }
        if (j + 1 >= end) {
            sub_len = end - i;
        }

        if (sub_len > 0) {
            write_substitute((int)offset, line + i, sub_len, out, cap, &pos);
            i += sub_len;
        } else {
            uint8_t val = line[i];
            size_t r = 1;
            while (i + r < end && line[i + r] == val) {
                r++;
            }
            if (r >= 2) {
                write_repeat((int)offset, (int)r, val, out, cap, &pos);
                i += r;
            } else {
                write_substitute((int)offset, line + i, 1, out, cap, &pos);
                i += 1;
            }
        }

        if (pos >= cap) {
            return encode_line_key(line, len, out, cap);
        }
    }

    out[0] = (uint8_t)num_edits;
    return pos;
}

static esp_err_t flush_band(hbp_job_t *job)
{
    if (job->band_lines == 0 || job->band_len == 0) {
        return ESP_OK;
    }

    char hdr[24];
    int hdr_len = snprintf(hdr, sizeof(hdr), "%uw", (unsigned)(job->band_len + 2));
    if (hdr_len <= 0 || (size_t)hdr_len + 2 > HBP_BAND_HDR_RESERVE) {
        job->band_len = 0;
        job->band_lines = 0;
        return ESP_FAIL;
    }

    size_t prefix_len = (size_t)hdr_len + 2;
    uint8_t *start = job->band_buf - prefix_len;
    memcpy(start, hdr, (size_t)hdr_len);
    start[hdr_len] = 0x00;
    start[hdr_len + 1] = (uint8_t)job->band_lines;

    esp_err_t err = write_all(start, prefix_len + job->band_len);

    job->band_len = 0;
    job->band_lines = 0;
    return err;
}

static void hbp_free_buffers(hbp_job_t *job)
{
    free(job->ref_line);
    free(job->enc_buf);
    free(job->band_raw);
    job->ref_line = NULL;
    job->enc_buf = NULL;
    job->band_raw = NULL;
    job->band_buf = NULL;
}

esp_err_t hbp_job_begin(hbp_job_t *job, const char *job_name)
{
    if (!job) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(job, 0, sizeof(*job));
    sanitize_job_name(job_name, job->job_name, sizeof(job->job_name));
    strncpy(job->paper, "A4", sizeof(job->paper) - 1);
    job->copies = 1;

    job->ref_line = calloc(1, HBP_MAX_LINE_BYTES);
    job->enc_cap = HBP_MAX_LINE_BYTES + 64;
    job->enc_buf = malloc(job->enc_cap);
    job->band_raw = malloc(HBP_BAND_HDR_RESERVE + HBP_MAX_BAND_BYTES);
    if (!job->ref_line || !job->enc_buf || !job->band_raw) {
        hbp_free_buffers(job);
        return ESP_ERR_NO_MEM;
    }
    job->band_buf = job->band_raw + HBP_BAND_HDR_RESERVE;

    uint8_t zeros[128] = {0};
    esp_err_t err = write_all(zeros, sizeof(zeros));
    if (err != ESP_OK) {
        hbp_free_buffers(job);
        return err;
    }

    char header[160];
    int len = snprintf(header, sizeof(header),
                       "\x1b%%-12345X@PJL\n@PJL JOB NAME=\"%s\"\n",
                       job->job_name);
    err = write_all(header, (size_t)len);
    if (err != ESP_OK) {
        hbp_free_buffers(job);
        return err;
    }

    job->job_started = true;
    return ESP_OK;
}

esp_err_t hbp_page_begin(hbp_job_t *job, int dpi, const char *paper, int copies)
{
    if (!job || !job->job_started) {
        return ESP_ERR_INVALID_STATE;
    }

    if (dpi >= 500) {
        dpi = 600;
    } else {
        dpi = 300;
    }
    if (!paper || paper[0] == '\0') {
        paper = "A4";
    }
    if (copies < 1) {
        copies = 1;
    } else if (copies > 99) {
        copies = 99;
    }

    if (job->pages == 0 || job->dpi != dpi || strcmp(job->paper, paper) != 0 || job->copies != copies) {
        job->dpi = dpi;
        strncpy(job->paper, paper, sizeof(job->paper) - 1);
        job->copies = copies;

        char pjl[420];
        int len = snprintf(pjl, sizeof(pjl),
                           "\x1b%%-12345X@PJL\n"
                           "@PJL SET RAS1200MODE = FALSE\n"
                           "@PJL SET RESOLUTION = %d\n"
                           "@PJL SET ECONOMODE = OFF\n"
                           "@PJL SET SOURCETRAY = AUTO\n"
                           "@PJL SET MEDIATYPE = REGULAR\n"
                           "@PJL SET PAPER = %s\n"
                           "@PJL SET PAGEPROTECT = AUTO\n"
                           "@PJL SET ORIENTATION = PORTRAIT\n"
                           "@PJL ENTER LANGUAGE = PCL\n"
                           "\033E\033&l%dX",
                           dpi, paper, copies);
        esp_err_t err = write_all(pjl, (size_t)len);
        if (err != ESP_OK) {
            return err;
        }
    }

    const char *start_raster = "\033*b1030m";
    esp_err_t err = write_all(start_raster, strlen(start_raster));
    if (err != ESP_OK) {
        return err;
    }

    job->page_started = true;
    job->pages++;
    job->lines_in_page = 0;
    job->line_bytes = 0;
    job->band_len = 0;
    job->band_lines = 0;
    return ESP_OK;
}

esp_err_t hbp_page_write_line(hbp_job_t *job, const uint8_t *mono_line, size_t line_bytes)
{
    if (!job || !job->page_started || !mono_line) {
        return ESP_ERR_INVALID_STATE;
    }
    if (line_bytes == 0 || line_bytes > HBP_MAX_LINE_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t enc_len;
    bool use_key = (job->lines_in_page == 0) ||
                   (job->lines_in_page % HBP_LINES_PER_BAND == 0) ||
                   (job->line_bytes != line_bytes);

    if (use_key) {
        if (job->lines_in_page > 0) {
            esp_err_t err = flush_band(job);
            if (err != ESP_OK) {
                return err;
            }
        }
        enc_len = encode_line_key(mono_line, line_bytes, job->enc_buf, job->enc_cap);
    } else {
        enc_len = encode_line_delta(mono_line, job->ref_line, line_bytes, job->enc_buf, job->enc_cap);
        if (job->band_len + enc_len >= HBP_MAX_BAND_BYTES || job->band_lines >= HBP_LINES_PER_BAND) {
            esp_err_t err = flush_band(job);
            if (err != ESP_OK) {
                return err;
            }
            enc_len = encode_line_key(mono_line, line_bytes, job->enc_buf, job->enc_cap);
        }
    }

    if (enc_len > job->enc_cap) {
        return ESP_ERR_NO_MEM;
    }
    if (job->band_len + enc_len >= HBP_MAX_BAND_BYTES) {
        esp_err_t err = flush_band(job);
        if (err != ESP_OK) {
            return err;
        }
    }

    memcpy(job->band_buf + job->band_len, job->enc_buf, enc_len);
    job->band_len += enc_len;
    job->band_lines++;

    memcpy(job->ref_line, mono_line, line_bytes);
    job->line_bytes = line_bytes;
    job->lines_in_page++;
    return ESP_OK;
}

esp_err_t hbp_page_end(hbp_job_t *job)
{
    if (!job || !job->page_started) {
        return ESP_OK;
    }
    esp_err_t err = flush_band(job);
    if (err == ESP_OK) {
        const char *end_raster = "1030M\f";
        err = write_all(end_raster, strlen(end_raster));
    }
    job->page_started = false;
    return err;
}

esp_err_t hbp_job_end(hbp_job_t *job)
{
    if (!job) {
        return ESP_OK;
    }
    esp_err_t err = ESP_OK;
    if (job->page_started) {
        err = hbp_page_end(job);
    }
    if (job->job_started && job->pages > 0 && err == ESP_OK) {
        char eoj[160];
        int len = snprintf(eoj, sizeof(eoj),
                           "\x1b%%-12345X@PJL\n@PJL EOJ NAME=\"%s\"\n\x1b%%-12345X\n",
                           job->job_name);
        err = write_all(eoj, (size_t)len);
    }
    job->job_started = false;
    hbp_free_buffers(job);
    return err;
}

/* Minimal 5x7 ASCII bitmap font for crisp built-in HBP test page */
static const uint8_t FONT5X7[96][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /*   */ {0x00,0x00,0x5F,0x00,0x00}, /* ! */
    {0x00,0x07,0x00,0x07,0x00}, /* " */ {0x14,0x7F,0x14,0x7F,0x14}, /* # */
    {0x24,0x2A,0x7F,0x2A,0x12}, /* $ */ {0x23,0x13,0x08,0x64,0x62}, /* % */
    {0x36,0x49,0x55,0x22,0x50}, /* & */ {0x00,0x05,0x03,0x00,0x00}, /* ' */
    {0x00,0x1C,0x22,0x41,0x00}, /* ( */ {0x00,0x41,0x22,0x1C,0x00}, /* ) */
    {0x14,0x08,0x3E,0x08,0x14}, /* * */ {0x08,0x08,0x3E,0x08,0x08}, /* + */
    {0x00,0x50,0x30,0x00,0x00}, /* , */ {0x08,0x08,0x08,0x08,0x08}, /* - */
    {0x00,0x60,0x60,0x00,0x00}, /* . */ {0x20,0x10,0x08,0x04,0x02}, /* / */
    {0x3E,0x51,0x49,0x45,0x3E}, /* 0 */ {0x00,0x42,0x7F,0x40,0x00}, /* 1 */
    {0x42,0x61,0x51,0x49,0x46}, /* 2 */ {0x21,0x41,0x45,0x4B,0x31}, /* 3 */
    {0x18,0x14,0x12,0x7F,0x10}, /* 4 */ {0x27,0x45,0x45,0x45,0x39}, /* 5 */
    {0x3C,0x4A,0x49,0x49,0x30}, /* 6 */ {0x01,0x71,0x09,0x05,0x03}, /* 7 */
    {0x36,0x49,0x49,0x49,0x36}, /* 8 */ {0x06,0x49,0x49,0x29,0x1E}, /* 9 */
    {0x00,0x36,0x36,0x00,0x00}, /* : */ {0x00,0x56,0x36,0x00,0x00}, /* ; */
    {0x08,0x14,0x22,0x41,0x00}, /* < */ {0x14,0x14,0x14,0x14,0x14}, /* = */
    {0x00,0x41,0x22,0x14,0x08}, /* > */ {0x02,0x01,0x51,0x09,0x06}, /* ? */
    {0x32,0x49,0x79,0x41,0x3E}, /* @ */ {0x7E,0x11,0x11,0x11,0x7E}, /* A */
    {0x7F,0x49,0x49,0x49,0x36}, /* B */ {0x3E,0x41,0x41,0x41,0x22}, /* C */
    {0x7F,0x41,0x41,0x22,0x1C}, /* D */ {0x7F,0x49,0x49,0x49,0x41}, /* E */
    {0x7F,0x09,0x09,0x09,0x01}, /* F */ {0x3E,0x41,0x49,0x49,0x7A}, /* G */
    {0x7F,0x08,0x08,0x08,0x7F}, /* H */ {0x00,0x41,0x7F,0x41,0x00}, /* I */
    {0x20,0x40,0x41,0x3F,0x01}, /* J */ {0x7F,0x08,0x14,0x22,0x41}, /* K */
    {0x7F,0x40,0x40,0x40,0x40}, /* L */ {0x7F,0x02,0x0C,0x02,0x7F}, /* M */
    {0x7F,0x04,0x08,0x10,0x7F}, /* N */ {0x3E,0x41,0x41,0x41,0x3E}, /* O */
    {0x7F,0x09,0x09,0x09,0x06}, /* P */ {0x3E,0x41,0x51,0x21,0x5E}, /* Q */
    {0x7F,0x09,0x19,0x29,0x46}, /* R */ {0x46,0x49,0x49,0x49,0x31}, /* S */
    {0x01,0x01,0x7F,0x01,0x01}, /* T */ {0x3F,0x40,0x40,0x40,0x3F}, /* U */
    {0x1F,0x20,0x40,0x20,0x1F}, /* V */ {0x3F,0x40,0x38,0x40,0x3F}, /* W */
    {0x63,0x14,0x08,0x14,0x63}, /* X */ {0x07,0x08,0x70,0x08,0x07}, /* Y */
    {0x61,0x51,0x49,0x45,0x43}, /* Z */ {0x00,0x7F,0x41,0x41,0x00}, /* [ */
    {0x02,0x04,0x08,0x10,0x20}, /* \ */ {0x00,0x41,0x41,0x7F,0x00}, /* ] */
    {0x04,0x02,0x01,0x02,0x04}, /* ^ */ {0x40,0x40,0x40,0x40,0x40}, /* _ */
    {0x00,0x01,0x02,0x04,0x00}, /* ` */ {0x20,0x54,0x54,0x54,0x78}, /* a */
    {0x7F,0x48,0x44,0x44,0x38}, /* b */ {0x38,0x44,0x44,0x44,0x20}, /* c */
    {0x38,0x44,0x44,0x48,0x7F}, /* d */ {0x38,0x54,0x54,0x54,0x18}, /* e */
    {0x08,0x7E,0x09,0x01,0x02}, /* f */ {0x0C,0x52,0x52,0x52,0x3E}, /* g */
    {0x7F,0x08,0x04,0x04,0x78}, /* h */ {0x00,0x44,0x7D,0x40,0x00}, /* i */
    {0x20,0x40,0x44,0x3D,0x00}, /* j */ {0x7F,0x10,0x28,0x44,0x00}, /* k */
    {0x00,0x41,0x7F,0x40,0x00}, /* l */ {0x7C,0x04,0x18,0x04,0x78}, /* m */
    {0x7C,0x08,0x04,0x04,0x78}, /* n */ {0x38,0x44,0x44,0x44,0x38}, /* o */
    {0x7C,0x14,0x14,0x14,0x08}, /* p */ {0x08,0x14,0x14,0x18,0x7C}, /* q */
    {0x7C,0x08,0x04,0x04,0x08}, /* r */ {0x48,0x54,0x54,0x54,0x20}, /* s */
    {0x04,0x3F,0x44,0x40,0x20}, /* t */ {0x3C,0x40,0x40,0x20,0x7C}, /* u */
    {0x1C,0x20,0x40,0x20,0x1C}, /* v */ {0x3C,0x40,0x30,0x40,0x3C}, /* w */
    {0x44,0x28,0x10,0x28,0x44}, /* x */ {0x0C,0x50,0x50,0x50,0x3C}, /* y */
    {0x44,0x64,0x54,0x4C,0x44}, /* z */ {0x00,0x08,0x36,0x41,0x00}, /* { */
    {0x00,0x00,0x7F,0x00,0x00}, /* | */ {0x00,0x41,0x36,0x08,0x00}, /* } */
    {0x10,0x08,0x08,0x10,0x08}, /* ~ */ {0x00,0x00,0x00,0x00,0x00},
};

static inline void set_px(uint8_t *line, int x, int width)
{
    if (x >= 0 && x < width) {
        line[x >> 3] |= (uint8_t)(0x80 >> (x & 7));
    }
}

static void render_text_row(uint8_t *line, int width, int x0, const char *text, int font_row, int scale)
{
    int x = x0;
    for (const char *p = text; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c > 127) {
            c = '?';
        }
        const uint8_t *glyph = FONT5X7[c - 32];
        for (int col = 0; col < 5; col++) {
            if ((glyph[col] >> font_row) & 1) {
                for (int dx = 0; dx < scale; dx++) {
                    set_px(line, x + col * scale + dx, width);
                }
            }
        }
        x += 6 * scale;
    }
}

esp_err_t hbp_print_test_page(const char *hostname, const char *ip_str,
                              const char *mfg, const char *model,
                              uint16_t vid, uint16_t pid, const char *cmd)
{
    const int width_bytes = 300;
    const int width_px = width_bytes * 8;
    const int height_px = 3200;

    char lines_txt[7][80];
    snprintf(lines_txt[0], sizeof(lines_txt[0]), "ESP32-S3 AIRPRINT SERVER");
    snprintf(lines_txt[1], sizeof(lines_txt[1]), "DRIVERLESS HBP TEST PAGE");
    snprintf(lines_txt[2], sizeof(lines_txt[2]), "Printer : %s %s", mfg ? mfg : "FX", model ? model : "DocuPrint P225 db");
    snprintf(lines_txt[3], sizeof(lines_txt[3]), "USB ID  : %04X:%04X  CMD: %s", vid, pid, cmd ? cmd : "PJL,HBP");
    snprintf(lines_txt[4], sizeof(lines_txt[4]), "IP Addr : %s", ip_str ? ip_str : "0.0.0.0");
    snprintf(lines_txt[5], sizeof(lines_txt[5]), "IPP URI : ipp://%s:631/ipp/print", ip_str ? ip_str : "0.0.0.0");
    snprintf(lines_txt[6], sizeof(lines_txt[6]), "mDNS    : %s.local  (AirPrint + Mopria)", hostname ? hostname : "printer");

    hbp_job_t *job = calloc(1, sizeof(hbp_job_t));
    uint8_t *row = malloc(width_bytes);
    if (!job || !row) {
        free(job);
        free(row);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = hbp_job_begin(job, "ESP32 Test Page");
    if (err == ESP_OK) {
        err = hbp_page_begin(job, 300, "A4", 1);
    }

    const int line_y[7] = { 210, 310, 520, 610, 700, 790, 880 };
    const int line_scale[7] = { 9, 6, 5, 5, 5, 5, 5 };

    for (int y = 0; y < height_px && err == ESP_OK; y++) {
        memset(row, 0, width_bytes);

        /* Outer border box around header & info */
        if (y >= 140 && y < 1020) {
            if (y < 156 || y >= 1004 || (y >= 440 && y < 450)) {
                for (int x = 140; x < width_px - 140; x++) {
                    set_px(row, x, width_px);
                }
            } else {
                for (int t = 0; t < 12; t++) {
                    set_px(row, 140 + t, width_px);
                    set_px(row, width_px - 141 - t, width_px);
                }
            }
        }

        for (int i = 0; i < 7; i++) {
            int s = line_scale[i];
            if (y >= line_y[i] && y < line_y[i] + 7 * s) {
                int frow = (y - line_y[i]) / s;
                render_text_row(row, width_px, 200, lines_txt[i], frow, s);
            }
        }

        /* Checkerboard alignment pattern */
        if (y >= 1120 && y < 1440) {
            int by = (y - 1120) / 40;
            for (int bx = 0; bx < 16; bx++) {
                if ((bx + by) % 2 == 0) {
                    int x_start = 200 + bx * 120;
                    for (int x = x_start; x < x_start + 120; x++) {
                        set_px(row, x, width_px);
                    }
                }
            }
        }

        /* Status footer bar */
        if (y >= 1520 && y < 1536) {
            for (int x = 140; x < width_px - 140; x++) {
                set_px(row, x, width_px);
            }
        }

        err = hbp_page_write_line(job, row, width_bytes);
    }

    if (err == ESP_OK) {
        err = hbp_page_end(job);
    }
    esp_err_t end_err = hbp_job_end(job);
    free(row);
    free(job);
    return (err != ESP_OK) ? err : end_err;
}
