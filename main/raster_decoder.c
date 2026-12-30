#include "raster_decoder.h"

#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "hbp_encoder.h"
#include "printer_proto.h"
#include "usb_printer.h"

#define TAG "raster_dec"
#define MAX_RASTER_WIDTH 5120
#define MAX_BPP          4

typedef enum {
    ST_DETECT = 0,
    ST_URF_FILE_HDR,
    ST_URF_PAGE_HDR,
    ST_PWG_PAGE_HDR,
    ST_LINE_REPEAT,
    ST_LINE_CODE,
    ST_LINE_REPEAT_PIXEL,
    ST_LINE_LITERAL_PIXELS,
    ST_RAW_PASSTHROUGH,
    ST_DONE,
    ST_ERROR,
} dec_state_t;

struct raster_ctx {
    dec_state_t state;
    raster_format_t fmt;
    char job_name[64];
    int copies;

    hbp_job_t hbp;
    pcl_job_t pcl;
    escpos_job_t escpos;
    raster_backend_t backend;
    bool backend_ready;
    uint32_t pages_printed;

    /* Header scratch */
    uint8_t hdr_buf[1800];
    size_t hdr_need;
    size_t hdr_got;

    /* Current page parameters */
    int color_space;
    bool is_urf;
    bool is_additive;
    bool is_black1;
    int bits_per_pixel;
    int bytes_per_pixel;
    uint32_t width;
    uint32_t height;
    uint32_t dpi;
    uint32_t rows_done;
    uint32_t out_width_px;
    size_t out_line_bytes;

    /* Scanline decompression state */
    uint8_t line_repeat;
    uint32_t cur_px;
    uint8_t px_buf[MAX_BPP];
    size_t px_got;
    uint32_t repeat_rem;
    uint32_t lit_rem;

    /* Decoded grayscale row (0=black, 255=white) & packed 1-bit output row */
    uint8_t *gray_line;
    uint8_t *mono_line;
    bool row_all_white;
    bool row_has_gray;

    esp_err_t last_err;
};

static const uint8_t BAYER4[4][4] = {
    {  0, 136,  34, 170 },
    { 204,  68, 238, 102 },
    {  51, 187,  17, 153 },
    { 255, 119, 221,  85 },
};

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           ((uint32_t)p[3]);
}

static uint8_t pixel_to_gray(const raster_ctx_t *ctx, const uint8_t *px)
{
    if (ctx->bytes_per_pixel == 1) {
        return ctx->is_additive ? px[0] : (uint8_t)(255 - px[0]);
    }
    if (ctx->bytes_per_pixel == 3) {
        uint32_t lum = (77u * px[0] + 150u * px[1] + 29u * px[2]) >> 8;
        return (uint8_t)(lum > 255 ? 255 : lum);
    }
    if (ctx->bytes_per_pixel == 4) {
        /* CMYK -> grayscale approximation */
        uint32_t r = (255u - px[0]) * (255u - px[3]) / 255u;
        uint32_t g = (255u - px[1]) * (255u - px[3]) / 255u;
        uint32_t b = (255u - px[2]) * (255u - px[3]) / 255u;
        uint32_t lum = (77u * r + 150u * g + 29u * b) >> 8;
        return (uint8_t)(lum > 255 ? 255 : lum);
    }
    return 255;
}

static esp_err_t backend_write_line(raster_ctx_t *ctx, const uint8_t *mono_line, size_t out_bytes)
{
    switch (ctx->backend) {
    case RASTER_BACKEND_PCL5:
        return pcl_page_write_line(&ctx->pcl, mono_line, out_bytes);
    case RASTER_BACKEND_ESCPOS:
        return escpos_page_write_line(&ctx->escpos, mono_line, ctx->out_width_px, out_bytes);
    case RASTER_BACKEND_HBP:
    default:
        return hbp_page_write_line(&ctx->hbp, mono_line, out_bytes);
    }
}

static esp_err_t backend_page_end(raster_ctx_t *ctx)
{
    switch (ctx->backend) {
    case RASTER_BACKEND_PCL5:
        return pcl_page_end(&ctx->pcl);
    case RASTER_BACKEND_ESCPOS:
        return escpos_page_end(&ctx->escpos);
    case RASTER_BACKEND_HBP:
    default:
        return hbp_page_end(&ctx->hbp);
    }
}

static esp_err_t backend_job_end(raster_ctx_t *ctx)
{
    switch (ctx->backend) {
    case RASTER_BACKEND_PCL5:
        return pcl_job_end(&ctx->pcl);
    case RASTER_BACKEND_ESCPOS:
        return escpos_job_end(&ctx->escpos);
    case RASTER_BACKEND_HBP:
    default:
        return hbp_job_end(&ctx->hbp);
    }
}

static bool backend_page_started(const raster_ctx_t *ctx)
{
    switch (ctx->backend) {
    case RASTER_BACKEND_PCL5:
        return ctx->pcl.page_started;
    case RASTER_BACKEND_ESCPOS:
        return ctx->escpos.page_started;
    case RASTER_BACKEND_HBP:
    default:
        return ctx->hbp.page_started;
    }
}

static esp_err_t flush_current_line(raster_ctx_t *ctx)
{
    uint32_t reps = (uint32_t)ctx->line_repeat + 1;
    uint32_t target_w = ctx->out_width_px;
    size_t out_bytes = ctx->out_line_bytes;
    uint32_t copy_w = (ctx->width < target_w) ? ctx->width : target_w;
    uint32_t x_off = (ctx->width < target_w) ? ((target_w - ctx->width) / 2) : 0;

    if (ctx->row_all_white) {
        memset(ctx->mono_line, 0, out_bytes);
        for (uint32_t r = 0; r < reps && ctx->rows_done < ctx->height; r++) {
            esp_err_t err = backend_write_line(ctx, ctx->mono_line, out_bytes);
            if (err != ESP_OK) {
                return err;
            }
            ctx->rows_done++;
        }
        return ESP_OK;
    }

    esp_err_t err = ESP_OK;
    for (uint32_t r = 0; r < reps && ctx->rows_done < ctx->height; r++) {
        if (r == 0 || ctx->row_has_gray) {
            memset(ctx->mono_line, 0, out_bytes);
            uint32_t y = ctx->rows_done;
            const uint8_t *bayer = BAYER4[y & 3];

            for (uint32_t x = 0; x < copy_w; x++) {
                uint8_t gray = ctx->gray_line[x];
                bool black;
                if (gray < 28) {
                    black = true;
                } else if (gray > 235) {
                    black = false;
                } else {
                    black = (gray < bayer[x & 3]);
                }
                if (black) {
                    uint32_t ox = x + x_off;
                    ctx->mono_line[ox >> 3] |= (uint8_t)(0x80 >> (ox & 7));
                }
            }
        }

        err = backend_write_line(ctx, ctx->mono_line, out_bytes);
        if (err != ESP_OK) {
            return err;
        }
        ctx->rows_done++;
    }

    return ESP_OK;
}

static esp_err_t start_page_from_hdr(raster_ctx_t *ctx)
{
    if (!ctx->backend_ready) {
        usb_printer_info_t info;
        printer_caps_t caps;
        usb_printer_get_info(&info);
        printer_proto_detect(&info, &caps);
        ctx->backend = caps.raster_backend;

        esp_err_t err;
        switch (ctx->backend) {
        case RASTER_BACKEND_PCL5:
            err = pcl_job_begin(&ctx->pcl, caps.has_pjl, ctx->job_name);
            break;
        case RASTER_BACKEND_ESCPOS:
            err = escpos_job_begin(&ctx->escpos);
            break;
        case RASTER_BACKEND_HBP:
        default:
            err = hbp_job_begin(&ctx->hbp, ctx->job_name);
            break;
        }
        if (err != ESP_OK) {
            return err;
        }
        ctx->backend_ready = true;
    }

    if (ctx->width == 0 || ctx->height == 0) {
        ESP_LOGE(TAG, "Invalid raster page dims: %lux%lu",
                 (unsigned long)ctx->width, (unsigned long)ctx->height);
        return ESP_ERR_INVALID_ARG;
    }

    if (ctx->width > MAX_RASTER_WIDTH) {
        ctx->width = MAX_RASTER_WIDTH;
    }

    int target_dpi = (ctx->dpi >= 500) ? 600 : 300;
    ctx->out_width_px = (target_dpi == 600) ? 4800 : 2400;
    ctx->out_line_bytes = ctx->out_width_px / 8;

    ESP_LOGI(TAG, "Page #%lu: %lux%lu @%lu dpi (bpp=%d cs=%d %s) -> %s %d dpi (%u bytes/line)",
             (unsigned long)(ctx->pages_printed + 1),
             (unsigned long)ctx->width,
             (unsigned long)ctx->height,
             (unsigned long)ctx->dpi,
             ctx->bits_per_pixel,
             ctx->color_space,
             ctx->is_urf ? "URF" : "PWG",
             printer_proto_backend_name(ctx->backend),
             target_dpi,
             (unsigned)ctx->out_line_bytes);

    ctx->rows_done = 0;
    ctx->cur_px = 0;
    ctx->px_got = 0;
    ctx->line_repeat = 0;

    switch (ctx->backend) {
    case RASTER_BACKEND_PCL5:
        return pcl_page_begin(&ctx->pcl, target_dpi, ctx->copies);
    case RASTER_BACKEND_ESCPOS:
        return escpos_page_begin(&ctx->escpos);
    case RASTER_BACKEND_HBP:
    default:
        return hbp_page_begin(&ctx->hbp, target_dpi, "A4", ctx->copies);
    }
}

static void parse_urf_page_hdr(raster_ctx_t *ctx)
{
    const uint8_t *h = ctx->hdr_buf;
    ctx->is_urf = true;
    ctx->bits_per_pixel = h[0];
    ctx->color_space = h[1];
    ctx->width = read_be32(h + 12);
    ctx->height = read_be32(h + 16);
    ctx->dpi = read_be32(h + 20);
    if (ctx->dpi == 0) {
        ctx->dpi = 300;
    }

    if (ctx->color_space == 0 || ctx->color_space == 4) {
        ctx->bytes_per_pixel = 1;
        ctx->is_additive = true;
    } else if (ctx->color_space == 6) {
        ctx->bytes_per_pixel = 4;
        ctx->is_additive = false;
    } else {
        ctx->bytes_per_pixel = (ctx->bits_per_pixel >= 24) ? 3 : 1;
        ctx->is_additive = true;
    }
    ctx->is_black1 = false;
}

static void parse_pwg_page_hdr(raster_ctx_t *ctx)
{
    const uint8_t *h = ctx->hdr_buf;
    ctx->is_urf = false;
    ctx->dpi = read_be32(h + 276);
    if (ctx->dpi == 0) {
        ctx->dpi = 300;
    }
    ctx->width = read_be32(h + 372);
    ctx->height = read_be32(h + 376);
    ctx->bits_per_pixel = (int)read_be32(h + 388);
    ctx->color_space = (int)read_be32(h + 400);

    if (ctx->bits_per_pixel == 1) {
        ctx->is_black1 = true;
        ctx->bytes_per_pixel = 1;
        ctx->is_additive = false;
    } else if (ctx->color_space == 3) {
        /* DeviceK / Black 8-bit: 0=white, 255=black */
        ctx->is_black1 = false;
        ctx->bytes_per_pixel = 1;
        ctx->is_additive = false;
    } else if (ctx->color_space == 6) {
        ctx->is_black1 = false;
        ctx->bytes_per_pixel = 4;
        ctx->is_additive = false;
    } else if (ctx->color_space == 1 || ctx->color_space == 19 || ctx->bits_per_pixel >= 24) {
        ctx->is_black1 = false;
        ctx->bytes_per_pixel = 3;
        ctx->is_additive = true;
    } else {
        ctx->is_black1 = false;
        ctx->bytes_per_pixel = 1;
        ctx->is_additive = true;
    }
}

raster_ctx_t *raster_decoder_create(raster_format_t fmt, const char *job_name, int copies)
{
    raster_ctx_t *ctx = calloc(1, sizeof(raster_ctx_t));
    if (!ctx) {
        return NULL;
    }
    ctx->gray_line = malloc(MAX_RASTER_WIDTH);
    ctx->mono_line = malloc(HBP_MAX_LINE_BYTES);
    if (!ctx->gray_line || !ctx->mono_line) {
        free(ctx->gray_line);
        free(ctx->mono_line);
        free(ctx);
        return NULL;
    }

    ctx->fmt = fmt;
    ctx->copies = (copies >= 1 && copies <= 99) ? copies : 1;
    strncpy(ctx->job_name, job_name ? job_name : "AirPrint Job", sizeof(ctx->job_name) - 1);
    ctx->state = (fmt == RASTER_FMT_RAW) ? ST_RAW_PASSTHROUGH : ST_DETECT;
    ctx->hdr_need = 4;
    ctx->last_err = ESP_OK;
    return ctx;
}

static esp_err_t finish_line_and_advance(raster_ctx_t *ctx)
{
    esp_err_t err = flush_current_line(ctx);
    if (err != ESP_OK) {
        return err;
    }
    ctx->cur_px = 0;
    ctx->px_got = 0;

    if (ctx->rows_done >= ctx->height) {
        err = backend_page_end(ctx);
        if (err != ESP_OK) {
            return err;
        }
        ctx->pages_printed++;
        ctx->hdr_got = 0;
        if (ctx->is_urf) {
            ctx->hdr_need = 32;
            ctx->state = ST_URF_PAGE_HDR;
        } else {
            ctx->hdr_need = 1796;
            ctx->state = ST_PWG_PAGE_HDR;
        }
    } else {
        ctx->state = ST_LINE_REPEAT;
    }
    return ESP_OK;
}

static void emit_gray_byte(raster_ctx_t *ctx, uint8_t gray)
{
    if (ctx->cur_px < ctx->width && ctx->cur_px < MAX_RASTER_WIDTH) {
        ctx->gray_line[ctx->cur_px] = gray;
        if (gray <= 235) {
            ctx->row_all_white = false;
            if (gray >= 28) {
                ctx->row_has_gray = true;
            }
        }
    }
    ctx->cur_px++;
}

static void emit_black1_byte(raster_ctx_t *ctx, uint8_t b)
{
    for (int bit = 7; bit >= 0; bit--) {
        if (ctx->cur_px >= ctx->width) {
            break;
        }
        bool is_black = ((b >> bit) & 1) != 0;
        emit_gray_byte(ctx, is_black ? 0 : 255);
    }
}

esp_err_t raster_decoder_feed(raster_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (!ctx || !data || len == 0) {
        return ESP_OK;
    }
    if (ctx->state == ST_ERROR) {
        return ctx->last_err;
    }
    if (ctx->state == ST_RAW_PASSTHROUGH) {
        esp_err_t err = usb_printer_write(data, len, 10000);
        if (err != ESP_OK) {
            ctx->last_err = err;
            ctx->state = ST_ERROR;
        }
        return err;
    }

    size_t i = 0;
    while (i < len) {
        switch (ctx->state) {
        case ST_DETECT: {
            size_t take = ctx->hdr_need - ctx->hdr_got;
            if (take > len - i) take = len - i;
            memcpy(ctx->hdr_buf + ctx->hdr_got, data + i, take);
            ctx->hdr_got += take;
            i += take;
            if (ctx->hdr_got == ctx->hdr_need) {
                if (memcmp(ctx->hdr_buf, "RaS2", 4) == 0) {
                    ESP_LOGI(TAG, "Detected PWG Raster (RaS2)");
                    ctx->hdr_need = 1796;
                    ctx->hdr_got = 0;
                    ctx->state = ST_PWG_PAGE_HDR;
                } else if (memcmp(ctx->hdr_buf, "UNIR", 4) == 0) {
                    ESP_LOGI(TAG, "Detected Apple Raster (UNIRAST)");
                    ctx->hdr_need = 12;
                    ctx->state = ST_URF_FILE_HDR;
                } else {
                    ESP_LOGW(TAG, "Unknown raster magic %02X %02X %02X %02X, falling back to raw passthrough",
                             ctx->hdr_buf[0], ctx->hdr_buf[1], ctx->hdr_buf[2], ctx->hdr_buf[3]);
                    esp_err_t err = usb_printer_write(ctx->hdr_buf, ctx->hdr_got, 10000);
                    if (err != ESP_OK) {
                        ctx->last_err = err;
                        ctx->state = ST_ERROR;
                        return err;
                    }
                    ctx->state = ST_RAW_PASSTHROUGH;
                }
            }
            break;
        }

        case ST_URF_FILE_HDR: {
            size_t take = ctx->hdr_need - ctx->hdr_got;
            if (take > len - i) take = len - i;
            memcpy(ctx->hdr_buf + ctx->hdr_got, data + i, take);
            ctx->hdr_got += take;
            i += take;
            if (ctx->hdr_got == ctx->hdr_need) {
                ctx->hdr_need = 32;
                ctx->hdr_got = 0;
                ctx->state = ST_URF_PAGE_HDR;
            }
            break;
        }

        case ST_URF_PAGE_HDR:
        case ST_PWG_PAGE_HDR: {
            size_t take = ctx->hdr_need - ctx->hdr_got;
            if (take > len - i) take = len - i;
            memcpy(ctx->hdr_buf + ctx->hdr_got, data + i, take);
            ctx->hdr_got += take;
            i += take;
            if (ctx->hdr_got == ctx->hdr_need) {
                if (ctx->state == ST_URF_PAGE_HDR) {
                    parse_urf_page_hdr(ctx);
                } else {
                    parse_pwg_page_hdr(ctx);
                }
                esp_err_t err = start_page_from_hdr(ctx);
                if (err != ESP_OK) {
                    ctx->last_err = err;
                    ctx->state = ST_ERROR;
                    return err;
                }
                ctx->state = ST_LINE_REPEAT;
            }
            break;
        }

        case ST_LINE_REPEAT: {
            ctx->line_repeat = data[i++];
            ctx->cur_px = 0;
            ctx->px_got = 0;
            ctx->row_all_white = true;
            ctx->row_has_gray = false;
            ctx->state = ST_LINE_CODE;
            break;
        }

        case ST_LINE_CODE: {
            uint8_t code = data[i++];
            if (code == 0x80) {
                /* Repeat white to end of line */
                while (ctx->cur_px < ctx->width) {
                    emit_gray_byte(ctx, 255);
                }
                esp_err_t err = finish_line_and_advance(ctx);
                if (err != ESP_OK) {
                    ctx->last_err = err;
                    ctx->state = ST_ERROR;
                    return err;
                }
            } else if (code <= 127) {
                ctx->repeat_rem = (uint32_t)code + 1;
                ctx->px_got = 0;
                ctx->state = ST_LINE_REPEAT_PIXEL;
            } else {
                ctx->lit_rem = (uint32_t)(257 - code);
                ctx->px_got = 0;
                ctx->state = ST_LINE_LITERAL_PIXELS;
            }
            break;
        }

        case ST_LINE_REPEAT_PIXEL: {
            ctx->px_buf[ctx->px_got++] = data[i++];
            if (ctx->px_got == (size_t)ctx->bytes_per_pixel) {
                if (ctx->is_black1) {
                    uint8_t b = ctx->px_buf[0];
                    for (uint32_t k = 0; k < ctx->repeat_rem && ctx->cur_px < ctx->width; k++) {
                        emit_black1_byte(ctx, b);
                    }
                } else {
                    uint8_t g = pixel_to_gray(ctx, ctx->px_buf);
                    for (uint32_t k = 0; k < ctx->repeat_rem && ctx->cur_px < ctx->width; k++) {
                        emit_gray_byte(ctx, g);
                    }
                }
                ctx->px_got = 0;
                if (ctx->cur_px >= ctx->width) {
                    esp_err_t err = finish_line_and_advance(ctx);
                    if (err != ESP_OK) {
                        ctx->last_err = err;
                        ctx->state = ST_ERROR;
                        return err;
                    }
                } else {
                    ctx->state = ST_LINE_CODE;
                }
            }
            break;
        }

        case ST_LINE_LITERAL_PIXELS: {
            ctx->px_buf[ctx->px_got++] = data[i++];
            if (ctx->px_got == (size_t)ctx->bytes_per_pixel) {
                if (ctx->is_black1) {
                    emit_black1_byte(ctx, ctx->px_buf[0]);
                } else {
                    emit_gray_byte(ctx, pixel_to_gray(ctx, ctx->px_buf));
                }
                ctx->px_got = 0;
                ctx->lit_rem--;
                if (ctx->cur_px >= ctx->width) {
                    esp_err_t err = finish_line_and_advance(ctx);
                    if (err != ESP_OK) {
                        ctx->last_err = err;
                        ctx->state = ST_ERROR;
                        return err;
                    }
                } else if (ctx->lit_rem == 0) {
                    ctx->state = ST_LINE_CODE;
                }
            }
            break;
        }

        default:
            return ESP_OK;
        }
    }

    return ESP_OK;
}

esp_err_t raster_decoder_finish(raster_ctx_t *ctx, uint32_t *out_pages)
{
    if (!ctx) {
        return ESP_OK;
    }
    esp_err_t err = ctx->last_err;
    if (ctx->backend_ready) {
        if (backend_page_started(ctx) && err == ESP_OK) {
            err = backend_page_end(ctx);
            ctx->pages_printed++;
        }
        esp_err_t end_err = backend_job_end(ctx);
        if (err == ESP_OK) {
            err = end_err;
        }
        ctx->backend_ready = false;
    }
    if (out_pages) {
        *out_pages = ctx->pages_printed;
    }
    return err;
}

void raster_decoder_destroy(raster_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
    if (ctx->backend_ready) {
        backend_job_end(ctx);
    }
    free(ctx->gray_line);
    free(ctx->mono_line);
    free(ctx);
}
