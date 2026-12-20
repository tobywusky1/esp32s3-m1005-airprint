#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "raster_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PIPE_STATE_IDLE = 0,
    PIPE_STATE_PRINTING = 1,
    PIPE_STATE_CANCELING = 2,
} pipe_state_t;

typedef struct {
    pipe_state_t state;
    char active_job_name[64];
    char active_source[32];     /* e.g. "AirPrint/IPP", "Test Page", "Windows RAW:9100" */
    int current_page;
    int progress_percent;       /* 0..100 within current page, or -1 */
    size_t bytes_in;
    size_t bytes_out;
    uint32_t completed_jobs;
    uint32_t completed_pages;
    char last_error[96];
} pipe_status_t;

/** Initialize dual-core PSRAM print pipeline and job mutex. */
esp_err_t print_pipeline_init(void);

/** Snapshot live pipeline state for Web UI & LED indicator. */
void print_pipeline_get_status(pipe_status_t *out);

/** True if any print job (IPP, Test Page, or RAW9100) is currently running. */
bool print_pipeline_is_busy(void);

/** Request immediate cancellation of whatever job is currently running. */
void print_pipeline_request_cancel(void);

/** Check if cancellation was requested for the current job. */
bool print_pipeline_is_cancel_requested(void);

/**
 * Execute an IPP raster print job using Dual-Core PSRAM pipeline:
 *  - Calling thread (Core 0) streams HTTP/IPP body into a 1.5 MB PSRAM ring buffer.
 *  - Worker task pinned to Core 1 decodes URF/PWG, dithers into 4.16 MB PSRAM page bitmap,
 *    compresses JBIG1+XQX, and transmits to HP M1005 via USB Bulk OUT.
 *
 * @param requested_media  Optional IPP media keyword (e.g. "iso_a4_210x297mm"), or NULL for auto-detect.
 * @param out_pages        Receives number of completed pages.
 * @return 0 on success, or negative RASTER_ERR_* / -100 if busy / -101 on USB error.
 */
int print_pipeline_run_ipp_job(const char *job_name,
                               const char *user_name,
                               const char *requested_media,
                               raster_read_fn net_read_fn,
                               void *net_read_ctx,
                               int *out_pages);

/** Trigger an asynchronous 600 DPI hardware calibration test page (non-blocking). */
esp_err_t print_pipeline_trigger_test_page(void);

/** Lock/unlock pipeline for external raw stream (TCP 9100). */
bool print_pipeline_begin_external_job(const char *source_name, uint32_t wait_ms);
void print_pipeline_update_external_bytes(size_t bytes);
void print_pipeline_end_external_job(bool ok);

#ifdef __cplusplus
}
#endif
