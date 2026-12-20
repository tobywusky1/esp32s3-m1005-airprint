#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "m1005_xqx.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    M1005_DITHER_HYBRID = 0,          /* Sharp text edges + Floyd-Steinberg midtones (recommended) */
    M1005_DITHER_FLOYD_STEINBERG = 1, /* Serpentine Floyd-Steinberg error diffusion */
    M1005_DITHER_BAYER_8X8 = 2,       /* Laser-clustered 8x8 Bayer halftone screen */
    M1005_DITHER_THRESHOLD = 3,       /* Pure bi-level threshold (crisp text / barcodes) */
} m1005_dither_mode_t;

typedef struct {
    const m1005_paper_spec_t *paper;
    uint8_t *dst_bitmap;        /* Output 1-bit 600 DPI printable canvas (bpl_16 * printable_h_600) */
    m1005_dither_mode_t mode;
    int contrast_bias;          /* -40 .. +40 (positive = darker) */

    int src_w;
    int src_h;
    int src_dpi_x;
    int src_dpi_y;

    /* Mapping from source scaled-600DPI coordinates to printable canvas */
    int crop_or_pad_x;          /* Offset in 600 DPI destination X (negative = crop left margin) */
    int crop_or_pad_y;          /* Offset in 600 DPI destination Y (negative = crop top margin) */

    uint8_t lut[256];           /* Contrast-adjusted tone lookup (0=black .. 255=white) */
    uint8_t *line600_buf;       /* Resampled 600 DPI grayscale scanline of length printable_w_600 */
    int16_t *err_cur;           /* Error diffusion row buffer (printable_w_600 + 4) */
    int16_t *err_next;          /* Next row error diffusion buffer (printable_w_600 + 4) */
    int last_dst_y;
} m1005_dither_ctx_t;

/**
 * Initialize per-page resampler & halftoning pipeline.
 * Clears `dst_bitmap` to all-white (0x00) and allocates small line buffers (~25 KB).
 */
int m1005_dither_begin(m1005_dither_ctx_t *ctx,
                       const m1005_paper_spec_t *paper,
                       uint8_t *dst_bitmap,
                       int src_w, int src_h,
                       int src_dpi_x, int src_dpi_y,
                       m1005_dither_mode_t mode,
                       int contrast_bias);

/**
 * Feed one source scanline `src_y` (0-based).
 * Automatically handles 300->600 DPI 2x upscaling (or arbitrary DPI scaling), margin alignment,
 * and halftoning into `dst_bitmap`. Passing `gray8_line == NULL` fast-skips white lines!
 */
void m1005_dither_line(m1005_dither_ctx_t *ctx, int src_y, const uint8_t *gray8_line);

/** Free internal per-line buffers. */
void m1005_dither_end(m1005_dither_ctx_t *ctx);

#ifdef __cplusplus
}
#endif
