#include "print_pipeline.h"
#include "app_config.h"
#include "dither.h"
#include "m1005_xqx.h"
#include "status_led.h"
#include "test_page.h"
#include "usb_m1005.h"
#include "wifi_mgr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "pipeline";

/* 1.5 MB PSRAM Ring Buffer decoupling Core 0 Wi-Fi TCP recv from Core 1 JBIG1 encoding */
#define NET_RING_CAP_BYTES      (1536 * 1024)
#define NET_FEED_CHUNK_BYTES    8192

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t head;
    size_t tail;
    size_t count;
    bool eof;
    bool net_err;
    bool consumer_done;
    SemaphoreHandle_t mtx;
    SemaphoreHandle_t data_avail_sem;
    SemaphoreHandle_t space_avail_sem;
} psram_ring_t;

static struct {
    SemaphoreHandle_t job_mutex;
    SemaphoreHandle_t state_lock;
    volatile bool cancel_req;
    pipe_status_t status;
} s_pipe;

static void *alloc_psram_or_ram(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = malloc(size);
    }
    return p;
}

esp_err_t print_pipeline_init(void)
{
    memset(&s_pipe, 0, sizeof(s_pipe));
    s_pipe.job_mutex = xSemaphoreCreateMutex();
    s_pipe.state_lock = xSemaphoreCreateMutex();
    if (!s_pipe.job_mutex || !s_pipe.state_lock) {
        return ESP_ERR_NO_MEM;
    }
    s_pipe.status.progress_percent = -1;
    return ESP_OK;
}

void print_pipeline_get_status(pipe_status_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    *out = s_pipe.status;
    xSemaphoreGive(s_pipe.state_lock);
}

bool print_pipeline_is_busy(void)
{
    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    bool busy = (s_pipe.status.state != PIPE_STATE_IDLE);
    xSemaphoreGive(s_pipe.state_lock);
    return busy;
}

void print_pipeline_request_cancel(void)
{
    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    if (s_pipe.status.state == PIPE_STATE_PRINTING) {
        s_pipe.status.state = PIPE_STATE_CANCELING;
        s_pipe.cancel_req = true;
        usb_m1005_abort_active();
        ESP_LOGW(TAG, "Cancellation requested for active print job");
    }
    xSemaphoreGive(s_pipe.state_lock);
}

bool print_pipeline_is_cancel_requested(void)
{
    return s_pipe.cancel_req;
}

static void set_job_active(const char *source, const char *name)
{
    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    s_pipe.cancel_req = false;
    s_pipe.status.state = PIPE_STATE_PRINTING;
    snprintf(s_pipe.status.active_source, sizeof(s_pipe.status.active_source), "%s", source ? source : "Print");
    snprintf(s_pipe.status.active_job_name, sizeof(s_pipe.status.active_job_name), "%s",
             (name && name[0]) ? name : "Untitled");
    s_pipe.status.current_page = 0;
    s_pipe.status.progress_percent = 0;
    s_pipe.status.bytes_in = 0;
    s_pipe.status.bytes_out = 0;
    s_pipe.status.last_error[0] = '\0';
    xSemaphoreGive(s_pipe.state_lock);
    status_led_set_printing(true);
}

static void set_job_idle(bool ok, int pages_added, const char *err_msg)
{
    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    if (ok && pages_added > 0) {
        s_pipe.status.completed_jobs++;
        s_pipe.status.completed_pages += (uint32_t)pages_added;
    }
    if (!ok && err_msg && err_msg[0]) {
        snprintf(s_pipe.status.last_error, sizeof(s_pipe.status.last_error), "%s", err_msg);
    }
    s_pipe.status.state = PIPE_STATE_IDLE;
    s_pipe.status.active_job_name[0] = '\0';
    s_pipe.status.active_source[0] = '\0';
    s_pipe.status.progress_percent = -1;
    s_pipe.cancel_req = false;
    xSemaphoreGive(s_pipe.state_lock);
    status_led_set_printing(false);
}

bool print_pipeline_begin_external_job(const char *source_name, uint32_t wait_ms)
{
    if (xSemaphoreTake(s_pipe.job_mutex, pdMS_TO_TICKS(wait_ms)) != pdTRUE) {
        return false;
    }
    set_job_active(source_name, source_name);
    return true;
}

void print_pipeline_update_external_bytes(size_t bytes)
{
    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    s_pipe.status.bytes_in = bytes;
    s_pipe.status.bytes_out = bytes;
    xSemaphoreGive(s_pipe.state_lock);
}

void print_pipeline_end_external_job(bool ok)
{
    set_job_idle(ok, ok ? 1 : 0, ok ? NULL : "RAW:9100 stream interrupted");
    xSemaphoreGive(s_pipe.job_mutex);
}

/* -------------------------------------------------------------------------- */
/* PSRAM Ring Buffer helpers (Core 0 producer -> Core 1 consumer)             */
/* -------------------------------------------------------------------------- */

static bool ring_init(psram_ring_t *r, size_t cap)
{
    memset(r, 0, sizeof(*r));
    r->buf = (uint8_t *)alloc_psram_or_ram(cap);
    if (!r->buf) {
        cap = 256 * 1024;
        r->buf = (uint8_t *)alloc_psram_or_ram(cap);
    }
    r->cap = cap;
    r->mtx = xSemaphoreCreateMutex();
    r->data_avail_sem = xSemaphoreCreateBinary();
    r->space_avail_sem = xSemaphoreCreateBinary();
    if (!r->buf || !r->mtx || !r->data_avail_sem || !r->space_avail_sem) {
        free(r->buf);
        if (r->mtx) vSemaphoreDelete(r->mtx);
        if (r->data_avail_sem) vSemaphoreDelete(r->data_avail_sem);
        if (r->space_avail_sem) vSemaphoreDelete(r->space_avail_sem);
        memset(r, 0, sizeof(*r));
        return false;
    }
    return true;
}

static void ring_destroy(psram_ring_t *r)
{
    free(r->buf);
    if (r->mtx) vSemaphoreDelete(r->mtx);
    if (r->data_avail_sem) vSemaphoreDelete(r->data_avail_sem);
    if (r->space_avail_sem) vSemaphoreDelete(r->space_avail_sem);
    memset(r, 0, sizeof(*r));
}

static bool ring_push(psram_ring_t *r, const uint8_t *data, size_t len)
{
    size_t pushed = 0;
    while (pushed < len) {
        if (s_pipe.cancel_req) return false;
        xSemaphoreTake(r->mtx, portMAX_DELAY);
        if (r->consumer_done) {
            xSemaphoreGive(r->mtx);
            return false;
        }
        size_t free_space = r->cap - r->count;
        if (free_space == 0) {
            xSemaphoreGive(r->mtx);
            xSemaphoreTake(r->space_avail_sem, pdMS_TO_TICKS(100));
            continue;
        }
        size_t take = (len - pushed) < free_space ? (len - pushed) : free_space;
        size_t first = (r->cap - r->head) < take ? (r->cap - r->head) : take;
        memcpy(r->buf + r->head, data + pushed, first);
        if (take > first) {
            memcpy(r->buf, data + pushed + first, take - first);
        }
        r->head = (r->head + take) % r->cap;
        r->count += take;
        pushed += take;
        xSemaphoreGive(r->mtx);
        xSemaphoreGive(r->data_avail_sem);
    }
    return true;
}

static int ring_read_cb(void *ctx, uint8_t *out, size_t max_len)
{
    psram_ring_t *r = (psram_ring_t *)ctx;
    for (;;) {
        if (s_pipe.cancel_req) return -1;
        xSemaphoreTake(r->mtx, portMAX_DELAY);
        if (r->count > 0) {
            size_t take = max_len < r->count ? max_len : r->count;
            size_t first = (r->cap - r->tail) < take ? (r->cap - r->tail) : take;
            memcpy(out, r->buf + r->tail, first);
            if (take > first) {
                memcpy(out + first, r->buf, take - first);
            }
            r->tail = (r->tail + take) % r->cap;
            r->count -= take;
            xSemaphoreGive(r->mtx);
            xSemaphoreGive(r->space_avail_sem);
            return (int)take;
        }
        bool eof = r->eof;
        bool err = r->net_err;
        xSemaphoreGive(r->mtx);
        if (err) return -1;
        if (eof) return 0;
        xSemaphoreTake(r->data_avail_sem, pdMS_TO_TICKS(100));
    }
}

/* -------------------------------------------------------------------------- */
/* Core 1 Consumer Worker: Raster -> Dither -> JBIG1/XQX -> USB Bulk OUT      */
/* -------------------------------------------------------------------------- */

typedef struct {
    psram_ring_t *ring;
    app_config_t cfg;
    const m1005_paper_spec_t *forced_paper;

    m1005_xqx_encoder_t xqx;
    m1005_dither_ctx_t dither;
    const m1005_paper_spec_t *cur_paper;
    uint8_t *page_bitmap;
    size_t page_bitmap_cap;

    bool usb_opened;
    bool mid_page_usb_write;
    bool usb_failed;
    int pages_completed;
    int result_rc;
    SemaphoreHandle_t done_sem;
} core1_worker_t;

static int usb_xqx_write_cb(void *ctx, const uint8_t *data, size_t len)
{
    core1_worker_t *w = (core1_worker_t *)ctx;
    if (s_pipe.cancel_req) {
        return -1;
    }
    if (usb_m1005_write(data, len) != ESP_OK) {
        w->usb_failed = true;
        return -1;
    }
    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    s_pipe.status.bytes_out += len;
    xSemaphoreGive(s_pipe.state_lock);
    return 0;
}

static int worker_on_page_begin(void *user, const raster_page_info_t *pg)
{
    core1_worker_t *w = (core1_worker_t *)user;
    if (s_pipe.cancel_req) return -1;

    const m1005_paper_spec_t *paper = w->forced_paper;
    if (!paper) {
        paper = m1005_match_paper(pg->width, pg->height, pg->dpi_x);
    }
    w->cur_paper = paper;

    size_t needed = (size_t)paper->bpl_16 * paper->printable_h_600;
    if (needed > w->page_bitmap_cap) {
        free(w->page_bitmap);
        w->page_bitmap = (uint8_t *)alloc_psram_or_ram(needed);
        w->page_bitmap_cap = w->page_bitmap ? needed : 0;
    }
    if (!w->page_bitmap) {
        ESP_LOGE(TAG, "Failed to allocate %u KB PSRAM for 600 DPI page bitmap", (unsigned)(needed / 1024));
        return -1;
    }

    if (m1005_dither_begin(&w->dither, paper, w->page_bitmap,
                           pg->width, pg->height, pg->dpi_x, pg->dpi_y,
                           (m1005_dither_mode_t)w->cfg.dither_mode,
                           w->cfg.contrast_bias) != 0) {
        return -1;
    }

    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    s_pipe.status.current_page = pg->page_index;
    s_pipe.status.progress_percent = 0;
    xSemaphoreGive(s_pipe.state_lock);

    ESP_LOGI(TAG, "Page %d start: %dx%d @ %dx%d DPI (%dbpp) -> M1005 %s (%ux%u @ 600 DPI)",
             pg->page_index, pg->width, pg->height, pg->dpi_x, pg->dpi_y, pg->bits_per_pixel,
             paper->name, (unsigned)paper->printable_w_600, (unsigned)paper->printable_h_600);
    return 0;
}

static int worker_on_scanline(void *user, int y, const uint8_t *gray8_line)
{
    core1_worker_t *w = (core1_worker_t *)user;
    if (s_pipe.cancel_req) return -1;

    m1005_dither_line(&w->dither, y, gray8_line);

    if ((y & 127) == 127) {
        if (w->dither.src_h > 0) {
            int pct = (y * 60) / w->dither.src_h; /* 0..60% = decode+dither, 60..100% = JBIG1+USB */
            xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
            s_pipe.status.progress_percent = pct;
            xSemaphoreGive(s_pipe.state_lock);
        }
        vTaskDelay(1);
    }
    return 0;
}

static int worker_on_page_end(void *user, const raster_page_info_t *pg)
{
    core1_worker_t *w = (core1_worker_t *)user;
    m1005_dither_end(&w->dither);
    if (s_pipe.cancel_req) {
        return -1;
    }

    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    s_pipe.status.progress_percent = 65;
    xSemaphoreGive(s_pipe.state_lock);

    int64_t t0 = esp_timer_get_time();
    if (!w->usb_opened) {
        if (usb_m1005_job_begin() != ESP_OK) {
            w->usb_failed = true;
            return -1;
        }
        w->usb_opened = true;
    }

    /* Mark mid_page_usb_write while emitting XQX_START_PAGE..XQX_END_PAGE so an abort knows if stream tore */
    w->mid_page_usb_write = true;
    int rc = m1005_xqx_encode_page(&w->xqx, w->cur_paper, w->page_bitmap);
    if (rc == 0) {
        w->mid_page_usb_write = false;
        w->pages_completed++;
        xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
        s_pipe.status.progress_percent = 100;
        xSemaphoreGive(s_pipe.state_lock);
        ESP_LOGI(TAG, "Page %d JBIG1+XQX sent in %lld ms (cumulative XQX %u bytes)",
                 pg->page_index, (long long)((esp_timer_get_time() - t0) / 1000),
                 (unsigned)w->xqx.bytes_emitted);
    }
    return rc;
}

static void core1_encode_task(void *arg)
{
    core1_worker_t *w = (core1_worker_t *)arg;

    m1005_xqx_job_params_t xparams = {
        .density = w->cfg.density,
        .economode = w->cfg.economode,
        .copies = 1,
        .media_type = 1,
        .media_source = 7,
        .fixed_timestamp = NULL,
    };
    m1005_xqx_init(&w->xqx, usb_xqx_write_cb, w, &xparams);

    raster_callbacks_t rcb = {
        .on_page_begin = worker_on_page_begin,
        .on_scanline   = worker_on_scanline,
        .on_page_end   = worker_on_page_end,
    };

    int rc = raster_stream_decode(ring_read_cb, w->ring, &rcb, w);
    m1005_dither_end(&w->dither);

    /* Unblock Core 0 producer if we exited early */
    xSemaphoreTake(w->ring->mtx, portMAX_DELAY);
    w->ring->consumer_done = true;
    xSemaphoreGive(w->ring->mtx);
    xSemaphoreGive(w->ring->space_avail_sem);

    if (w->usb_opened) {
        bool clean_doc_close = false;
        if (!w->mid_page_usb_write && !w->usb_failed && w->xqx.doc_started) {
            /* Even if user cancelled between pages, closing XQX_END_DOC + PJL EOJ cleanly prevents bus reset! */
            bool saved_cancel = s_pipe.cancel_req;
            s_pipe.cancel_req = false;
            if (m1005_xqx_end_doc(&w->xqx) == 0 && usb_m1005_flush() == ESP_OK) {
                clean_doc_close = true;
            }
            s_pipe.cancel_req = saved_cancel;
        }
        bool need_reset = !clean_doc_close && (w->mid_page_usb_write || w->usb_failed || w->xqx.doc_started);
        if (usb_m1005_job_end(need_reset) != ESP_OK) {
            w->usb_failed = true;
        }
    }

    free(w->page_bitmap);
    w->page_bitmap = NULL;
    w->result_rc = w->usb_failed ? -101 : rc;
    xSemaphoreGive(w->done_sem);
    vTaskDelete(NULL);
}

int print_pipeline_run_ipp_job(const char *job_name,
                               const char *user_name,
                               const char *requested_media,
                               raster_read_fn net_read_fn,
                               void *net_read_ctx,
                               int *out_pages)
{
    (void)user_name;
    if (out_pages) *out_pages = 0;

    if (!usb_m1005_is_connected()) {
        return -101;
    }
    if (xSemaphoreTake(s_pipe.job_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return -100;
    }

    set_job_active("AirPrint / IPP", job_name);

    psram_ring_t ring;
    if (!ring_init(&ring, NET_RING_CAP_BYTES)) {
        set_job_idle(false, 0, "Out of PSRAM for network ring buffer");
        xSemaphoreGive(s_pipe.job_mutex);
        return RASTER_ERR_NOMEM;
    }

    uint8_t *feed_buf = (uint8_t *)malloc(NET_FEED_CHUNK_BYTES);
    core1_worker_t *worker = (core1_worker_t *)calloc(1, sizeof(*worker));
    if (!feed_buf || !worker) {
        free(feed_buf);
        free(worker);
        ring_destroy(&ring);
        set_job_idle(false, 0, "Out of heap memory");
        xSemaphoreGive(s_pipe.job_mutex);
        return RASTER_ERR_NOMEM;
    }

    worker->ring = &ring;
    app_config_get(&worker->cfg);
    worker->forced_paper = m1005_find_paper_by_pwg(requested_media);
    worker->done_sem = xSemaphoreCreateBinary();

    /* Launch CPU-intensive Raster+Dither+JBIG1+XQX consumer pinned to Core 1 */
    if (!worker->done_sem ||
        xTaskCreatePinnedToCore(core1_encode_task, "m1005_enc", 12288, worker, 5, NULL, 1) != pdPASS) {
        if (worker->done_sem) vSemaphoreDelete(worker->done_sem);
        free(feed_buf);
        free(worker);
        ring_destroy(&ring);
        set_job_idle(false, 0, "Failed to spawn Core 1 encoder task");
        xSemaphoreGive(s_pipe.job_mutex);
        return RASTER_ERR_NOMEM;
    }

    /* Core 0 (current HTTP thread) pumps network stream into 1.5 MB PSRAM ring buffer */
    for (;;) {
        if (s_pipe.cancel_req) {
            break;
        }
        int n = net_read_fn(net_read_ctx, feed_buf, NET_FEED_CHUNK_BYTES);
        if (n == 0) {
            xSemaphoreTake(ring.mtx, portMAX_DELAY);
            ring.eof = true;
            xSemaphoreGive(ring.mtx);
            xSemaphoreGive(ring.data_avail_sem);
            break;
        }
        if (n < 0) {
            xSemaphoreTake(ring.mtx, portMAX_DELAY);
            ring.net_err = true;
            xSemaphoreGive(ring.mtx);
            xSemaphoreGive(ring.data_avail_sem);
            break;
        }
        xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
        s_pipe.status.bytes_in += (size_t)n;
        xSemaphoreGive(s_pipe.state_lock);

        if (!ring_push(&ring, feed_buf, (size_t)n)) {
            break;
        }
    }

    /* Wait for Core 1 encoder & USB transmission to finish */
    xSemaphoreTake(worker->done_sem, portMAX_DELAY);

    int rc = worker->result_rc;
    int pages = worker->pages_completed;
    if (out_pages) *out_pages = pages;

    vSemaphoreDelete(worker->done_sem);
    free(feed_buf);
    free(worker);
    ring_destroy(&ring);

    bool ok = (rc > 0) && !s_pipe.cancel_req;
    const char *err_str = ok ? NULL
                             : s_pipe.cancel_req ? "Canceled by user"
                             : (rc == -101) ? "USB transfer error"
                             : raster_stream_strerror(rc);
    set_job_idle(ok, pages, err_str);
    xSemaphoreGive(s_pipe.job_mutex);
    return rc;
}

/* -------------------------------------------------------------------------- */
/* Asynchronous 1-Click 600 DPI Hardware Test Page                            */
/* -------------------------------------------------------------------------- */

typedef struct {
    bool failed;
} test_page_usb_ctx_t;

static int test_page_write_cb(void *ctx, const uint8_t *data, size_t len)
{
    test_page_usb_ctx_t *t = (test_page_usb_ctx_t *)ctx;
    if (s_pipe.cancel_req) return -1;
    if (usb_m1005_write(data, len) != ESP_OK) {
        t->failed = true;
        return -1;
    }
    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    s_pipe.status.bytes_out += len;
    xSemaphoreGive(s_pipe.state_lock);
    return 0;
}

static void test_page_task(void *arg)
{
    (void)arg;
    app_config_t cfg;
    app_config_get(&cfg);

    const m1005_paper_spec_t *paper = m1005_get_paper_spec((m1005_paper_id_t)cfg.default_paper);
    size_t bm_size = (size_t)paper->bpl_16 * paper->printable_h_600;
    uint8_t *bm = (uint8_t *)alloc_psram_or_ram(bm_size);
    if (!bm) {
        set_job_idle(false, 0, "Out of PSRAM for test page");
        xSemaphoreGive(s_pipe.job_mutex);
        vTaskDelete(NULL);
        return;
    }

    char ip_str[32] = "0.0.0.0";
    wifi_mgr_get_ip_str(ip_str, sizeof(ip_str));
    usb_m1005_status_t ust;
    usb_m1005_get_status(&ust, false);
    char udev[128];
    snprintf(udev, sizeof(udev), "%s %s (%04x:%04x)",
             ust.manufacturer, ust.product, ust.vid, ust.pid);

    m1005_test_page_info_t info = {
        .printer_name = cfg.printer_name,
        .ip_addr = ip_str,
        .hostname = cfg.hostname,
        .usb_device = udev,
        .density = cfg.density,
        .dither_mode = cfg.dither_mode,
    };

    xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
    s_pipe.status.current_page = 1;
    s_pipe.status.progress_percent = 30;
    xSemaphoreGive(s_pipe.state_lock);

    m1005_render_test_page(paper, bm, &info);

    bool ok = false;
    if (!s_pipe.cancel_req && usb_m1005_job_begin() == ESP_OK) {
        test_page_usb_ctx_t tctx = { .failed = false };
        m1005_xqx_job_params_t xparams = {
            .density = cfg.density,
            .economode = cfg.economode,
            .copies = 1,
            .media_type = 1,
            .media_source = 7,
            .fixed_timestamp = NULL,
        };
        m1005_xqx_encoder_t enc;
        m1005_xqx_init(&enc, test_page_write_cb, &tctx, &xparams);

        xSemaphoreTake(s_pipe.state_lock, portMAX_DELAY);
        s_pipe.status.progress_percent = 65;
        xSemaphoreGive(s_pipe.state_lock);

        if (m1005_xqx_start_doc(&enc) == 0 &&
            m1005_xqx_encode_page(&enc, paper, bm) == 0 &&
            m1005_xqx_end_doc(&enc) == 0 &&
            !tctx.failed) {
            ok = (usb_m1005_job_end(false) == ESP_OK);
        } else {
            usb_m1005_job_end(true);
        }
    }

    free(bm);
    set_job_idle(ok, ok ? 1 : 0, ok ? NULL : "Test page USB transmission failed");
    xSemaphoreGive(s_pipe.job_mutex);
    ESP_LOGI(TAG, "Hardware calibration test page finished: %s", ok ? "SUCCESS" : "FAILED");
    vTaskDelete(NULL);
}

esp_err_t print_pipeline_trigger_test_page(void)
{
    if (!usb_m1005_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_pipe.job_mutex, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    set_job_active("Built-in Test", "600 DPI Calibration Test Page");
    if (xTaskCreatePinnedToCore(test_page_task, "test_page", 10240, NULL, 5, NULL, 1) != pdPASS) {
        set_job_idle(false, 0, "Failed to start test page task");
        xSemaphoreGive(s_pipe.job_mutex);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
