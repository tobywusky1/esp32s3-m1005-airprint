#include "wifi_mgr.h"
#include "app_config.h"
#include "status_led.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"

static const char *TAG = "wifi_mgr";

static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif  = NULL;
static wifi_got_ip_cb_t s_on_got_ip = NULL;
static SemaphoreHandle_t s_wifi_lock = NULL;
static esp_timer_handle_t s_fallback_timer = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;

static wifi_status_info_t s_state;
static volatile bool s_captive_dns_running = false;

/* Minimal Captive Portal DNS responder (UDP 53 -> 192.168.4.1 while Setup AP is active) */
static void captive_dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        s_captive_dns_running = false;
        vTaskDelete(NULL);
        return;
    }
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        close(sock);
        s_captive_dns_running = false;
        vTaskDelete(NULL);
        return;
    }

    uint8_t pkt[512];
    while (s_state.ap_active && !s_state.sta_connected) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(sock, pkt, sizeof(pkt) - 16, 0, (struct sockaddr *)&from, &flen);
        if (n < 12) continue;

        /* Standard DNS A-record reply pointing to 192.168.4.1 */
        pkt[2] = 0x81;
        pkt[3] = 0x80;
        pkt[6] = pkt[4];
        pkt[7] = pkt[5];
        pkt[8] = pkt[9] = pkt[10] = pkt[11] = 0;

        uint8_t ans[16] = {
            0xC0, 0x0C,             /* Pointer to question name */
            0x00, 0x01,             /* Type A */
            0x00, 0x01,             /* Class IN */
            0x00, 0x00, 0x00, 0x1E, /* TTL 30s */
            0x00, 0x04,             /* IPv4 length */
            192, 168, 4, 1
        };
        memcpy(pkt + n, ans, sizeof(ans));
        sendto(sock, pkt, (size_t)n + sizeof(ans), 0, (struct sockaddr *)&from, flen);
    }

    close(sock);
    s_captive_dns_running = false;
    vTaskDelete(NULL);
}

static void start_captive_dns_if_needed(void)
{
    if (!s_captive_dns_running && s_state.ap_active && !s_state.sta_connected) {
        s_captive_dns_running = true;
        xTaskCreatePinnedToCore(captive_dns_task, "cap_dns", 3072, NULL, 2, NULL, 0);
    }
}

static void apply_static_ip_if_configured(const app_config_t *cfg)
{
    if (!s_sta_netif) return;
    if (!cfg->use_static_ip || !cfg->static_ip[0] || !cfg->static_gw[0]) {
        esp_netif_dhcpc_start(s_sta_netif);
        return;
    }

    esp_netif_ip_info_t ip_info;
    memset(&ip_info, 0, sizeof(ip_info));
    if (ip4addr_aton(cfg->static_ip, (ip4_addr_t *)&ip_info.ip) == 0 ||
        ip4addr_aton(cfg->static_gw, (ip4_addr_t *)&ip_info.gw) == 0) {
        ESP_LOGW(TAG, "Invalid static IP config, falling back to DHCP");
        esp_netif_dhcpc_start(s_sta_netif);
        return;
    }
    const char *mask_str = cfg->static_mask[0] ? cfg->static_mask : "255.255.255.0";
    if (ip4addr_aton(mask_str, (ip4_addr_t *)&ip_info.netmask) == 0) {
        IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
    }

    esp_netif_dhcpc_stop(s_sta_netif);
    esp_netif_set_ip_info(s_sta_netif, &ip_info);

    const char *dns_str = cfg->static_dns[0] ? cfg->static_dns : cfg->static_gw;
    esp_netif_dns_info_t dns;
    memset(&dns, 0, sizeof(dns));
    if (ip4addr_aton(dns_str, (ip4_addr_t *)&dns.ip.u_addr.ip4) != 0) {
        dns.ip.type = ESP_IPADDR_TYPE_V4;
        esp_netif_set_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns);
    }
    ESP_LOGI(TAG, "Applied Static IPv4: %s (GW %s, Mask %s)", cfg->static_ip, cfg->static_gw, mask_str);
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (!s_state.sta_connected && s_state.ssid[0]) {
        esp_wifi_connect();
    }
}

static void fallback_ap_timer_cb(void *arg)
{
    (void)arg;
    if (!s_state.sta_connected) {
        ESP_LOGW(TAG, "STA connection timed out at boot; activating fallback Setup AP");
        wifi_mgr_start_setup_ap();
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_state.ssid[0]) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
        s_state.sta_connected = false;
        s_state.ip[0] = '\0';
        xSemaphoreGive(s_wifi_lock);
        status_led_set_wifi_ready(false, s_state.ap_active);

        /* Retry every 4 seconds without hammering AP while Setup AP may be serving Web UI */
        esp_timer_stop(s_reconnect_timer);
        esp_timer_start_once(s_reconnect_timer, (s_state.ap_active ? 15000ULL : 4000ULL) * 1000ULL);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        esp_timer_stop(s_fallback_timer);

        /* CRITICAL: Disable Wi-Fi modem sleep so mDNS AirPrint/Mopria multicast never drops! */
        esp_wifi_set_ps(WIFI_PS_NONE);

        char ip_buf[16];
        xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
        s_state.sta_connected = true;
        snprintf(s_state.ip, sizeof(s_state.ip), IPSTR, IP2STR(&ev->ip_info.ip));
        snprintf(s_state.gateway, sizeof(s_state.gateway), IPSTR, IP2STR(&ev->ip_info.gw));
        snprintf(s_state.netmask, sizeof(s_state.netmask), IPSTR, IP2STR(&ev->ip_info.netmask));
        snprintf(ip_buf, sizeof(ip_buf), "%s", s_state.ip);
        xSemaphoreGive(s_wifi_lock);

        status_led_set_wifi_ready(true, s_state.ap_active);
        ESP_LOGI(TAG, "Wi-Fi Connected! IP=%s, GW=%s (PowerSave=NONE for instant AirPrint)",
                 ip_buf, s_state.gateway);

        if (s_on_got_ip) {
            s_on_got_ip(ip_buf);
        }
    }
}

esp_err_t wifi_mgr_start_setup_ap(void)
{
    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    size_t ap_ssid_len = strnlen(s_state.ap_ssid, sizeof(ap_cfg.ap.ssid));
    memcpy(ap_cfg.ap.ssid, s_state.ap_ssid, ap_ssid_len);
    ap_cfg.ap.ssid_len = (uint8_t)ap_ssid_len;
    ap_cfg.ap.channel = 6;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    wifi_mode_t target_mode = s_state.ssid[0] ? WIFI_MODE_APSTA : WIFI_MODE_AP;
    esp_wifi_set_mode(target_mode);
    esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);

    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    s_state.ap_active = true;
    xSemaphoreGive(s_wifi_lock);

    status_led_set_wifi_ready(s_state.sta_connected, true);
    start_captive_dns_if_needed();
    ESP_LOGI(TAG, "Setup Wi-Fi Hotspot active: SSID='%s' -> Open http://192.168.4.1/", s_state.ap_ssid);
    return ESP_OK;
}

esp_err_t wifi_mgr_init(wifi_got_ip_cb_t on_got_ip)
{
    s_on_got_ip = on_got_ip;
    s_wifi_lock = xSemaphoreCreateMutex();
    if (!s_wifi_lock) return ESP_ERR_NO_MEM;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif  = esp_netif_create_default_wifi_ap();

    app_config_t cfg;
    app_config_get(&cfg);
    esp_netif_set_hostname(s_sta_netif, cfg.hostname);

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_state.mac_str, sizeof(s_state.mac_str),
             "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_state.ap_ssid, sizeof(s_state.ap_ssid), "HP-M1005-Setup-%02X%02X", mac[4], mac[5]);
    snprintf(s_state.ssid, sizeof(s_state.ssid), "%s", cfg.wifi_ssid);

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    const esp_timer_create_args_t fb_args = { .callback = fallback_ap_timer_cb, .name = "wifi_fb" };
    const esp_timer_create_args_t rc_args = { .callback = reconnect_timer_cb, .name = "wifi_rc" };
    esp_timer_create(&fb_args, &s_fallback_timer);
    esp_timer_create(&rc_args, &s_reconnect_timer);

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    if (cfg.wifi_ssid[0]) {
        apply_static_ip_if_configured(&cfg);

        wifi_config_t sta_cfg;
        memset(&sta_cfg, 0, sizeof(sta_cfg));
        memcpy(sta_cfg.sta.ssid, cfg.wifi_ssid, strnlen(cfg.wifi_ssid, sizeof(sta_cfg.sta.ssid)));
        memcpy(sta_cfg.sta.password, cfg.wifi_pass, strnlen(cfg.wifi_pass, sizeof(sta_cfg.sta.password)));
        sta_cfg.sta.pmf_cfg.capable = true;
        sta_cfg.sta.pmf_cfg.required = false;

        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
        ESP_ERROR_CHECK(esp_wifi_start());
        esp_wifi_set_ps(WIFI_PS_NONE);

        /* Start 35s boot fallback timer so wrong password never bricks wireless access */
        esp_timer_start_once(s_fallback_timer, 35ULL * 1000000ULL);
        ESP_LOGI(TAG, "Connecting to 2.4GHz Wi-Fi '%s'...", cfg.wifi_ssid);
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_start());
        wifi_mgr_start_setup_ap();
    }

    return ESP_OK;
}

void wifi_mgr_get_status(wifi_status_info_t *out)
{
    if (!out) return;
    int rssi = 0;
    if (s_state.sta_connected) {
        wifi_ap_record_t ap_rec;
        if (esp_wifi_sta_get_ap_info(&ap_rec) == ESP_OK) {
            rssi = ap_rec.rssi;
        }
    }
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    s_state.rssi = rssi;
    *out = s_state;
    xSemaphoreGive(s_wifi_lock);
}

void wifi_mgr_get_ip_str(char *out, size_t max_len)
{
    if (!out || max_len == 0) return;
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    if (s_state.sta_connected && s_state.ip[0]) {
        snprintf(out, max_len, "%s", s_state.ip);
    } else if (s_state.ap_active) {
        snprintf(out, max_len, "192.168.4.1");
    } else {
        snprintf(out, max_len, "0.0.0.0");
    }
    xSemaphoreGive(s_wifi_lock);
}

static size_t json_escape_append(char *dst, size_t pos, size_t cap, const char *s)
{
    if (pos + 2 >= cap) return pos;
    dst[pos++] = '"';
    for (size_t i = 0; s[i] && pos + 6 < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            dst[pos++] = '\\';
            dst[pos++] = (char)c;
        } else if (c >= 0x20) {
            dst[pos++] = (char)c;
        }
    }
    if (pos + 1 < cap) dst[pos++] = '"';
    dst[pos] = '\0';
    return pos;
}

int wifi_mgr_scan_json(char *buf, size_t buf_size)
{
    if (!buf || buf_size < 8) return -1;

    /* Ensure STA interface is enabled so scanning works even in pure Setup AP mode */
    wifi_mode_t cur_mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&cur_mode);
    if (cur_mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_APSTA);
    }

    wifi_scan_config_t scan_cfg;
    memset(&scan_cfg, 0, sizeof(scan_cfg));
    scan_cfg.show_hidden = false;

    if (esp_wifi_scan_start(&scan_cfg, true) != ESP_OK) {
        snprintf(buf, buf_size, "[]");
        return 2;
    }

    uint16_t ap_num = 20;
    wifi_ap_record_t records[20];
    if (esp_wifi_scan_get_ap_records(&ap_num, records) != ESP_OK) {
        snprintf(buf, buf_size, "[]");
        return 2;
    }

    size_t p = 0;
    buf[p++] = '[';
    int emitted = 0;
    for (uint16_t i = 0; i < ap_num && p + 96 < buf_size; i++) {
        const char *ssid = (const char *)records[i].ssid;
        if (!ssid[0]) continue;
        /* Deduplicate identical SSIDs (mesh / multi-AP) keeping strongest RSSI */
        bool dup = false;
        for (uint16_t j = 0; j < i; j++) {
            if (strcmp((const char *)records[j].ssid, ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;

        if (emitted++ > 0) buf[p++] = ',';
        p += (size_t)snprintf(buf + p, buf_size - p, "{\"ssid\":");
        p = json_escape_append(buf, p, buf_size, ssid);
        p += (size_t)snprintf(buf + p, buf_size - p, ",\"rssi\":%d,\"open\":%s}",
                              records[i].rssi,
                              records[i].authmode == WIFI_AUTH_OPEN ? "true" : "false");
    }
    if (p + 2 < buf_size) {
        buf[p++] = ']';
        buf[p] = '\0';
    }
    return (int)p;
}
