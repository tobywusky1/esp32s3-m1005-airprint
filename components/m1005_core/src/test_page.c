#include "test_page.h"

#include <stdio.h>
#include <string.h>

/* Compact 5x7 printable ASCII font (0x20..0x7E), column-major, bit0 = top row */
static const uint8_t k_font5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x00,0x00,0x5F,0x00,0x00}, /* '!' */
    {0x00,0x07,0x00,0x07,0x00}, /* '"' */
    {0x14,0x7F,0x14,0x7F,0x14}, /* '#' */
    {0x24,0x2A,0x7F,0x2A,0x12}, /* '$' */
    {0x23,0x13,0x08,0x64,0x62}, /* '%' */
    {0x36,0x49,0x55,0x22,0x50}, /* '&' */
    {0x00,0x05,0x03,0x00,0x00}, /* '\'' */
    {0x00,0x1C,0x22,0x41,0x00}, /* '(' */
    {0x00,0x41,0x22,0x1C,0x00}, /* ')' */
    {0x14,0x08,0x3E,0x08,0x14}, /* '*' */
    {0x08,0x08,0x3E,0x08,0x08}, /* '+' */
    {0x00,0x50,0x30,0x00,0x00}, /* ',' */
    {0x08,0x08,0x08,0x08,0x08}, /* '-' */
    {0x00,0x60,0x60,0x00,0x00}, /* '.' */
    {0x20,0x10,0x08,0x04,0x02}, /* '/' */
    {0x3E,0x51,0x49,0x45,0x3E}, /* '0' */
    {0x00,0x42,0x7F,0x40,0x00}, /* '1' */
    {0x42,0x61,0x51,0x49,0x46}, /* '2' */
    {0x21,0x41,0x45,0x4B,0x31}, /* '3' */
    {0x18,0x14,0x12,0x7F,0x10}, /* '4' */
    {0x27,0x45,0x45,0x45,0x39}, /* '5' */
    {0x3C,0x4A,0x49,0x49,0x30}, /* '6' */
    {0x01,0x71,0x09,0x05,0x03}, /* '7' */
    {0x36,0x49,0x49,0x49,0x36}, /* '8' */
    {0x06,0x49,0x49,0x29,0x1E}, /* '9' */
    {0x00,0x36,0x36,0x00,0x00}, /* ':' */
    {0x00,0x56,0x36,0x00,0x00}, /* ';' */
    {0x08,0x14,0x22,0x41,0x00}, /* '<' */
    {0x14,0x14,0x14,0x14,0x14}, /* '=' */
    {0x00,0x41,0x22,0x14,0x08}, /* '>' */
    {0x02,0x01,0x51,0x09,0x06}, /* '?' */
    {0x32,0x49,0x79,0x41,0x3E}, /* '@' */
    {0x7E,0x11,0x11,0x11,0x7E}, /* 'A' */
    {0x7F,0x49,0x49,0x49,0x36}, /* 'B' */
    {0x3E,0x41,0x41,0x41,0x22}, /* 'C' */
    {0x7F,0x41,0x41,0x22,0x1C}, /* 'D' */
    {0x7F,0x49,0x49,0x49,0x41}, /* 'E' */
    {0x7F,0x09,0x09,0x09,0x01}, /* 'F' */
    {0x3E,0x41,0x49,0x49,0x7A}, /* 'G' */
    {0x7F,0x08,0x08,0x08,0x7F}, /* 'H' */
    {0x00,0x41,0x7F,0x41,0x00}, /* 'I' */
    {0x20,0x40,0x41,0x3F,0x01}, /* 'J' */
    {0x7F,0x08,0x14,0x22,0x41}, /* 'K' */
    {0x7F,0x40,0x40,0x40,0x40}, /* 'L' */
    {0x7F,0x02,0x0C,0x02,0x7F}, /* 'M' */
    {0x7F,0x04,0x08,0x10,0x7F}, /* 'N' */
    {0x3E,0x41,0x41,0x41,0x3E}, /* 'O' */
    {0x7F,0x09,0x09,0x09,0x06}, /* 'P' */
    {0x3E,0x41,0x51,0x21,0x5E}, /* 'Q' */
    {0x7F,0x09,0x19,0x29,0x46}, /* 'R' */
    {0x46,0x49,0x49,0x49,0x31}, /* 'S' */
    {0x01,0x01,0x7F,0x01,0x01}, /* 'T' */
    {0x3F,0x40,0x40,0x40,0x3F}, /* 'U' */
    {0x1F,0x20,0x40,0x20,0x1F}, /* 'V' */
    {0x3F,0x40,0x38,0x40,0x3F}, /* 'W' */
    {0x63,0x14,0x08,0x14,0x63}, /* 'X' */
    {0x07,0x08,0x70,0x08,0x07}, /* 'Y' */
    {0x61,0x51,0x49,0x45,0x43}, /* 'Z' */
    {0x00,0x7F,0x41,0x41,0x00}, /* '[' */
    {0x02,0x04,0x08,0x10,0x20}, /* '\\' */
    {0x00,0x41,0x41,0x7F,0x00}, /* ']' */
    {0x04,0x02,0x01,0x02,0x04}, /* '^' */
    {0x40,0x40,0x40,0x40,0x40}, /* '_' */
    {0x00,0x01,0x02,0x04,0x00}, /* '`' */
    {0x20,0x54,0x54,0x54,0x78}, /* 'a' */
    {0x7F,0x48,0x44,0x44,0x38}, /* 'b' */
    {0x38,0x44,0x44,0x44,0x20}, /* 'c' */
    {0x38,0x44,0x44,0x48,0x7F}, /* 'd' */
    {0x38,0x54,0x54,0x54,0x18}, /* 'e' */
    {0x08,0x7E,0x09,0x01,0x02}, /* 'f' */
    {0x0C,0x52,0x52,0x52,0x3E}, /* 'g' */
    {0x7F,0x08,0x04,0x04,0x78}, /* 'h' */
    {0x00,0x44,0x7D,0x40,0x00}, /* 'i' */
    {0x20,0x40,0x44,0x3D,0x00}, /* 'j' */
    {0x7F,0x10,0x28,0x44,0x00}, /* 'k' */
    {0x00,0x41,0x7F,0x40,0x00}, /* 'l' */
    {0x7C,0x04,0x18,0x04,0x78}, /* 'm' */
    {0x7C,0x08,0x04,0x04,0x78}, /* 'n' */
    {0x38,0x44,0x44,0x44,0x38}, /* 'o' */
    {0x7C,0x14,0x14,0x14,0x08}, /* 'p' */
    {0x08,0x14,0x14,0x18,0x7C}, /* 'q' */
    {0x7C,0x08,0x04,0x04,0x08}, /* 'r' */
    {0x48,0x54,0x54,0x54,0x20}, /* 's' */
    {0x04,0x3F,0x44,0x40,0x20}, /* 't' */
    {0x3C,0x40,0x40,0x20,0x7C}, /* 'u' */
    {0x1C,0x20,0x40,0x20,0x1C}, /* 'v' */
    {0x3C,0x40,0x30,0x40,0x3C}, /* 'w' */
    {0x44,0x28,0x10,0x28,0x44}, /* 'x' */
    {0x0C,0x50,0x50,0x50,0x3C}, /* 'y' */
    {0x44,0x64,0x54,0x4C,0x44}, /* 'z' */
    {0x00,0x08,0x36,0x41,0x00}, /* '{' */
    {0x00,0x00,0x7F,0x00,0x00}, /* '|' */
    {0x00,0x41,0x36,0x08,0x00}, /* '}' */
    {0x10,0x08,0x08,0x10,0x08}, /* '~' */
};

static inline void set_px(uint8_t *bm, uint32_t bpl, uint32_t w, uint32_t h, int x, int y)
{
    if (x >= 0 && y >= 0 && (uint32_t)x < w && (uint32_t)y < h) {
        bm[(size_t)y * bpl + ((uint32_t)x >> 3)] |= (uint8_t)(0x80U >> (x & 7));
    }
}

static void fill_rect(uint8_t *bm, uint32_t bpl, uint32_t w, uint32_t h,
                      int x0, int y0, int rw, int rh)
{
    if (rw <= 0 || rh <= 0) {
        return;
    }
    int x1 = x0 + rw;
    int y1 = y0 + rh;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)w) x1 = (int)w;
    if (y1 > (int)h) y1 = (int)h;
    for (int y = y0; y < y1; y++) {
        uint8_t *row = bm + (size_t)y * bpl;
        for (int x = x0; x < x1; x++) {
            row[x >> 3] |= (uint8_t)(0x80U >> (x & 7));
        }
    }
}

static void draw_rect_border(uint8_t *bm, uint32_t bpl, uint32_t w, uint32_t h,
                             int x0, int y0, int rw, int rh, int thick)
{
    fill_rect(bm, bpl, w, h, x0, y0, rw, thick);
    fill_rect(bm, bpl, w, h, x0, y0 + rh - thick, rw, thick);
    fill_rect(bm, bpl, w, h, x0, y0, thick, rh);
    fill_rect(bm, bpl, w, h, x0 + rw - thick, y0, thick, rh);
}

static void draw_text(uint8_t *bm, uint32_t bpl, uint32_t w, uint32_t h,
                      int x, int y, int scale, const char *text)
{
    if (!text || scale < 1) {
        return;
    }
    int cx = x;
    for (const char *p = text; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch < 0x20 || ch > 0x7E) {
            ch = '?';
        }
        const uint8_t *glyph = k_font5x7[ch - 0x20];
        for (int col = 0; col < 5; col++) {
            uint8_t bits = glyph[col];
            for (int row = 0; row < 7; row++) {
                if (bits & (1U << row)) {
                    fill_rect(bm, bpl, w, h, cx + col * scale, y + row * scale, scale, scale);
                }
            }
        }
        cx += 6 * scale;
    }
}

/* 8x8 Bayer matrix for halftone test swatches */
static const uint8_t k_bayer8[8][8] = {
    { 0, 32,  8, 40,  2, 34, 10, 42},
    {48, 16, 56, 24, 50, 18, 58, 26},
    {12, 44,  4, 36, 14, 46,  6, 38},
    {60, 28, 52, 20, 62, 30, 54, 22},
    { 3, 35, 11, 43,  1, 33,  9, 41},
    {51, 19, 59, 27, 49, 17, 57, 25},
    {15, 47,  7, 39, 13, 45,  5, 37},
    {63, 31, 55, 23, 61, 29, 53, 21},
};

void m1005_render_test_page(const m1005_paper_spec_t *paper,
                            uint8_t *bitmap_1bit,
                            const m1005_test_page_info_t *info)
{
    if (!paper || !bitmap_1bit) {
        return;
    }
    const uint32_t w = paper->printable_w_600;
    const uint32_t h = paper->printable_h_600;
    const uint32_t bpl = paper->bpl_16;

    memset(bitmap_1bit, 0, (size_t)bpl * h);

    /* Outer calibration frame inset by 120 px (~5 mm) */
    const int pad = 120;
    draw_rect_border(bitmap_1bit, bpl, w, h, pad, pad, (int)w - 2 * pad, (int)h - 2 * pad, 8);
    draw_rect_border(bitmap_1bit, bpl, w, h, pad + 24, pad + 24, (int)w - 2 * (pad + 24), (int)h - 2 * (pad + 24), 3);

    /* Header banner */
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, pad + 160, 18, "HP LaserJet M1005 MFP");
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, pad + 340, 11, "ESP32-S3 N16R8 Wireless AirPrint / IPP / RAW9100 Server");
    fill_rect(bitmap_1bit, bpl, w, h, pad + 140, pad + 470, (int)w - 2 * (pad + 140), 6);

    char line[160];
    int y = pad + 560;
    const int step = 120;

    snprintf(line, sizeof(line), "Printer Queue : %s", (info && info->printer_name) ? info->printer_name : "HP LaserJet M1005");
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, line);
    y += step;

    snprintf(line, sizeof(line), "USB Device    : %s", (info && info->usb_device && info->usb_device[0]) ? info->usb_device : "HP LaserJet M1005 (03f0:3b17)");
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, line);
    y += step;

    snprintf(line, sizeof(line), "LAN IPv4 Addr : %s", (info && info->ip_addr) ? info->ip_addr : "0.0.0.0");
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, line);
    y += step;

    snprintf(line, sizeof(line), "mDNS Hostname : http://%s.local/", (info && info->hostname) ? info->hostname : "hp-m1005");
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, line);
    y += step;

    snprintf(line, sizeof(line), "IPP Endpoint  : ipp://%s.local:631/ipp/print", (info && info->hostname) ? info->hostname : "hp-m1005");
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, line);
    y += step;

    snprintf(line, sizeof(line), "Win RAW Port  : %s : 9100 (Standard TCP/IP RAW)", (info && info->ip_addr) ? info->ip_addr : "0.0.0.0");
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, line);
    y += step;

    snprintf(line, sizeof(line), "Engine Mode   : 600 x 600 DPI Native XQX + JBIG1  |  Paper: %s (%ux%u)",
             paper->name, (unsigned)w, (unsigned)h);
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, line);
    y += step;

    const char *dither_str = "Hybrid Text+Photo";
    if (info) {
        if (info->dither_mode == 1) dither_str = "Floyd-Steinberg Error Diffusion";
        else if (info->dither_mode == 2) dither_str = "Bayer 8x8 Ordered Halftone";
        else if (info->dither_mode == 3) dither_str = "Sharp Text Threshold";
    }
    snprintf(line, sizeof(line), "Toner Density : %d / 5  |  Halftone: %s",
             info ? info->density : 3, dither_str);
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, line);
    y += step + 80;

    /* 9-step Halftone Grayscale Calibration Ramp (10% .. 100% darkness) */
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, "Halftone Calibration Ramp (10% - 100% Toner):");
    y += 100;
    int swatch_w = ((int)w - 2 * (pad + 140)) / 10;
    int swatch_h = 320;
    for (int s = 0; s < 10; s++) {
        int sx = pad + 140 + s * swatch_w;
        int darkness = (s + 1) * 64 / 10; /* 0..64 */
        for (int py = 0; py < swatch_h; py++) {
            for (int px = 0; px < swatch_w - 16; px++) {
                /* 4x4 superpixel clusters so laser toner dots fuse cleanly at 600 DPI */
                int bx = (px / 3) & 7;
                int by = (py / 3) & 7;
                if (darkness > (int)k_bayer8[by][bx]) {
                    set_px(bitmap_1bit, bpl, w, h, sx + px, y + py);
                }
            }
        }
        draw_rect_border(bitmap_1bit, bpl, w, h, sx, y, swatch_w - 16, swatch_h, 3);
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", (s + 1) * 10);
        draw_text(bitmap_1bit, bpl, w, h, sx + 20, y + swatch_h + 24, 7, pct);
    }
    y += swatch_h + 160;

    /* Line Resolution & Text Sharpness Ladder */
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 9, "600 DPI Line & Font Sharpness Check:");
    y += 110;
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 6, "Scale 6x: ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789 !@#$%^&*()");
    y += 80;
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 8, "Scale 8x: AirPrint (iOS/macOS) + Mopria (Android) Ready!");
    y += 100;
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, y, 11, "Scale 11x: HP LaserJet M1005 MFP OK!");
    y += 150;

    /* 1px, 2px, 4px, 8px horizontal & vertical comb lines */
    int comb_w = (int)w - 2 * (pad + 140);
    for (int t = 0; t < 4; t++) {
        int thick = 1 << t;
        fill_rect(bitmap_1bit, bpl, w, h, pad + 140, y, comb_w, thick);
        y += thick + 36;
    }

    /* Footer */
    draw_text(bitmap_1bit, bpl, w, h, pad + 140, (int)h - pad - 140, 8,
              "Status: READY  |  Apple AirPrint (image/urf) & Android IPP (image/pwg-raster)");
}
