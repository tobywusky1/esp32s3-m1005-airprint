#pragma once

#include <stddef.h>
#include <stdint.h>
#include "m1005_xqx.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *printer_name;
    const char *ip_addr;
    const char *hostname;
    const char *usb_device;
    int density;
    int dither_mode;
} m1005_test_page_info_t;

/**
 * Render a sharp 600 DPI 1-bit calibration & diagnostics test page directly
 * into a `paper->bpl_16 * paper->printable_h_600` buffer (no phone or PC needed).
 */
void m1005_render_test_page(const m1005_paper_spec_t *paper,
                            uint8_t *bitmap_1bit,
                            const m1005_test_page_info_t *info);

#ifdef __cplusplus
}
#endif
