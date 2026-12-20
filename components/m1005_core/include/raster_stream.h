#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RASTER_FMT_UNKNOWN = 0,
    RASTER_FMT_URF = 1,         /* Apple AirPrint UNIRAST ("image/urf") */
    RASTER_FMT_PWG = 2,         /* IPP Everywhere / Android Mopria ("image/pwg-raster", "RaS2") */
} raster_format_t;

enum {
    RASTER_OK = 0,
    RASTER_ERR_IO = -1,
    RASTER_ERR_FORMAT = -2,
    RASTER_ERR_UNSUPPORTED = -3,
    RASTER_ERR_NOMEM = -4,
    RASTER_ERR_ABORTED = -5,
};

typedef struct {
    raster_format_t format;
    int page_index;             /* 1-based page number */
    uint32_t total_pages_hint;  /* From URF header if known, else 0 */
    int width;
    int height;
    int dpi_x;
    int dpi_y;
    int bits_per_pixel;         /* 1, 8, 24, or 32 in source stream */
    int color_space;            /* Source color space */
    uint32_t copies_hint;       /* From PWG NumCopies if > 0, else 1 */
} raster_page_info_t;

/** Stream read callback: returns >0 bytes read, 0 on EOF, <0 on error. */
typedef int (*raster_read_fn)(void *ctx, uint8_t *buf, size_t max_len);

typedef struct {
    int (*on_page_begin)(void *user, const raster_page_info_t *info);
    /**
     * Called for each scanline y in [0, info->height - 1].
     * @param gray8_line  Normalized 8-bit grayscale pixels (0 = black, 255 = white) of length `info->width`,
     *                    OR `NULL` when the entire scanline is pure white (fast-skip optimization!).
     */
    int (*on_scanline)(void *user, int y, const uint8_t *gray8_line);
    int (*on_page_end)(void *user, const raster_page_info_t *info);
} raster_callbacks_t;

/**
 * Stream-decode a multi-page Apple URF or PWG-Raster document.
 * Returns number of decoded pages (>= 1) on success, or negative RASTER_ERR_* on error.
 */
int raster_stream_decode(raster_read_fn read_fn,
                         void *read_ctx,
                         const raster_callbacks_t *cb,
                         void *user_ctx);

const char *raster_stream_strerror(int err);

#ifdef __cplusplus
}
#endif
