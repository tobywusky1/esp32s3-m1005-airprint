#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*wifi_got_ip_cb_t)(const char *ip_str);

typedef struct {
    bool sta_connected;
    bool ap_active;
    int rssi;
    char ssid[33];
    char ap_ssid[33];
    char ip[16];
    char gateway[16];
    char netmask[16];
    char mac_str[18];
} wifi_status_info_t;

/** Initialize Wi-Fi stack (connects to saved STA or opens Setup AP with Captive Portal DNS). */
esp_err_t wifi_mgr_init(wifi_got_ip_cb_t on_got_ip);

/** Enable fallback Setup Hotspot ("HP-M1005-Setup-XXXX" at 192.168.4.1) in APSTA mode. */
esp_err_t wifi_mgr_start_setup_ap(void);

/** Get current Wi-Fi & IPv4 status snapshot. */
void wifi_mgr_get_status(wifi_status_info_t *out);

/** Format active IPv4 string (STA IP if connected, else "192.168.4.1" if AP active). */
void wifi_mgr_get_ip_str(char *out, size_t max_len);

/** Scan nearby 2.4GHz Wi-Fi networks and serialize into JSON array string `[{"ssid":...,"rssi":...},...]`. */
int wifi_mgr_scan_json(char *buf, size_t buf_size);

#ifdef __cplusplus
}
#endif
