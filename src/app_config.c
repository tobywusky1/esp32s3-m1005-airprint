#include "app_config.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "app_config";
static const char *NVS_NS = "m1005_cfg";

static SemaphoreHandle_t s_cfg_mutex;
static app_config_t s_cfg;

static void sanitize_hostname(char *dst, size_t dst_size, const char *src)
{
    size_t j = 0;
    if (src) {
        for (size_t i = 0; src[i] && j < dst_size - 1; i++) {
            unsigned char c = (unsigned char)src[i];
            if (isalnum(c)) {
                dst[j++] = (char)tolower(c);
            } else if ((c == '-' || c == '_') && j > 0 && dst[j - 1] != '-') {
                dst[j++] = '-';
            }
        }
    }
    while (j > 0 && dst[j - 1] == '-') {
        j--;
    }
    dst[j] = '\0';
    if (j == 0) {
        snprintf(dst, dst_size, "hp-m1005");
    }
}

static void sanitize_config(app_config_t *c)
{
    c->wifi_ssid[sizeof(c->wifi_ssid) - 1] = '\0';
    c->wifi_pass[sizeof(c->wifi_pass) - 1] = '\0';
    c->static_ip[sizeof(c->static_ip) - 1] = '\0';
    c->static_gw[sizeof(c->static_gw) - 1] = '\0';
    c->static_mask[sizeof(c->static_mask) - 1] = '\0';
    c->static_dns[sizeof(c->static_dns) - 1] = '\0';
    c->printer_name[sizeof(c->printer_name) - 1] = '\0';

    /* Trim leading/trailing spaces in printer_name */
    if (c->printer_name[0] == '\0') {
        snprintf(c->printer_name, sizeof(c->printer_name), "HP LaserJet M1005");
    }
    char clean_host[32];
    sanitize_hostname(clean_host, sizeof(clean_host), c->hostname);
    snprintf(c->hostname, sizeof(c->hostname), "%s", clean_host);

    if (c->density < 1) c->density = 1;
    if (c->density > 5) c->density = 5;
    if (c->dither_mode < 0 || c->dither_mode > 3) c->dither_mode = APP_DITHER_HYBRID;
    if (c->contrast_bias < -40) c->contrast_bias = -40;
    if (c->contrast_bias > 40) c->contrast_bias = 40;
    if (c->default_paper < 0 || c->default_paper >= 5) c->default_paper = 0;
}

static void load_str(nvs_handle_t h, const char *key, char *out, size_t max_len)
{
    size_t len = max_len;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        /* keep default */
    }
}

esp_err_t app_config_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing and re-initializing NVS partition");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }

    s_cfg_mutex = xSemaphoreCreateMutex();
    if (!s_cfg_mutex) {
        return ESP_ERR_NO_MEM;
    }

    /* Populate defaults */
    memset(&s_cfg, 0, sizeof(s_cfg));
    snprintf(s_cfg.printer_name, sizeof(s_cfg.printer_name), "HP LaserJet M1005");
    snprintf(s_cfg.hostname, sizeof(s_cfg.hostname), "hp-m1005");
    snprintf(s_cfg.static_mask, sizeof(s_cfg.static_mask), "255.255.255.0");
    s_cfg.density = 3;
    s_cfg.economode = false;
    s_cfg.dither_mode = APP_DITHER_HYBRID;
    s_cfg.contrast_bias = 0;
    s_cfg.default_paper = 0;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        load_str(h, "ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
        load_str(h, "pass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
        load_str(h, "sip", s_cfg.static_ip, sizeof(s_cfg.static_ip));
        load_str(h, "sgw", s_cfg.static_gw, sizeof(s_cfg.static_gw));
        load_str(h, "smask", s_cfg.static_mask, sizeof(s_cfg.static_mask));
        load_str(h, "sdns", s_cfg.static_dns, sizeof(s_cfg.static_dns));
        load_str(h, "pname", s_cfg.printer_name, sizeof(s_cfg.printer_name));
        load_str(h, "host", s_cfg.hostname, sizeof(s_cfg.hostname));

        uint8_t u8 = 0;
        int32_t i32 = 0;
        if (nvs_get_u8(h, "static_en", &u8) == ESP_OK) s_cfg.use_static_ip = (u8 != 0);
        if (nvs_get_u8(h, "econo", &u8) == ESP_OK) s_cfg.economode = (u8 != 0);
        if (nvs_get_i32(h, "density", &i32) == ESP_OK) s_cfg.density = (int)i32;
        if (nvs_get_i32(h, "dither", &i32) == ESP_OK) s_cfg.dither_mode = (int)i32;
        if (nvs_get_i32(h, "contrast", &i32) == ESP_OK) s_cfg.contrast_bias = (int)i32;
        if (nvs_get_i32(h, "paper", &i32) == ESP_OK) s_cfg.default_paper = (int)i32;
        nvs_close(h);
    }

    sanitize_config(&s_cfg);
    ESP_LOGI(TAG, "Loaded config: name='%s', host='%s.local', ssid='%s', density=%d, dither=%d",
             s_cfg.printer_name, s_cfg.hostname,
             s_cfg.wifi_ssid[0] ? s_cfg.wifi_ssid : "(unconfigured)",
             s_cfg.density, s_cfg.dither_mode);
    return ESP_OK;
}

void app_config_get(app_config_t *out)
{
    if (!out) {
        return;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_cfg_mutex);
}

static esp_err_t persist_locked(const app_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    nvs_set_str(h, "ssid", c->wifi_ssid);
    nvs_set_str(h, "pass", c->wifi_pass);
    nvs_set_u8(h, "static_en", c->use_static_ip ? 1 : 0);
    nvs_set_str(h, "sip", c->static_ip);
    nvs_set_str(h, "sgw", c->static_gw);
    nvs_set_str(h, "smask", c->static_mask);
    nvs_set_str(h, "sdns", c->static_dns);
    nvs_set_str(h, "pname", c->printer_name);
    nvs_set_str(h, "host", c->hostname);
    nvs_set_i32(h, "density", c->density);
    nvs_set_u8(h, "econo", c->economode ? 1 : 0);
    nvs_set_i32(h, "dither", c->dither_mode);
    nvs_set_i32(h, "contrast", c->contrast_bias);
    nvs_set_i32(h, "paper", c->default_paper);

    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t app_config_save(const app_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    app_config_t copy = *cfg;
    sanitize_config(&copy);

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    s_cfg = copy;
    esp_err_t err = persist_locked(&s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t app_config_save_print_tuning(int density, bool economode, int dither_mode,
                                       int contrast_bias, int default_paper,
                                       const char *printer_name)
{
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    s_cfg.density = density;
    s_cfg.economode = economode;
    s_cfg.dither_mode = dither_mode;
    s_cfg.contrast_bias = contrast_bias;
    s_cfg.default_paper = default_paper;
    if (printer_name && printer_name[0]) {
        snprintf(s_cfg.printer_name, sizeof(s_cfg.printer_name), "%s", printer_name);
    }
    sanitize_config(&s_cfg);
    esp_err_t err = persist_locked(&s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t app_config_clear_wifi(void)
{
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    s_cfg.wifi_ssid[0] = '\0';
    s_cfg.wifi_pass[0] = '\0';
    s_cfg.use_static_ip = false;
    esp_err_t err = persist_locked(&s_cfg);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}
