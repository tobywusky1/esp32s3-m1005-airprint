#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HP_USB_VID          0x03F0
#define HP_M1005_USB_PID    0x3B17

typedef struct {
    bool connected;
    bool is_m1005;              /* true if VID:PID == 03f0:3b17 or MDL contains M1005 */
    uint16_t vid;
    uint16_t pid;
    uint8_t interface_num;
    uint8_t ep_out;
    uint8_t ep_in;
    uint8_t port_status;        /* Last read IEEE 1284 port status (0x18 = healthy) */
    bool paper_empty;           /* (port_status & 0x20) != 0 */
    bool has_error;             /* (port_status & 0x08) == 0 */
    bool online;                /* (port_status & 0x10) != 0 */
    char manufacturer[48];
    char product[48];
    char serial[32];
    char ieee1284_id[192];
    uint64_t total_bytes_sent;
} usb_m1005_status_t;

typedef void (*usb_m1005_event_cb_t)(bool connected);

/** Start ESP32-S3 USB OTG Host driver dedicated to claiming Printer Class Interface. */
esp_err_t usb_m1005_init(usb_m1005_event_cb_t on_conn_change);

/** Quick check if a USB printer is attached and claimed. */
bool usb_m1005_is_connected(void);

/** Poll fresh port status (if idle) or return cached snapshot. */
void usb_m1005_get_status(usb_m1005_status_t *out, bool poll_ep0);

/** Begin a USB print transmission session. */
esp_err_t usb_m1005_job_begin(void);

/**
 * Write raw XQX / PJL stream bytes to Bulk OUT endpoint (double-buffered 4KB DMA).
 * Patiently waits if printer reports paper-empty (up to 10 minutes), aborting immediately if cancelled.
 */
esp_err_t usb_m1005_write(const uint8_t *data, size_t len);

/** Flush pending DMA buffers to the printer. */
esp_err_t usb_m1005_flush(void);

/** Signal active USB write/flush to abort immediately. */
void usb_m1005_abort_active(void);

/**
 * End USB print transmission session.
 * @param need_bus_reset  If true (e.g., cancelled or failed mid-XQX-stream), performs a
 *                        hardware USB root port bus reset (SE0) so M1005 discards partial data
 *                        cleanly without printing garbage (since M1005 ignores Soft-Reset).
 */
esp_err_t usb_m1005_job_end(bool need_bus_reset);

/** Trigger an immediate USB root port hardware bus reset & re-enumeration (when idle). */
esp_err_t usb_m1005_bus_reset(void);

#ifdef __cplusplus
}
#endif
