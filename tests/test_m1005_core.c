#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dither.h"
#include "ipp_codec.h"
#include "jbig.h"
#include "m1005_xqx.h"
#include "raster_stream.h"
#include "test_page.h"

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} mem_buf_t;

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
    size_t max_chunk;
} mem_reader_t;

static int buf_write_cb(void *ctx, const uint8_t *data, size_t len)
{
    mem_buf_t *b = (mem_buf_t *)ctx;
    if (b->len + len > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 65536;
        while (ncap < b->len + len) ncap *= 2;
        uint8_t *nb = (uint8_t *)realloc(b->data, ncap);
        if (!nb) return -1;
        b->data = nb;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

static int mem_read_cb(void *ctx, uint8_t *out, size_t max_len)
{
    mem_reader_t *r = (mem_reader_t *)ctx;
    if (r->pos >= r->len) return 0;
    size_t avail = r->len - r->pos;
    size_t take = avail < max_len ? avail : max_len;
    if (r->max_chunk > 0 && take > r->max_chunk) take = r->max_chunk;
    memcpy(out, r->data + r->pos, take);
    r->pos += take;
    return (int)take;
}

static int mem_read_exact_cb(void *ctx, uint8_t *out, size_t len)
{
    mem_reader_t *r = (mem_reader_t *)ctx;
    if (r->pos + len > r->len) return -1;
    memcpy(out, r->data + r->pos, len);
    r->pos += len;
    return 0;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Helper to build a synthetic Apple URF (image/urf) document */
static void build_synthetic_urf(mem_buf_t *out, int width, int height, int dpi, int bpp)
{
    buf_write_cb(out, (const uint8_t *)"UNIRAST\0", 8);
    uint8_t np[4];
    put_be32(np, 1);
    buf_write_cb(out, np, 4);

    uint8_t ph[32] = {0};
    ph[0] = (uint8_t)bpp;
    ph[1] = (bpp == 8) ? 0 : 1;
    put_be32(ph + 12, (uint32_t)width);
    put_be32(ph + 16, (uint32_t)height);
    put_be32(ph + 20, (uint32_t)dpi);
    buf_write_cb(out, ph, sizeof(ph));

    int unit = bpp / 8;
    int y = 0;
    while (y < height) {
        if (y < 100 || y >= height - 100) {
            /* Repeat pure white scanline up to 100 lines at once */
            int rem = (y < 100) ? (100 - y) : (height - y);
            if (rem > 256) rem = 256;
            uint8_t white_pkt[2] = { (uint8_t)(rem - 1), 0x80 };
            buf_write_cb(out, white_pkt, 2);
            y += rem;
        } else {
            /* Patterned grayscale / RGB scanline using PackBits runs + fill-white */
            uint8_t rep = 0;
            buf_write_cb(out, &rep, 1);
            int x = 0;
            while (x + 64 <= width - 128) {
                uint8_t hdr = 63; /* repeat 64 pixels */
                buf_write_cb(out, &hdr, 1);
                uint8_t g = (uint8_t)(((x + y) * 3) & 0xFF);
                uint8_t px[3] = { g, (uint8_t)(255 - g), g };
                buf_write_cb(out, px, (size_t)unit);
                x += 64;
            }
            uint8_t eol_white = 0x80;
            buf_write_cb(out, &eol_white, 1);
            y++;
        }
    }
}

/* Helper to build a synthetic Android Mopria PWG-Raster (RaS2) document */
static void build_synthetic_pwg(mem_buf_t *out, int width, int height, int dpi)
{
    buf_write_cb(out, (const uint8_t *)"RaS2", 4);
    uint8_t *ph = (uint8_t *)calloc(1, 1796);
    assert(ph != NULL);
    memcpy(ph, "PwgRaster", 9);
    put_be32(ph + 276, (uint32_t)dpi);    /* HWResolution X */
    put_be32(ph + 280, (uint32_t)dpi);    /* HWResolution Y */
    put_be32(ph + 332, 1);                /* NumCopies */
    put_be32(ph + 372, (uint32_t)width);  /* Width */
    put_be32(ph + 376, (uint32_t)height); /* Height */
    put_be32(ph + 388, 8);                /* BitsPerPixel = 8 */
    put_be32(ph + 400, 18);               /* ColorSpace = 18 (sgray_8) */
    buf_write_cb(out, ph, 1796);
    free(ph);

    int y = 0;
    while (y < height) {
        int rem = height - y;
        if (y % 400 == 200) {
            /* Solid black bar 16 lines tall */
            int bar = rem < 16 ? rem : 16;
            uint8_t rep = (uint8_t)(bar - 1);
            buf_write_cb(out, &rep, 1);
            int x = 0;
            while (x < width) {
                int run = (width - x) < 128 ? (width - x) : 128;
                uint8_t pkt[2] = { (uint8_t)(run - 1), 0x00 /* black */ };
                buf_write_cb(out, pkt, 2);
                x += run;
            }
            y += bar;
        } else {
            int skip = rem < 200 ? rem : 200;
            uint8_t pkt[2] = { (uint8_t)(skip - 1), 0x80 /* white */ };
            buf_write_cb(out, pkt, 2);
            y += skip;
        }
    }
}

typedef struct {
    m1005_dither_ctx_t dither;
    m1005_xqx_encoder_t xqx;
    const m1005_paper_spec_t *paper;
    uint8_t *bm;
    int non_white_lines;
} pipe_test_ctx_t;

static int test_on_page_begin(void *user, const raster_page_info_t *pg)
{
    pipe_test_ctx_t *t = (pipe_test_ctx_t *)user;
    t->paper = m1005_match_paper(pg->width, pg->height, pg->dpi_x);
    assert(t->paper->id == M1005_PAPER_A4);
    t->bm = (uint8_t *)malloc((size_t)t->paper->bpl_16 * t->paper->printable_h_600);
    assert(t->bm != NULL);
    int rc = m1005_dither_begin(&t->dither, t->paper, t->bm,
                                pg->width, pg->height, pg->dpi_x, pg->dpi_y,
                                M1005_DITHER_HYBRID, 5);
    assert(rc == 0);
    return 0;
}

static int test_on_scanline(void *user, int y, const uint8_t *gray8_line)
{
    pipe_test_ctx_t *t = (pipe_test_ctx_t *)user;
    if (gray8_line) t->non_white_lines++;
    m1005_dither_line(&t->dither, y, gray8_line);
    return 0;
}

static int test_on_page_end(void *user, const raster_page_info_t *pg)
{
    (void)pg;
    pipe_test_ctx_t *t = (pipe_test_ctx_t *)user;
    m1005_dither_end(&t->dither);
    int rc = m1005_xqx_encode_page(&t->xqx, t->paper, t->bm);
    free(t->bm);
    t->bm = NULL;
    return rc;
}

static void test_ipp_codec_roundtrip(void)
{
    /* Build an IPP 2.0 Print-Job request containing a nested media-col collection */
    ipp_resp_t req_wire;
    ipp_resp_init(&req_wire);
    ipp_resp_header(&req_wire, 2, 0, IPP_OP_PRINT_JOB, 42);
    ipp_resp_group(&req_wire, IPP_TAG_OPERATION);
    ipp_resp_str(&req_wire, IPP_TAG_CHARSET, "attributes-charset", "utf-8");
    ipp_resp_str(&req_wire, IPP_TAG_LANGUAGE, "attributes-natural-language", "en");
    ipp_resp_str(&req_wire, IPP_TAG_URI, "printer-uri", "ipp://hp-m1005.local:631/ipp/print");
    ipp_resp_str(&req_wire, IPP_TAG_NAME, "job-name", "WeChat Invoice.pdf");
    ipp_resp_str(&req_wire, IPP_TAG_MIMETYPE, "document-format", "image/urf");

    ipp_resp_group(&req_wire, IPP_TAG_JOB);
    ipp_resp_coll_begin(&req_wire, "media-col");
    ipp_resp_member(&req_wire, "media-size");
    ipp_resp_coll_begin(&req_wire, NULL);
    ipp_resp_member(&req_wire, "x-dimension");
    ipp_resp_int(&req_wire, IPP_TAG_INTEGER, NULL, 14800); /* A5 width */
    ipp_resp_member(&req_wire, "y-dimension");
    ipp_resp_int(&req_wire, IPP_TAG_INTEGER, NULL, 21000); /* A5 height */
    ipp_resp_coll_end(&req_wire);
    ipp_resp_coll_end(&req_wire);
    ipp_resp_end(&req_wire);
    assert(!req_wire.oom);

    mem_reader_t r = { .data = req_wire.buf, .len = req_wire.len, .pos = 0, .max_chunk = 0 };
    ipp_req_t parsed;
    int rc = ipp_req_read(&parsed, mem_read_exact_cb, &r);
    assert(rc == 0);
    assert(parsed.major == 2 && parsed.minor == 0);
    assert(parsed.op_id == IPP_OP_PRINT_JOB);
    assert(parsed.request_id == 42);

    char jname[64] = "";
    ipp_attr_to_str(ipp_req_find(&parsed, IPP_TAG_OPERATION, "job-name"), jname, sizeof(jname));
    assert(strcmp(jname, "WeChat Invoice.pdf") == 0);

    char media_pwg[64] = "";
    bool got_media = ipp_req_extract_media(&parsed, media_pwg, sizeof(media_pwg));
    assert(got_media);
    assert(strcmp(media_pwg, "iso_a5_148x210mm") == 0);

    ipp_req_free(&parsed);
    ipp_resp_free(&req_wire);
    printf("[PASS] IPP 2.0 binary parser & media-col collection extraction\n");
}

int main(int argc, char **argv)
{
    /* Mode 1: CLI XQX encoder (`--encode-test-pbm OUT.pbm OUT.xqx TIMESTAMP`) for byte-exact diff vs foo2xqx */
    if (argc == 5 && strcmp(argv[1], "--encode-test-pbm") == 0) {
        const char *pbm_path = argv[2];
        const char *xqx_path = argv[3];
        const char *ts = argv[4];

        const m1005_paper_spec_t *a4 = m1005_get_paper_spec(M1005_PAPER_A4);
        /* 1. Write full-page 4960 x 7016 PBM for upstream foo2xqx (-u88x84 -l88x84) */
        const uint32_t full_bpl = (a4->full_w_600 + 7) / 8; /* 620 */
        uint8_t *full_bm = (uint8_t *)calloc(full_bpl, a4->full_h_600);
        assert(full_bm != NULL);

        /* Draw rich test pattern inside printable area [88..4871] x [84..6931] */
        uint8_t *clip_bm = (uint8_t *)calloc(a4->bpl_16, a4->printable_h_600);
        assert(clip_bm != NULL);

        m1005_test_page_info_t info = {
            .printer_name = "HP LaserJet M1005",
            .ip_addr = "192.168.1.188",
            .hostname = "hp-m1005",
            .usb_device = "HP LaserJet M1005 (03f0:3b17)",
            .density = 3,
            .dither_mode = 0,
        };
        m1005_render_test_page(a4, clip_bm, &info);

        /* Copy clip_bm into full_bm offset by (88 px = 11 bytes, 84 rows) */
        const uint32_t clip_bpl = (a4->printable_w_600 + 7) / 8; /* 598 */
        for (uint32_t y = 0; y < a4->printable_h_600; y++) {
            memcpy(full_bm + (size_t)(y + a4->margin_top_600) * full_bpl + (a4->margin_left_600 / 8),
                   clip_bm + (size_t)y * a4->bpl_16,
                   clip_bpl);
        }

        FILE *fp_pbm = fopen(pbm_path, "wb");
        assert(fp_pbm != NULL);
        fprintf(fp_pbm, "P4\n%u %u\n", (unsigned)a4->full_w_600, (unsigned)a4->full_h_600);
        fwrite(full_bm, 1, (size_t)full_bpl * a4->full_h_600, fp_pbm);
        fclose(fp_pbm);

        /* 2. Encode via our m1005_xqx */
        mem_buf_t xqx_out = {0};
        m1005_xqx_job_params_t params = {
            .density = 3,
            .economode = false,
            .copies = 1,
            .media_type = 1,
            .media_source = 7,
            .fixed_timestamp = ts,
        };
        m1005_xqx_encoder_t enc;
        m1005_xqx_init(&enc, buf_write_cb, &xqx_out, &params);
        assert(m1005_xqx_start_doc(&enc) == 0);
        assert(m1005_xqx_encode_page(&enc, a4, clip_bm) == 0);
        assert(m1005_xqx_end_doc(&enc) == 0);

        FILE *fp_xqx = fopen(xqx_path, "wb");
        assert(fp_xqx != NULL);
        fwrite(xqx_out.data, 1, xqx_out.len, fp_xqx);
        fclose(fp_xqx);

        free(xqx_out.data);
        free(clip_bm);
        free(full_bm);
        return 0;
    }

    /* Mode 2: Full in-process protocol unit & pipeline integration tests */
    test_ipp_codec_roundtrip();

    /* Test Apple AirPrint URF @ 300 DPI RGB -> 600 DPI 2x upscale + hybrid dither + XQX */
    {
        mem_buf_t urf = {0};
        build_synthetic_urf(&urf, 2480, 3508, 300, 24);
        mem_buf_t xqx_out = {0};
        pipe_test_ctx_t pctx;
        memset(&pctx, 0, sizeof(pctx));
        m1005_xqx_init(&pctx.xqx, buf_write_cb, &xqx_out, NULL);

        mem_reader_t rd = { .data = urf.data, .len = urf.len, .pos = 0, .max_chunk = 333 };
        raster_callbacks_t cb = { test_on_page_begin, test_on_scanline, test_on_page_end };
        int pages = raster_stream_decode(mem_read_cb, &rd, &cb, &pctx);
        assert(pages == 1);
        assert(pctx.non_white_lines == 3508 - 200);
        assert(m1005_xqx_end_doc(&pctx.xqx) == 0);
        assert(xqx_out.len > 1000);
        printf("[PASS] Apple AirPrint URF (300 DPI 24-bit RGB -> 600 DPI 2x Upscale -> Hybrid Dither -> XQX: %zu bytes)\n",
               xqx_out.len);
        free(urf.data);
        free(xqx_out.data);
    }

    /* Test Android Mopria PWG-Raster @ 600 DPI sgray_8 -> 600 DPI 1:1 dither + XQX */
    {
        mem_buf_t pwg = {0};
        build_synthetic_pwg(&pwg, 4960, 7016, 600);
        mem_buf_t xqx_out = {0};
        pipe_test_ctx_t pctx;
        memset(&pctx, 0, sizeof(pctx));
        m1005_xqx_init(&pctx.xqx, buf_write_cb, &xqx_out, NULL);

        mem_reader_t rd = { .data = pwg.data, .len = pwg.len, .pos = 0, .max_chunk = 1024 };
        raster_callbacks_t cb = { test_on_page_begin, test_on_scanline, test_on_page_end };
        int pages = raster_stream_decode(mem_read_cb, &rd, &cb, &pctx);
        assert(pages == 1);
        assert(pctx.non_white_lines > 0);
        assert(m1005_xqx_end_doc(&pctx.xqx) == 0);
        assert(xqx_out.len > 500);
        printf("[PASS] Android Mopria PWG-Raster (600 DPI sgray_8 -> XQX: %zu bytes)\n", xqx_out.len);
        free(pwg.data);
        free(xqx_out.data);
    }

    return 0;
}
