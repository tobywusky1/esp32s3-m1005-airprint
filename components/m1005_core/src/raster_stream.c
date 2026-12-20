#include "raster_stream.h"

#include <stdlib.h>
#include <string.h>

#define PWG_PAGE_HEADER_SIZE 1796U
#define STREAM_READ_BUF_SIZE 8192U

typedef struct {
    raster_read_fn read_fn;
    void *read_ctx;
    uint8_t buf[STREAM_READ_BUF_SIZE];
    size_t pos;
    size_t len;
    bool eof;
} stream_reader_t;

/* Returns 0 on exact read, 1 on clean EOF before first byte, -1 on error/truncation */
static int reader_read_exact(stream_reader_t *r, uint8_t *out, size_t n)
{
    size_t got = 0;
    while (got < n) {
        if (r->pos == r->len) {
            if (r->eof) {
                return got == 0 ? 1 : -1;
            }
            int k = r->read_fn(r->read_ctx, r->buf, sizeof(r->buf));
            if (k < 0) {
                return -1;
            }
            if (k == 0) {
                r->eof = true;
                continue;
            }
            r->pos = 0;
            r->len = (size_t)k;
        }
        size_t avail = r->len - r->pos;
        size_t take = (avail < (n - got)) ? avail : (n - got);
        memcpy(out + got, r->buf + r->pos, take);
        r->pos += take;
        got += take;
    }
    return 0;
}

static inline uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

/*
 * Convert raw unpacked scanline into normalized 8-bit luminance (0 = black, 255 = white).
 * Returns true if the entire scanline is pure white (all 255).
 */
static bool normalize_to_gray8(const raster_page_info_t *pg,
                               const uint8_t *raw_line,
                               uint8_t *gray_out,
                               bool black_is_one)
{
    const int w = pg->width;
    bool all_white = true;

    if (pg->bits_per_pixel == 8) {
        if (!black_is_one) {
            for (int x = 0; x < w; x++) {
                uint8_t g = raw_line[x];
                gray_out[x] = g;
                if (g != 0xFF) all_white = false;
            }
        } else {
            /* Device-K 8-bit: 0 = white, 255 = black -> invert */
            for (int x = 0; x < w; x++) {
                uint8_t g = (uint8_t)(255U - raw_line[x]);
                gray_out[x] = g;
                if (g != 0xFF) all_white = false;
            }
        }
    } else if (pg->bits_per_pixel == 24) {
        /* sRGB / RGB 24-bit -> ITU-R BT.601 luminance */
        for (int x = 0; x < w; x++) {
            uint32_t r = raw_line[x * 3 + 0];
            uint32_t g = raw_line[x * 3 + 1];
            uint32_t b = raw_line[x * 3 + 2];
            uint8_t lum = (uint8_t)((77U * r + 150U * g + 29U * b + 128U) >> 8);
            gray_out[x] = lum;
            if (lum != 0xFF) all_white = false;
        }
    } else if (pg->bits_per_pixel == 32) {
        /* CMYK (PWG cspace 6 or URF cspace 2) or RGBA */
        bool is_cmyk = (pg->format == RASTER_FMT_PWG && pg->color_space == 6) ||
                       (pg->format == RASTER_FMT_URF && pg->color_space == 2);
        for (int x = 0; x < w; x++) {
            uint8_t lum;
            if (is_cmyk) {
                uint32_t c = raw_line[x * 4 + 0];
                uint32_t m = raw_line[x * 4 + 1];
                uint32_t y = raw_line[x * 4 + 2];
                uint32_t k = raw_line[x * 4 + 3];
                uint32_t ink = ((77U * c + 150U * m + 29U * y) >> 8) + k;
                if (ink > 255U) ink = 255U;
                lum = (uint8_t)(255U - ink);
            } else {
                uint32_t r = raw_line[x * 4 + 0];
                uint32_t g = raw_line[x * 4 + 1];
                uint32_t b = raw_line[x * 4 + 2];
                lum = (uint8_t)((77U * r + 150U * g + 29U * b + 128U) >> 8);
            }
            gray_out[x] = lum;
            if (lum != 0xFF) all_white = false;
        }
    } else if (pg->bits_per_pixel == 1) {
        /* 1-bit packed bitmap (8 pixels per byte, MSB first) */
        for (int x = 0; x < w; x++) {
            uint8_t bit = (raw_line[x >> 3] >> (7 - (x & 7))) & 1U;
            uint8_t g = black_is_one ? (bit ? 0x00 : 0xFF) : (bit ? 0xFF : 0x00);
            gray_out[x] = g;
            if (g != 0xFF) all_white = false;
        }
    }
    return all_white;
}

static int decode_packbits_page(stream_reader_t *r,
                                const raster_page_info_t *pg,
                                const raster_callbacks_t *cb,
                                void *user_ctx)
{
    /*
     * Both URF and PWG-Raster use the same PackBits scanline stream:
     *   - 1 byte `line_repeat`: decoded scanline repeats `line_repeat + 1` times
     *   - PackBits units until `line_bytes` filled:
     *       n == 128 (0x80): fill remainder of scanline with white
     *       n <  128       : repeat next `unit_bytes` pixel (n + 1) times
     *       n >  128       : copy (257 - n) literal `unit_bytes` pixels
     */
    const bool black_is_one = (pg->format == RASTER_FMT_PWG &&
                               (pg->color_space == 3 /* Black/K */ || pg->color_space == 6 /* CMYK */));
    const uint8_t white_byte = black_is_one ? 0x00 : 0xFF;
    const size_t unit_bytes = (pg->bits_per_pixel == 1) ? 1U : (size_t)(pg->bits_per_pixel / 8);
    const size_t line_bytes = (pg->bits_per_pixel == 1)
                                  ? (size_t)((pg->width + 7) / 8)
                                  : (size_t)pg->width * unit_bytes;

    uint8_t *raw_line = (uint8_t *)malloc(line_bytes);
    uint8_t *gray_line = (pg->bits_per_pixel == 8 && !black_is_one) ? NULL : (uint8_t *)malloc((size_t)pg->width);
    if (!raw_line || ((pg->bits_per_pixel != 8 || black_is_one) && !gray_line)) {
        free(raw_line);
        free(gray_line);
        return RASTER_ERR_NOMEM;
    }

    int rc = 0;
    if (cb->on_page_begin) {
        rc = cb->on_page_begin(user_ctx, pg);
        if (rc != 0) {
            free(raw_line);
            free(gray_line);
            return RASTER_ERR_ABORTED;
        }
    }

    int y = 0;
    while (y < pg->height) {
        uint8_t line_rep = 0;
        if (reader_read_exact(r, &line_rep, 1) != 0) {
            rc = RASTER_ERR_IO;
            break;
        }

        size_t x = 0;
        bool raw_all_white = true;
        while (x < line_bytes) {
            uint8_t n = 0;
            if (reader_read_exact(r, &n, 1) != 0) {
                rc = RASTER_ERR_IO;
                break;
            }
            if (n == 128) {
                memset(raw_line + x, white_byte, line_bytes - x);
                x = line_bytes;
            } else if (n < 128) {
                size_t count = (size_t)n + 1U;
                size_t span = count * unit_bytes;
                if (x + span > line_bytes) {
                    rc = RASTER_ERR_FORMAT;
                    break;
                }
                uint8_t px[4] = {0};
                if (reader_read_exact(r, px, unit_bytes) != 0) {
                    rc = RASTER_ERR_IO;
                    break;
                }
                if (unit_bytes == 1) {
                    memset(raw_line + x, px[0], count);
                    if (px[0] != white_byte) raw_all_white = false;
                } else {
                    for (size_t k = 0; k < count; k++) {
                        memcpy(raw_line + x + k * unit_bytes, px, unit_bytes);
                    }
                    for (size_t b = 0; b < unit_bytes; b++) {
                        if (px[b] != white_byte) raw_all_white = false;
                    }
                }
                x += span;
            } else {
                size_t count = (size_t)(257U - n);
                size_t span = count * unit_bytes;
                if (x + span > line_bytes) {
                    rc = RASTER_ERR_FORMAT;
                    break;
                }
                if (reader_read_exact(r, raw_line + x, span) != 0) {
                    rc = RASTER_ERR_IO;
                    break;
                }
                for (size_t b = 0; b < span; b++) {
                    if (raw_line[x + b] != white_byte) {
                        raw_all_white = false;
                        break;
                    }
                }
                x += span;
            }
        }
        if (rc != 0) {
            break;
        }

        const uint8_t *out_ptr = NULL;
        if (!raw_all_white) {
            if (!gray_line) {
                /* Fast path: 8-bit W8 / sgray_8 already has 0=black, 255=white */
                out_ptr = raw_line;
            } else {
                bool norm_white = normalize_to_gray8(pg, raw_line, gray_line, black_is_one);
                out_ptr = norm_white ? NULL : gray_line;
            }
        }

        int repeats = (int)line_rep + 1;
        for (int k = 0; k < repeats && y < pg->height; k++, y++) {
            if (cb->on_scanline) {
                if (cb->on_scanline(user_ctx, y, out_ptr) != 0) {
                    rc = RASTER_ERR_ABORTED;
                    break;
                }
            }
        }
        if (rc != 0) {
            break;
        }
    }

    if (rc == 0 && cb->on_page_end) {
        if (cb->on_page_end(user_ctx, pg) != 0) {
            rc = RASTER_ERR_ABORTED;
        }
    }

    free(raw_line);
    free(gray_line);
    return rc;
}

int raster_stream_decode(raster_read_fn read_fn,
                         void *read_ctx,
                         const raster_callbacks_t *cb,
                         void *user_ctx)
{
    if (!read_fn || !cb) {
        return RASTER_ERR_FORMAT;
    }

    stream_reader_t *r = (stream_reader_t *)calloc(1, sizeof(*r));
    if (!r) {
        return RASTER_ERR_NOMEM;
    }
    r->read_fn = read_fn;
    r->read_ctx = read_ctx;

    int rc = 0;
    int pages = 0;
    uint8_t magic[4];

    if (reader_read_exact(r, magic, 4) != 0) {
        free(r);
        return RASTER_ERR_FORMAT;
    }

    if (memcmp(magic, "UNIR", 4) == 0) {
        /* Apple URF: "UNIRAST\0" + uint32_t page_count + [32-byte page header + PackBits data]* */
        uint8_t rest[8];
        if (reader_read_exact(r, rest, 8) != 0 || memcmp(rest, "AST\0", 4) != 0) {
            free(r);
            return RASTER_ERR_FORMAT;
        }
        uint32_t total_pages = get_be32(rest + 4);
        uint8_t ph[32];
        for (;;) {
            int e = reader_read_exact(r, ph, sizeof(ph));
            if (e == 1) break; /* Clean EOF */
            if (e != 0) {
                rc = RASTER_ERR_IO;
                break;
            }
            int bpp = ph[0];
            int cspace = ph[1];
            int width = (int)get_be32(ph + 12);
            int height = (int)get_be32(ph + 16);
            int dpi = (int)get_be32(ph + 20);

            if ((bpp != 8 && bpp != 24 && bpp != 32) ||
                width <= 0 || height <= 0 || width > 20000 || height > 30000 ||
                dpi <= 0 || dpi > 2400) {
                rc = (bpp != 8 && bpp != 24 && bpp != 32) ? RASTER_ERR_UNSUPPORTED : RASTER_ERR_FORMAT;
                break;
            }

            raster_page_info_t pg = {
                .format = RASTER_FMT_URF,
                .page_index = pages + 1,
                .total_pages_hint = total_pages,
                .width = width,
                .height = height,
                .dpi_x = dpi,
                .dpi_y = dpi,
                .bits_per_pixel = bpp,
                .color_space = cspace,
                .copies_hint = 1,
            };
            rc = decode_packbits_page(r, &pg, cb, user_ctx);
            if (rc != 0) break;
            pages++;
            if (total_pages > 0 && (uint32_t)pages >= total_pages) {
                break;
            }
        }
    } else if (memcmp(magic, "RaS2", 4) == 0) {
        /* PWG Raster (PWG 5102.4): "RaS2" + [1796-byte page header + PackBits data]* */
        uint8_t *ph = (uint8_t *)malloc(PWG_PAGE_HEADER_SIZE);
        if (!ph) {
            free(r);
            return RASTER_ERR_NOMEM;
        }
        for (;;) {
            int e = reader_read_exact(r, ph, PWG_PAGE_HEADER_SIZE);
            if (e == 1) break; /* Clean EOF */
            if (e != 0) {
                rc = RASTER_ERR_IO;
                break;
            }
            uint32_t xres   = get_be32(ph + 276);
            uint32_t yres   = get_be32(ph + 280);
            uint32_t copies = get_be32(ph + 332);
            int width       = (int)get_be32(ph + 372);
            int height      = (int)get_be32(ph + 376);
            int bpp         = (int)get_be32(ph + 388);
            int cspace      = (int)get_be32(ph + 400);

            if ((bpp != 1 && bpp != 8 && bpp != 24 && bpp != 32) ||
                width <= 0 || height <= 0 || width > 20000 || height > 30000 ||
                xres == 0 || yres == 0 || xres > 2400 || yres > 2400) {
                rc = (bpp != 1 && bpp != 8 && bpp != 24 && bpp != 32) ? RASTER_ERR_UNSUPPORTED : RASTER_ERR_FORMAT;
                break;
            }

            raster_page_info_t pg = {
                .format = RASTER_FMT_PWG,
                .page_index = pages + 1,
                .total_pages_hint = 0,
                .width = width,
                .height = height,
                .dpi_x = (int)xres,
                .dpi_y = (int)yres,
                .bits_per_pixel = bpp,
                .color_space = cspace,
                .copies_hint = copies > 0 ? copies : 1,
            };
            rc = decode_packbits_page(r, &pg, cb, user_ctx);
            if (rc != 0) break;
            pages++;
        }
        free(ph);
    } else {
        rc = RASTER_ERR_FORMAT;
    }

    free(r);
    if (rc != 0) {
        return rc;
    }
    return pages > 0 ? pages : RASTER_ERR_FORMAT;
}

const char *raster_stream_strerror(int err)
{
    switch (err) {
    case RASTER_OK:              return "OK";
    case RASTER_ERR_IO:          return "I/O error or truncated raster stream";
    case RASTER_ERR_FORMAT:      return "Invalid URF or PWG-Raster stream header";
    case RASTER_ERR_UNSUPPORTED: return "Unsupported raster bit depth or resolution";
    case RASTER_ERR_NOMEM:       return "Out of memory during raster decoding";
    case RASTER_ERR_ABORTED:     return "Print job aborted";
    default:                     return err > 0 ? "OK" : "Unknown raster error";
    }
}
