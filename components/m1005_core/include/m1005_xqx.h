#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * HP LaserJet M1005 MFP (USB VID:PID 03f0:3b17) native XQX Stream encoder.
 *
 * Key validated hardware rules for HP LaserJet M1005 MFP:
 *  - Native engine resolution is strictly 600 x 600 DPI (Bpp = 1).
 *  - No .dl RAM firmware upload is required (firmware lives in printer ROM).
 *  - Printable area is clipped by model margins (e.g. A4: 4960x7016 -> 4784x6848),
 *    while JBIG1 RASTER_X is padded up to a 128-pixel (16-byte) boundary (4864 px = 608 B/line)
 *    and VIDEO_X carries the unpadded printable width (4784 px).
 *  - JBIG1 BID payload is framed in <= 65536-byte XQX_JBIG plane segments.
 */

typedef enum {
    M1005_PAPER_A4 = 0,     /* DMPAPER_A4 (9):     210 x 297 mm */
    M1005_PAPER_LETTER,     /* DMPAPER_LETTER (1): 8.5 x 11 in  */
    M1005_PAPER_A5,         /* DMPAPER_A5 (11):    148 x 210 mm */
    M1005_PAPER_B5_JIS,     /* DMPAPER_B5 (13):    182 x 257 mm */
    M1005_PAPER_LEGAL,      /* DMPAPER_LEGAL (5):  8.5 x 14 in  */
    M1005_PAPER_COUNT
} m1005_paper_id_t;

typedef struct {
    m1005_paper_id_t id;
    const char *name;           /* Human-readable name, e.g. "A4" */
    const char *pwg_keyword;    /* Standard PWG media keyword */
    uint32_t dm_paper_code;     /* XQXI_DMPAPER Win32 DMPAPER_* code */
    int width_100mm;            /* PWG width in 1/100 mm (e.g. 21000) */
    int height_100mm;           /* PWG height in 1/100 mm (e.g. 29700) */
    uint32_t full_w_600;        /* Full page width at 600 DPI */
    uint32_t full_h_600;        /* Full page height at 600 DPI */
    uint32_t margin_left_600;   /* Left unprintable margin in 600 DPI px (multiple of 8) */
    uint32_t margin_right_600;  /* Right unprintable margin in 600 DPI px */
    uint32_t margin_top_600;    /* Top unprintable margin in 600 DPI px */
    uint32_t margin_bottom_600; /* Bottom unprintable margin in 600 DPI px */
    uint32_t printable_w_600;   /* VIDEO_X = full_w - left - right */
    uint32_t printable_h_600;   /* VIDEO_Y = RASTER_Y = full_h - top - bottom */
    uint32_t raster_w_600;      /* RASTER_X = (printable_w + 127) & ~127 */
    uint32_t bpl_16;            /* Bytes per 1-bit row = raster_w_600 / 8 (multiple of 16) */
} m1005_paper_spec_t;

/* Streaming output callback: returns 0 on success, < 0 on abort/error. */
typedef int (*m1005_xqx_write_fn)(void *ctx, const uint8_t *data, size_t len);

typedef struct {
    int density;                /* Toner density 1..5 (default 3) */
    bool economode;             /* HP EconoMode toner saving */
    uint32_t copies;            /* Printer-side copies >= 1 (default 1) */
    uint32_t media_type;        /* DMMEDIA_PLAIN = 1 */
    uint32_t media_source;      /* DMBIN_AUTO = 7 */
    const char *fixed_timestamp;/* Optional 14-digit "YYYYMMDDHHMMSS" for deterministic tests, else NULL */
} m1005_xqx_job_params_t;

typedef struct {
    m1005_xqx_write_fn write_cb;
    void *write_ctx;
    m1005_xqx_job_params_t params;
    bool doc_started;
    int pages_encoded;
    size_t bytes_emitted;
    int write_err;
} m1005_xqx_encoder_t;

/** Look up paper geometry specification by enum id (defaults to A4 if out of range). */
const m1005_paper_spec_t *m1005_get_paper_spec(m1005_paper_id_t id);

/** Auto-match best paper spec from incoming raster page height/width and DPI. */
const m1005_paper_spec_t *m1005_match_paper(int width_px, int height_px, int dpi);

/** Match paper spec from an IPP media keyword (e.g. "iso_a4_210x297mm"), or NULL if unknown. */
const m1005_paper_spec_t *m1005_find_paper_by_pwg(const char *pwg_keyword);

/** Initialize XQX document encoder state (does not emit bytes until start_doc). */
void m1005_xqx_init(m1005_xqx_encoder_t *enc,
                    m1005_xqx_write_fn write_cb,
                    void *write_ctx,
                    const m1005_xqx_job_params_t *params);

/** Emit PJL preamble + ",XQX" magic + XQX_START_DOC record. Returns 0 on success. */
int m1005_xqx_start_doc(m1005_xqx_encoder_t *enc);

/**
 * Compress one 600 DPI 1-bit monochrome printable-area bitmap via JBIG1 and emit
 * XQX_START_PAGE + 64KB-chunked (XQX_START_PLANE / XQX_JBIG / XQX_END_PLANE) + XQX_END_PAGE.
 *
 * @param bitmap_1bit  Buffer of size `paper->bpl_16 * paper->printable_h_600` bytes.
 *                     Bit 7 is leftmost pixel; 1 = black toner, 0 = white paper.
 *                     Padding bits beyond `paper->printable_w_600` in each row MUST be 0.
 */
int m1005_xqx_encode_page(m1005_xqx_encoder_t *enc,
                          const m1005_paper_spec_t *paper,
                          uint8_t *bitmap_1bit);

/** Emit XQX_END_DOC + PJL EOJ trailer. Returns 0 on success. */
int m1005_xqx_end_doc(m1005_xqx_encoder_t *enc);

#ifdef __cplusplus
}
#endif
