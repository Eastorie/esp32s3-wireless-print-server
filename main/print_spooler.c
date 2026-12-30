#include "print_spooler.h"

#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb_printer.h"

#define TAG "spooler"

typedef struct spool_chunk {
    struct spool_chunk *next;
    size_t len;
    size_t cap;
    uint8_t *data;
} spool_chunk_t;

struct spool_job {
    struct spool_job *next;
    uint32_t job_id;
    raster_format_t fmt;
    char job_name[64];
    int copies;
    spool_chunk_t *head;
    spool_chunk_t *tail;
    size_t total_bytes;
    bool committed;
};

static SemaphoreHandle_t s_mutex;
static SemaphoreHandle_t s_ready_sem;
static spool_job_t *s_q_head;
static spool_job_t *s_q_tail;
static uint32_t s_queued_jobs;
static uint64_t s_reserved_bytes;
static bool s_active;
static bool s_initialized;
static spool_job_state_cb_t s_state_cb;

static void *spool_alloc(size_t size)
{
    void *ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ptr) {
        ptr = malloc(size);
    }
    return ptr;
}

static void free_chunk(spool_chunk_t *c)
{
    if (!c) {
        return;
    }
    size_t cap = c->cap;
    free(c->data);
    free(c);

    if (s_mutex && cap > 0) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_reserved_bytes >= cap) {
            s_reserved_bytes -= cap;
        } else {
            s_reserved_bytes = 0;
        }
        xSemaphoreGive(s_mutex);
    }
}

static void free_job_chunks(spool_job_t *job)
{
    spool_chunk_t *c = job->head;
    while (c) {
        spool_chunk_t *next = c->next;
        free_chunk(c);
        c = next;
    }
    job->head = NULL;
    job->tail = NULL;
}

static void notify_state(uint32_t job_id, int ipp_state, uint32_t pages,
                         uint64_t bytes, esp_err_t err)
{
    if (s_state_cb) {
        s_state_cb(job_id, ipp_state, pages, bytes, err);
    }
}

static void spool_worker_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "PSRAM spool worker started (limit %u KB, max %d jobs)",
             (unsigned)(SPOOL_MAX_TOTAL_BYTES / 1024u), SPOOL_MAX_JOBS);

    while (true) {
        xSemaphoreTake(s_ready_sem, portMAX_DELAY);

        while (true) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            spool_job_t *job = s_q_head;
            if (job) {
                s_q_head = job->next;
                if (!s_q_head) {
                    s_q_tail = NULL;
                }
                job->next = NULL;
                if (s_queued_jobs > 0) {
                    s_queued_jobs--;
                }
                s_active = true;
            } else {
                s_active = false;
            }
            xSemaphoreGive(s_mutex);

            if (!job) {
                break;
            }

            ESP_LOGI(TAG, "Spool Job #%lu dequeued: %u bytes ('%s')",
                     (unsigned long)job->job_id,
                     (unsigned)job->total_bytes,
                     job->job_name[0] ? job->job_name : "(unnamed)");
            notify_state(job->job_id, 5, 0, job->total_bytes, ESP_OK); /* processing */

            esp_err_t job_err = ESP_OK;
            uint32_t pages = 0;
            uint64_t bytes = job->total_bytes;

            if (!usb_printer_is_connected()) {
                job_err = ESP_ERR_INVALID_STATE;
                ESP_LOGW(TAG, "Spool Job #%lu aborted: USB printer disconnected",
                         (unsigned long)job->job_id);
                free_job_chunks(job);
            } else {
                raster_ctx_t *dec = raster_decoder_create(job->fmt, job->job_name, job->copies);
                if (!dec) {
                    job_err = ESP_ERR_NO_MEM;
                    free_job_chunks(job);
                } else {
                    spool_chunk_t *c = job->head;
                    job->head = NULL;
                    job->tail = NULL;
                    while (c) {
                        spool_chunk_t *next = c->next;
                        if (job_err == ESP_OK && c->len > 0) {
                            job_err = raster_decoder_feed(dec, c->data, c->len);
                            if (job_err != ESP_OK) {
                                ESP_LOGE(TAG, "Spool Job #%lu decode/write err: %s",
                                         (unsigned long)job->job_id, esp_err_to_name(job_err));
                            }
                        }
                        free_chunk(c);
                        c = next;
                    }
                    esp_err_t fin_err = raster_decoder_finish(dec, &pages);
                    if (job_err == ESP_OK) {
                        job_err = fin_err;
                    }
                    raster_decoder_destroy(dec);
                }
            }

            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_active = false;
            xSemaphoreGive(s_mutex);

            int final_state = (job_err == ESP_OK) ? 9 : 8; /* completed : aborted */
            ESP_LOGI(TAG, "Spool Job #%lu finished: %llu bytes, %lu pages, err=%s",
                     (unsigned long)job->job_id,
                     (unsigned long long)bytes,
                     (unsigned long)pages,
                     esp_err_to_name(job_err));
            notify_state(job->job_id, final_state, pages, bytes, job_err);
            free(job);
        }
    }
}

esp_err_t print_spooler_init(spool_job_state_cb_t state_cb)
{
    if (s_initialized) {
        return ESP_OK;
    }
    s_state_cb = state_cb;
    s_mutex = xSemaphoreCreateMutex();
    s_ready_sem = xSemaphoreCreateBinary();
    if (!s_mutex || !s_ready_sem) {
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(spool_worker_task, "spool_work",
                                            8192, NULL, 3, NULL, 1);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_initialized = true;
    return ESP_OK;
}

spool_job_t *print_spooler_begin(uint32_t job_id, raster_format_t fmt,
                                 const char *job_name, int copies)
{
    if (!s_initialized) {
        return NULL;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool full = (s_queued_jobs >= SPOOL_MAX_JOBS);
    xSemaphoreGive(s_mutex);
    if (full) {
        ESP_LOGW(TAG, "Spool queue full (%d jobs)", SPOOL_MAX_JOBS);
        return NULL;
    }

    spool_job_t *job = calloc(1, sizeof(spool_job_t));
    if (!job) {
        return NULL;
    }
    job->job_id = job_id;
    job->fmt = fmt;
    job->copies = (copies >= 1 && copies <= 99) ? copies : 1;
    if (job_name && job_name[0]) {
        strncpy(job->job_name, job_name, sizeof(job->job_name) - 1);
    }
    return job;
}

esp_err_t print_spooler_write(spool_job_t *job, const uint8_t *data, size_t len)
{
    if (!job || (!data && len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t offset = 0;
    while (offset < len) {
        spool_chunk_t *tail = job->tail;
        if (!tail || tail->len >= tail->cap) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            bool has_space = (s_reserved_bytes + SPOOL_CHUNK_SIZE <= SPOOL_MAX_TOTAL_BYTES);
            if (has_space) {
                s_reserved_bytes += SPOOL_CHUNK_SIZE;
            }
            xSemaphoreGive(s_mutex);

            if (!has_space) {
                ESP_LOGW(TAG, "Spool PSRAM budget reached (%u KB)",
                         (unsigned)(SPOOL_MAX_TOTAL_BYTES / 1024u));
                return ESP_ERR_NO_MEM;
            }

            spool_chunk_t *nc = calloc(1, sizeof(spool_chunk_t));
            uint8_t *buf = nc ? spool_alloc(SPOOL_CHUNK_SIZE) : NULL;
            if (!nc || !buf) {
                free(buf);
                free(nc);
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                if (s_reserved_bytes >= SPOOL_CHUNK_SIZE) {
                    s_reserved_bytes -= SPOOL_CHUNK_SIZE;
                }
                xSemaphoreGive(s_mutex);
                return ESP_ERR_NO_MEM;
            }

            nc->data = buf;
            nc->cap = SPOOL_CHUNK_SIZE;
            nc->len = 0;
            nc->next = NULL;
            if (!job->head) {
                job->head = nc;
                job->tail = nc;
            } else {
                job->tail->next = nc;
                job->tail = nc;
            }
            tail = nc;
        }

        size_t avail = tail->cap - tail->len;
        size_t take = (len - offset < avail) ? (len - offset) : avail;
        memcpy(tail->data + tail->len, data + offset, take);
        tail->len += take;
        job->total_bytes += take;
        offset += take;
    }
    return ESP_OK;
}

esp_err_t print_spooler_commit(spool_job_t *job)
{
    if (!job) {
        return ESP_ERR_INVALID_ARG;
    }
    if (job->total_bytes == 0) {
        print_spooler_abort(job);
        return ESP_OK;
    }

    job->committed = true;
    job->next = NULL;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_q_tail) {
        s_q_tail->next = job;
        s_q_tail = job;
    } else {
        s_q_head = job;
        s_q_tail = job;
    }
    s_queued_jobs++;
    uint32_t qlen = s_queued_jobs;
    uint64_t rbytes = s_reserved_bytes;
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Spool Job #%lu queued (%u bytes, queue=%lu, reserved=%llu KB)",
             (unsigned long)job->job_id,
             (unsigned)job->total_bytes,
             (unsigned long)qlen,
             (unsigned long long)(rbytes / 1024u));

    xSemaphoreGive(s_ready_sem);
    return ESP_OK;
}

void print_spooler_abort(spool_job_t *job)
{
    if (!job) {
        return;
    }
    free_job_chunks(job);
    free(job);
}

void print_spooler_get_stats(spool_stats_t *out_stats)
{
    if (!out_stats) {
        return;
    }
    if (!s_mutex) {
        memset(out_stats, 0, sizeof(*out_stats));
        out_stats->max_bytes = SPOOL_MAX_TOTAL_BYTES;
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    out_stats->job_active = s_active;
    out_stats->queued_jobs = s_queued_jobs;
    out_stats->queued_bytes = s_reserved_bytes;
    out_stats->max_bytes = SPOOL_MAX_TOTAL_BYTES;
    xSemaphoreGive(s_mutex);
}
