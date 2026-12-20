#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_DITHER_HYBRID = 0,          /* Default: sharp black/white text edges + smooth error-diffused midtones */
    APP_DITHER_FLOYD_STEINBERG = 1, /* Full Floyd-Steinberg error diffusion (best for photos) */
    APP_DITHER_BAYER_8X8 = 2,       /* Ordered 8x8 Bayer halftone screen */
    APP_DITHER_THRESHOLD = 3,       /* Pure bi-level threshold (best for barcodes / QR codes / pure text) */
} app_dither_mode_t;

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];

    bool use_static_ip;
    char static_ip[16];
    char static_gw[16];
    char static_mask[16];
    char static_dns[16];

    char printer_name[64];  /* mDNS / AirPrint / Android display name */
    char hostname[32];      /* mDNS .local hostname (without .local) */

    int density;            /* 1..5 (default 3) */
    bool economode;         /* Toner save mode */
    int dither_mode;        /* app_dither_mode_t (0..3) */
    int contrast_bias;      /* -40..+40 darkness/contrast bias (positive = darker) */
    int default_paper;      /* m1005_paper_id_t (0 = A4) */
} app_config_t;

/** Initialize NVS flash and load persisted configuration (or populate defaults). */
esp_err_t app_config_init(void);

/** Thread-safe snapshot copy of current configuration. */
void app_config_get(app_config_t *out);

/** Validate, update in-memory state, and persist to NVS flash. Must run on internal-RAM stack! */
esp_err_t app_config_save(const app_config_t *cfg);

/** Update only print quality tuning parameters (density, economode, dither, contrast, paper). */
esp_err_t app_config_save_print_tuning(int density, bool economode, int dither_mode,
                                       int contrast_bias, int default_paper,
                                       const char *printer_name);

/** Clear saved Wi-Fi credentials so device boots into Setup AP mode. */
esp_err_t app_config_clear_wifi(void);

#ifdef __cplusplus
}
#endif
