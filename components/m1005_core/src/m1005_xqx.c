#include "m1005_xqx.h"
#include "jbig.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

/* XQX chunk types */
#define XQX_START_DOC           UINT32_C(1)
#define XQX_END_DOC             UINT32_C(2)
#define XQX_START_PAGE          UINT32_C(3)
#define XQX_END_PAGE            UINT32_C(4)
#define XQX_START_PLANE         UINT32_C(5)
#define XQX_END_PLANE           UINT32_C(6)
#define XQX_JBIG                UINT32_C(7)

/* XQX item identifiers */
#define XQXI_DMDUPLEX           UINT32_C(0x10000002)
#define XQXI_DMMEDIATYPE        UINT32_C(0x20000000)
#define XQXI_DMPAPER            UINT32_C(0x20000001)
#define XQXI_COPIES             UINT32_C(0x20000005)
#define XQXI_DMDEFAULTSOURCE    UINT32_C(0x20000006)
#define XQXI_RESOLUTION_X       UINT32_C(0x20000008)
#define XQXI_RESOLUTION_Y       UINT32_C(0x20000009)
#define XQXI_VIDEO_BPP          UINT32_C(0x2000000a)
#define XQXI_RASTER_X           UINT32_C(0x2000000d)
#define XQXI_RASTER_Y           UINT32_C(0x2000000e)
#define XQXI_VIDEO_X            UINT32_C(0x2000000f)
#define XQXI_VIDEO_Y            UINT32_C(0x20000010)
#define XQXI_ECONOMODE          UINT32_C(0x20000011)
#define XQXI_BIH                UINT32_C(0x40000002)
#define XQXI_END                UINT32_C(0x80000001)

#define XQX_PLANE_CHUNK_MAX     65536U

/*
 * Exact paper geometry table derived from OpenPrinting foo2xqx-wrapper @ 600x600 DPI
 * and physically validated on HP LaserJet M1005 MFP (03f0:3b17).
 */
static const m1005_paper_spec_t k_papers[M1005_PAPER_COUNT] = {
    [M1005_PAPER_A4] = {
        .id = M1005_PAPER_A4,
        .name = "A4",
        .pwg_keyword = "iso_a4_210x297mm",
        .dm_paper_code = 9,
        .width_100mm = 21000,
        .height_100mm = 29700,
        .full_w_600 = 4960,
        .full_h_600 = 7016,
        .margin_left_600 = 88,
        .margin_right_600 = 88,
        .margin_top_600 = 84,
        .margin_bottom_600 = 84,
        .printable_w_600 = 4784,
        .printable_h_600 = 6848,
        .raster_w_600 = 4864,
        .bpl_16 = 608,
    },
    [M1005_PAPER_LETTER] = {
        .id = M1005_PAPER_LETTER,
        .name = "Letter",
        .pwg_keyword = "na_letter_8.5x11in",
        .dm_paper_code = 1,
        .width_100mm = 21590,
        .height_100mm = 27940,
        .full_w_600 = 5100,
        .full_h_600 = 6600,
        .margin_left_600 = 88,
        .margin_right_600 = 88,
        .margin_top_600 = 84,
        .margin_bottom_600 = 84,
        .printable_w_600 = 4924,
        .printable_h_600 = 6432,
        .raster_w_600 = 4992,
        .bpl_16 = 624,
    },
    [M1005_PAPER_A5] = {
        .id = M1005_PAPER_A5,
        .name = "A5",
        .pwg_keyword = "iso_a5_148x210mm",
        .dm_paper_code = 11,
        .width_100mm = 14800,
        .height_100mm = 21000,
        .full_w_600 = 3496,
        .full_h_600 = 4960,
        .margin_left_600 = 96,
        .margin_right_600 = 96,
        .margin_top_600 = 96,
        .margin_bottom_600 = 96,
        .printable_w_600 = 3304,
        .printable_h_600 = 4768,
        .raster_w_600 = 3328,
        .bpl_16 = 416,
    },
    [M1005_PAPER_B5_JIS] = {
        .id = M1005_PAPER_B5_JIS,
        .name = "B5 (JIS)",
        .pwg_keyword = "jis_b5_182x257mm",
        .dm_paper_code = 13,
        .width_100mm = 18200,
        .height_100mm = 25700,
        .full_w_600 = 4299,
        .full_h_600 = 6070,
        .margin_left_600 = 96,
        .margin_right_600 = 96,
        .margin_top_600 = 96,
        .margin_bottom_600 = 96,
        .printable_w_600 = 4107,
        .printable_h_600 = 5878,
        .raster_w_600 = 4224,
        .bpl_16 = 528,
    },
    [M1005_PAPER_LEGAL] = {
        .id = M1005_PAPER_LEGAL,
        .name = "Legal",
        .pwg_keyword = "na_legal_8.5x14in",
        .dm_paper_code = 5,
        .width_100mm = 21590,
        .height_100mm = 35560,
        .full_w_600 = 5100,
        .full_h_600 = 8400,
        .margin_left_600 = 88,
        .margin_right_600 = 88,
        .margin_top_600 = 96,
        .margin_bottom_600 = 96,
        .printable_w_600 = 4924,
        .printable_h_600 = 8208,
        .raster_w_600 = 4992,
        .bpl_16 = 624,
    },
};

const m1005_paper_spec_t *m1005_get_paper_spec(m1005_paper_id_t id)
{
    if ((int)id < 0 || id >= M1005_PAPER_COUNT) {
        return &k_papers[M1005_PAPER_A4];
    }
    return &k_papers[id];
}

const m1005_paper_spec_t *m1005_find_paper_by_pwg(const char *pwg_keyword)
{
    if (!pwg_keyword || !pwg_keyword[0]) {
        return NULL;
    }
    for (int i = 0; i < M1005_PAPER_COUNT; i++) {
        if (strcmp(k_papers[i].pwg_keyword, pwg_keyword) == 0) {
            return &k_papers[i];
        }
    }
    return NULL;
}

const m1005_paper_spec_t *m1005_match_paper(int width_px, int height_px, int dpi)
{
    if (dpi <= 0 || width_px <= 0 || height_px <= 0) {
        return &k_papers[M1005_PAPER_A4];
    }
    long w_100mm = (long)width_px * 2540L / dpi;
    long h_100mm = (long)height_px * 2540L / dpi;
    int best = 0;
    long best_dist = LONG_MAX;
    for (int i = 0; i < M1005_PAPER_COUNT; i++) {
        long dw = labs(w_100mm - k_papers[i].width_100mm);
        long dh = labs(h_100mm - k_papers[i].height_100mm);
        long dist = dw + dh;
        if (dist < best_dist) {
            best_dist = dist;
            best = i;
        }
    }
    return &k_papers[best];
}

static void *xqx_alloc_buf(size_t size)
{
    void *p = NULL;
#ifdef ESP_PLATFORM
    p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
    if (!p) {
        p = malloc(size);
    }
    return p;
}

static int emit_bytes(m1005_xqx_encoder_t *enc, const void *data, size_t len)
{
    if (enc->write_err != 0 || len == 0) {
        return enc->write_err;
    }
    int rc = enc->write_cb(enc->write_ctx, (const uint8_t *)data, len);
    if (rc != 0) {
        enc->write_err = rc < 0 ? rc : -1;
        return enc->write_err;
    }
    enc->bytes_emitted += len;
    return 0;
}

static void put_be32(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)(v >> 24);
    out[1] = (uint8_t)(v >> 16);
    out[2] = (uint8_t)(v >> 8);
    out[3] = (uint8_t)v;
}

static int emit_chunk_header(m1005_xqx_encoder_t *enc, uint32_t type, uint32_t items_or_len)
{
    uint8_t hdr[8];
    put_be32(hdr, type);
    put_be32(hdr + 4, items_or_len);
    return emit_bytes(enc, hdr, sizeof(hdr));
}

static int emit_item_u32(m1005_xqx_encoder_t *enc, uint32_t item, uint32_t value)
{
    uint8_t rec[12];
    put_be32(rec, item);
    put_be32(rec + 4, 4U);
    put_be32(rec + 8, value);
    return emit_bytes(enc, rec, sizeof(rec));
}

static int emit_item_bytes(m1005_xqx_encoder_t *enc, uint32_t item, const uint8_t *buf, uint32_t len)
{
    uint8_t hdr[8];
    put_be32(hdr, item);
    put_be32(hdr + 4, len);
    if (emit_bytes(enc, hdr, sizeof(hdr)) != 0) {
        return enc->write_err;
    }
    return emit_bytes(enc, buf, len);
}

void m1005_xqx_init(m1005_xqx_encoder_t *enc,
                    m1005_xqx_write_fn write_cb,
                    void *write_ctx,
                    const m1005_xqx_job_params_t *params)
{
    memset(enc, 0, sizeof(*enc));
    enc->write_cb = write_cb;
    enc->write_ctx = write_ctx;
    if (params) {
        enc->params = *params;
    }
    if (enc->params.density < 1 || enc->params.density > 5) {
        enc->params.density = 3;
    }
    if (enc->params.copies < 1) {
        enc->params.copies = 1;
    }
    if (enc->params.media_type == 0) {
        enc->params.media_type = 1; /* DMMEDIA_PLAIN */
    }
    if (enc->params.media_source == 0) {
        enc->params.media_source = 7; /* DMBIN_AUTO */
    }
}

static void format_timestamp_14(const char *fixed, char out[15])
{
    if (fixed && strlen(fixed) == 14) {
        bool valid = true;
        for (int i = 0; i < 14; i++) {
            if (!isdigit((unsigned char)fixed[i])) {
                valid = false;
                break;
            }
        }
        if (valid) {
            memcpy(out, fixed, 15);
            return;
        }
    }
    time_t now = time(NULL);
    struct tm tm_parts;
    if (localtime_r(&now, &tm_parts) != NULL && tm_parts.tm_year >= 120 &&
        strftime(out, 15, "%Y%m%d%H%M%S", &tm_parts) == 14) {
        return;
    }
    memcpy(out, "20260101000000", 15);
}

int m1005_xqx_start_doc(m1005_xqx_encoder_t *enc)
{
    if (enc->doc_started) {
        return 0;
    }

    char datetime[15];
    format_timestamp_14(enc->params.fixed_timestamp, datetime);

    char pjl[384];
    int n = snprintf(pjl, sizeof(pjl),
                     "\033%%-12345X@PJL JOB\n"
                     "@PJL SET JAMRECOVERY=OFF\n"
                     "@PJL SET DENSITY=%d\n"
                     "@PJL SET ECONOMODE=%s\n"
                     "@PJL SET RET=MEDIUM\n"
                     "@PJL INFO STATUS\n"
                     "@PJL USTATUS DEVICE = ON\n"
                     "@PJL USTATUS JOB = ON\n"
                     "@PJL USTATUS PAGE = ON\n"
                     "@PJL USTATUS TIMED = 30\n"
                     "@PJL SET JOBATTR=\"JobAttr4=%s\"",
                     enc->params.density,
                     enc->params.economode ? "ON" : "OFF",
                     datetime);
    if (n <= 0 || (size_t)n >= sizeof(pjl)) {
        return -1;
    }

    /* Note: foo2xqx emits an explicit NUL byte (0x00) after JOBATTR, then UEL + ",XQX" */
    static const uint8_t nul_uel_magic[14] = {
        0x00, '\033', '%', '-', '1', '2', '3', '4', '5', 'X', ',', 'X', 'Q', 'X'
    };

    if (emit_bytes(enc, pjl, (size_t)n) != 0 ||
        emit_bytes(enc, nul_uel_magic, sizeof(nul_uel_magic)) != 0) {
        return enc->write_err;
    }

    emit_chunk_header(enc, XQX_START_DOC, 7);
    emit_item_u32(enc, 0x80000000U,   84);
    emit_item_u32(enc, 0x10000005U,   1);
    emit_item_u32(enc, 0x10000001U,   0);
    emit_item_u32(enc, XQXI_DMDUPLEX, 0);
    emit_item_u32(enc, 0x10000000U,   0);
    emit_item_u32(enc, 0x10000003U,   1);
    emit_item_u32(enc, XQXI_END,      0xdeadbeefU);

    if (enc->write_err == 0) {
        enc->doc_started = true;
    }
    return enc->write_err;
}

typedef struct {
    m1005_xqx_encoder_t *enc;
    const m1005_paper_spec_t *paper;
    uint8_t bih[20];
    bool have_bih;
    bool first_plane;
    uint8_t *chunk_buf;
    size_t chunk_len;
} xqx_jbig_stream_t;

static int flush_plane_chunk(xqx_jbig_stream_t *st)
{
    m1005_xqx_encoder_t *enc = st->enc;
    if (enc->write_err != 0 || st->chunk_len == 0) {
        return enc->write_err;
    }

    emit_chunk_header(enc, XQX_START_PLANE, 4);
    emit_item_u32(enc, 0x80000000U, st->first_plane ? 64U : 48U);
    emit_item_u32(enc, 0x40000000U, 0U);
    if (st->first_plane) {
        emit_item_bytes(enc, XQXI_BIH, st->bih, 20U);
    } else {
        emit_item_u32(enc, 0x40000003U, 1U);
    }
    emit_item_u32(enc, XQXI_END, 0xdeadbeefU);

    emit_chunk_header(enc, XQX_JBIG, (uint32_t)st->chunk_len);
    emit_bytes(enc, st->chunk_buf, st->chunk_len);
    emit_chunk_header(enc, XQX_END_PLANE, 0U);

    st->chunk_len = 0;
    st->first_plane = false;
    return enc->write_err;
}

static void jbig_data_out_cb(unsigned char *start, size_t len, void *cbarg)
{
    xqx_jbig_stream_t *st = (xqx_jbig_stream_t *)cbarg;
    m1005_xqx_encoder_t *enc = st->enc;
    if (enc->write_err != 0 || len == 0) {
        return;
    }

    if (!st->have_bih) {
        if (len != 20) {
            enc->write_err = -2;
            return;
        }
        memcpy(st->bih, start, 20);
        st->have_bih = true;
        st->first_plane = true;

        uint32_t w = ((uint32_t)st->bih[4] << 24) |
                     ((uint32_t)st->bih[5] << 16) |
                     ((uint32_t)st->bih[6] << 8)  |
                     (uint32_t)st->bih[7];
        uint32_t h = ((uint32_t)st->bih[8] << 24) |
                     ((uint32_t)st->bih[9] << 16) |
                     ((uint32_t)st->bih[10] << 8) |
                     (uint32_t)st->bih[11];

        /* Emit XQX_START_PAGE (15 items for simplex, 600x600 DPI Bpp=1) */
        emit_chunk_header(enc, XQX_START_PAGE, 15U);
        emit_item_u32(enc, 0x80000000U,          180U);
        emit_item_u32(enc, XQXI_COPIES,          enc->params.copies);
        emit_item_u32(enc, XQXI_DMDEFAULTSOURCE, enc->params.media_source);
        emit_item_u32(enc, XQXI_DMMEDIATYPE,     enc->params.media_type);
        emit_item_u32(enc, 0x20000007U,          1U);

        emit_item_u32(enc, XQXI_RESOLUTION_X,    600U);
        emit_item_u32(enc, XQXI_RESOLUTION_Y,    600U);
        emit_item_u32(enc, XQXI_RASTER_X,        w);
        emit_item_u32(enc, XQXI_RASTER_Y,        h);
        emit_item_u32(enc, XQXI_VIDEO_BPP,       1U);

        emit_item_u32(enc, XQXI_VIDEO_X,         st->paper->printable_w_600);
        emit_item_u32(enc, XQXI_VIDEO_Y,         h);
        emit_item_u32(enc, XQXI_ECONOMODE,       enc->params.economode ? 1U : 0U);
        emit_item_u32(enc, XQXI_DMPAPER,         st->paper->dm_paper_code);
        emit_item_u32(enc, XQXI_END,             0xdeadbeefU);
        return;
    }

    while (len > 0 && enc->write_err == 0) {
        size_t space = XQX_PLANE_CHUNK_MAX - st->chunk_len;
        size_t take = len < space ? len : space;
        memcpy(st->chunk_buf + st->chunk_len, start, take);
        st->chunk_len += take;
        start += take;
        len -= take;

        if (st->chunk_len == XQX_PLANE_CHUNK_MAX) {
            flush_plane_chunk(st);
        }
    }
}

int m1005_xqx_encode_page(m1005_xqx_encoder_t *enc,
                          const m1005_paper_spec_t *paper,
                          uint8_t *bitmap_1bit)
{
    if (!enc || !paper || !bitmap_1bit) {
        return -1;
    }
    if (!enc->doc_started && m1005_xqx_start_doc(enc) != 0) {
        return enc->write_err;
    }

    uint8_t *chunk_buf = (uint8_t *)xqx_alloc_buf(XQX_PLANE_CHUNK_MAX);
    if (!chunk_buf) {
        return -3;
    }

    xqx_jbig_stream_t st = {
        .enc = enc,
        .paper = paper,
        .have_bih = false,
        .first_plane = true,
        .chunk_buf = chunk_buf,
        .chunk_len = 0,
    };

    unsigned char *bitmaps[1] = { bitmap_1bit };
    struct jbg_enc_state se;
    jbg_enc_init(&se,
                 paper->raster_w_600,
                 paper->printable_h_600,
                 1,
                 bitmaps,
                 jbig_data_out_cb,
                 &st);
    jbg_enc_options(&se,
                    JBG_ILEAVE | JBG_SMID,
                    JBG_DELAY_AT | JBG_LRLTWO | JBG_TPDON | JBG_TPBON | JBG_DPON,
                    128,
                    0,
                    0);
    jbg_enc_out(&se);
    jbg_enc_free(&se);

    if (enc->write_err == 0 && st.chunk_len > 0) {
        flush_plane_chunk(&st);
    }
    if (enc->write_err == 0) {
        emit_chunk_header(enc, XQX_END_PAGE, 0U);
    }
    if (enc->write_err == 0) {
        enc->pages_encoded++;
    }

    free(chunk_buf);
    return enc->write_err;
}

int m1005_xqx_end_doc(m1005_xqx_encoder_t *enc)
{
    if (!enc || !enc->doc_started) {
        return 0;
    }
    emit_chunk_header(enc, XQX_END_DOC, 0U);
    static const char eoj[] = "\033%-12345X@PJL EOJ\n\033%-12345X";
    emit_bytes(enc, eoj, sizeof(eoj) - 1);
    enc->doc_started = false;
    return enc->write_err;
}
