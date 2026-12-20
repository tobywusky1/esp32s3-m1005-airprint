#include "dither.h"

#include <stdlib.h>
#include <string.h>

/* 8x8 clustered-dot halftone screen (0..63) tuned for 600 DPI monochrome laser engines */
static const uint8_t k_laser_halftone_8x8[8][8] = {
    {24, 10, 12, 26, 35, 47, 49, 37},
    { 8,  0,  2, 14, 45, 59, 61, 51},
    {22,  6,  4, 16, 43, 57, 63, 53},
    {30, 20, 18, 28, 33, 41, 55, 39},
    {34, 46, 48, 36, 25, 11, 13, 27},
    {44, 58, 60, 50,  9,  1,  3, 15},
    {42, 56, 62, 52, 23,  7,  5, 17},
    {32, 40, 54, 38, 31, 21, 19, 29},
};

static void build_tone_lut(uint8_t lut[256], int contrast_bias)
{
    if (contrast_bias < -40) contrast_bias = -40;
    if (contrast_bias > 40)  contrast_bias = 40;

    /*
     * Keep near-white >= 252 pure white (255) so scanned page backgrounds never accumulate
     * toner dust, while shifting midtones according to contrast_bias.
     */
    for (int i = 0; i < 256; i++) {
        if (i >= 252) {
            lut[i] = 255;
            continue;
        }
        if (i <= 3) {
            lut[i] = 0;
            continue;
        }
        /* Positive bias darkens (reduces luminance value toward 0) */
        int v = i - (contrast_bias * 2);
        /* Mild S-curve contrast boost when contrast_bias > 0 */
        if (contrast_bias > 0) {
            int centered = v - 128;
            v = 128 + (centered * (100 + contrast_bias / 2)) / 100;
        }
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        lut[i] = (uint8_t)v;
    }
}

int m1005_dither_begin(m1005_dither_ctx_t *ctx,
                       const m1005_paper_spec_t *paper,
                       uint8_t *dst_bitmap,
                       int src_w, int src_h,
                       int src_dpi_x, int src_dpi_y,
                       m1005_dither_mode_t mode,
                       int contrast_bias)
{
    if (!ctx || !paper || !dst_bitmap || src_w <= 0 || src_h <= 0 || src_dpi_x <= 0 || src_dpi_y <= 0) {
        return -1;
    }
    memset(ctx, 0, sizeof(*ctx));
    ctx->paper = paper;
    ctx->dst_bitmap = dst_bitmap;
    ctx->mode = mode;
    ctx->contrast_bias = contrast_bias;
    ctx->src_w = src_w;
    ctx->src_h = src_h;
    ctx->src_dpi_x = src_dpi_x;
    ctx->src_dpi_y = src_dpi_y;
    ctx->last_dst_y = -1;

    /* Clear 600 DPI 1-bit destination canvas to all-white (0) */
    memset(dst_bitmap, 0, (size_t)paper->bpl_16 * paper->printable_h_600);

    build_tone_lut(ctx->lut, contrast_bias);

    /*
     * Compute scaled 600 DPI dimensions of incoming page and center onto printable canvas.
     * For full-page A4 @ 600 DPI (4960x7016 -> printable 4784x6848):
     *   crop_or_pad_x = (4784 - 4960) / 2 = -88 (exact M1005 88px left margin clip!)
     *   crop_or_pad_y = (6848 - 7016) / 2 = -84 (exact M1005 84px top margin clip!)
     * For full-page A4 @ 300 DPI (2480x3508 -> scaled 4960x7016):
     *   exact same -88, -84 clip!
     */
    int scaled_w = (int)((int64_t)src_w * 600 / src_dpi_x);
    int scaled_h = (int)((int64_t)src_h * 600 / src_dpi_y);
    ctx->crop_or_pad_x = ((int)paper->printable_w_600 - scaled_w) / 2;
    ctx->crop_or_pad_y = ((int)paper->printable_h_600 - scaled_h) / 2;

    const size_t pw = paper->printable_w_600;
    ctx->line600_buf = (uint8_t *)malloc(pw);
    ctx->err_cur     = (int16_t *)calloc(pw + 4, sizeof(int16_t));
    ctx->err_next    = (int16_t *)calloc(pw + 4, sizeof(int16_t));
    if (!ctx->line600_buf || !ctx->err_cur || !ctx->err_next) {
        m1005_dither_end(ctx);
        return -1;
    }
    return 0;
}

/* Resample source grayscale row into 600 DPI printable_w_600 row with LUT applied */
static bool resample_row_600(const m1005_dither_ctx_t *ctx, const uint8_t *src_gray, uint8_t *dst600)
{
    const int pw = (int)ctx->paper->printable_w_600;
    const int pad_x = ctx->crop_or_pad_x;
    const uint8_t *lut = ctx->lut;
    bool all_white = true;

    if (ctx->src_dpi_x == 600) {
        /* Fast 1:1 600 DPI path */
        for (int dx = 0; dx < pw; dx++) {
            int sx = dx - pad_x;
            uint8_t g = (sx >= 0 && sx < ctx->src_w) ? lut[src_gray[sx]] : 255;
            dst600[dx] = g;
            if (g < 252) all_white = false;
        }
    } else if (ctx->src_dpi_x == 300) {
        /* Fast 2x horizontal linear-interpolated upscaling from 300 DPI -> 600 DPI */
        for (int dx = 0; dx < pw; dx++) {
            int sx2 = dx - pad_x;
            uint8_t g = 255;
            if (sx2 >= 0) {
                int sx = sx2 >> 1;
                if (sx < ctx->src_w) {
                    uint8_t g0 = src_gray[sx];
                    if ((sx2 & 1) && (sx + 1 < ctx->src_w)) {
                        uint8_t g1 = src_gray[sx + 1];
                        g = lut[(uint32_t)(g0 + g1 + 1) >> 1];
                    } else {
                        g = lut[g0];
                    }
                }
            }
            dst600[dx] = g;
            if (g < 252) all_white = false;
        }
    } else {
        /* Generic integer-ratio fallback (e.g. 150 / 200 / 400 / 1200 DPI) */
        const int dpi = ctx->src_dpi_x;
        for (int dx = 0; dx < pw; dx++) {
            int sx600 = dx - pad_x;
            uint8_t g = 255;
            if (sx600 >= 0) {
                int sx = (int)((int64_t)sx600 * dpi / 600);
                if (sx < ctx->src_w) {
                    g = lut[src_gray[sx]];
                }
            }
            dst600[dx] = g;
            if (g < 252) all_white = false;
        }
    }
    return all_white;
}

static void halftone_one_600_row(m1005_dither_ctx_t *ctx, int dst_y, const uint8_t *row600)
{
    const int pw = (int)ctx->paper->printable_w_600;
    uint8_t *out_row = ctx->dst_bitmap + (size_t)dst_y * ctx->paper->bpl_16;

    if (!row600) {
        /* Pure white line: flush error diffusion carry so stale errors don't bleed across gaps */
        memset(ctx->err_cur, 0, (size_t)(pw + 4) * sizeof(int16_t));
        return;
    }

    switch (ctx->mode) {
    case M1005_DITHER_THRESHOLD: {
        for (int x = 0; x < pw; x++) {
            if (row600[x] < 140) {
                out_row[x >> 3] |= (uint8_t)(0x80U >> (x & 7));
            }
        }
        break;
    }

    case M1005_DITHER_BAYER_8X8: {
        const uint8_t *bayer_row = k_laser_halftone_8x8[dst_y & 7];
        for (int x = 0; x < pw; x++) {
            uint8_t g = row600[x];
            if (g >= 252) continue;
            int darkness = (255 - (int)g) >> 2; /* 0..63 */
            if (darkness > (int)bayer_row[x & 7]) {
                out_row[x >> 3] |= (uint8_t)(0x80U >> (x & 7));
            }
        }
        break;
    }

    case M1005_DITHER_HYBRID:
    case M1005_DITHER_FLOYD_STEINBERG:
    default: {
        const bool hybrid = (ctx->mode == M1005_DITHER_HYBRID);
        int16_t *ec = ctx->err_cur + 2;
        int16_t *en = ctx->err_next + 2;
        memset(ctx->err_next, 0, (size_t)(pw + 4) * sizeof(int16_t));

        /* Serpentine scan direction eliminates diagonal worm artifacts */
        if ((dst_y & 1) == 0) {
            for (int x = 0; x < pw; x++) {
                int orig = row600[x];
                if (hybrid && orig >= 250) {
                    continue; /* Clean white margin / background */
                }
                if (hybrid && orig <= 26) {
                    out_row[x >> 3] |= (uint8_t)(0x80U >> (x & 7));
                    continue; /* Solid sharp black character stroke */
                }
                int val = orig + (ec[x] >> 4);
                if (val < 0) val = 0;
                if (val > 255) val = 255;
                int chosen = (val < 128) ? 0 : 255;
                if (chosen == 0) {
                    out_row[x >> 3] |= (uint8_t)(0x80U >> (x & 7));
                }
                int err = val - chosen;
                ec[x + 1] += (int16_t)(err * 7);
                en[x - 1] += (int16_t)(err * 3);
                en[x]     += (int16_t)(err * 5);
                en[x + 1] += (int16_t)(err * 1);
            }
        } else {
            for (int x = pw - 1; x >= 0; x--) {
                int orig = row600[x];
                if (hybrid && orig >= 250) {
                    continue;
                }
                if (hybrid && orig <= 26) {
                    out_row[x >> 3] |= (uint8_t)(0x80U >> (x & 7));
                    continue;
                }
                int val = orig + (ec[x] >> 4);
                if (val < 0) val = 0;
                if (val > 255) val = 255;
                int chosen = (val < 128) ? 0 : 255;
                if (chosen == 0) {
                    out_row[x >> 3] |= (uint8_t)(0x80U >> (x & 7));
                }
                int err = val - chosen;
                ec[x - 1] += (int16_t)(err * 7);
                en[x + 1] += (int16_t)(err * 3);
                en[x]     += (int16_t)(err * 5);
                en[x - 1] += (int16_t)(err * 1);
            }
        }

        int16_t *tmp = ctx->err_cur;
        ctx->err_cur = ctx->err_next;
        ctx->err_next = tmp;
        break;
    }
    }
}

void m1005_dither_line(m1005_dither_ctx_t *ctx, int src_y, const uint8_t *gray8_line)
{
    if (!ctx || !ctx->paper || !ctx->line600_buf) {
        return;
    }
    const int ph = (int)ctx->paper->printable_h_600;

    /* Map source row interval [src_y, src_y + 1) to 600 DPI destination rows [y0, y1) */
    int y0, y1;
    if (ctx->src_dpi_y == 600) {
        y0 = src_y + ctx->crop_or_pad_y;
        y1 = y0 + 1;
    } else if (ctx->src_dpi_y == 300) {
        y0 = (src_y * 2) + ctx->crop_or_pad_y;
        y1 = y0 + 2;
    } else {
        y0 = (int)((int64_t)src_y * 600 / ctx->src_dpi_y) + ctx->crop_or_pad_y;
        y1 = (int)((int64_t)(src_y + 1) * 600 / ctx->src_dpi_y) + ctx->crop_or_pad_y;
        if (y1 <= y0) y1 = y0 + 1;
    }

    if (y1 <= 0 || y0 >= ph) {
        return; /* Clipped in top/bottom unprintable margin */
    }
    if (y0 < 0) y0 = 0;
    if (y1 > ph) y1 = ph;

    const uint8_t *row_ptr = NULL;
    if (gray8_line != NULL) {
        bool all_white = resample_row_600(ctx, gray8_line, ctx->line600_buf);
        row_ptr = all_white ? NULL : ctx->line600_buf;
    }

    for (int dy = y0; dy < y1; dy++) {
        if (dy <= ctx->last_dst_y) {
            continue; /* Downscaling guard if src_dpi_y > 600 */
        }
        halftone_one_600_row(ctx, dy, row_ptr);
        ctx->last_dst_y = dy;
    }
}

void m1005_dither_end(m1005_dither_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
    free(ctx->line600_buf);
    free(ctx->err_cur);
    free(ctx->err_next);
    ctx->line600_buf = NULL;
    ctx->err_cur = NULL;
    ctx->err_next = NULL;
}
