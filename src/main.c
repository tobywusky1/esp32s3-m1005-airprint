#include "app_config.h"
#include "ipp_server.h"
#include "print_pipeline.h"
#include "raw9100.h"
#include "status_led.h"
#include "usb_m1005.h"
#include "web_ui.h"
#include "wifi_mgr.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"

static const char *TAG = "m1005_main";

static void on_usb_connection_changed(bool connected)
{
    status_led_set_usb_ready(connected);
    ESP_LOGI(TAG, "USB Printer state changed: %s", connected ? "CONNECTED" : "DISCONNECTED");
}

static void on_wifi_got_ip(const char *ip_str)
{
    ESP_LOGI(TAG, "Starting/refreshing AirPrint & Mopria mDNS discovery on %s...", ip_str);
    ipp_server_refresh_mdns();
}

void app_main(void)
{
    ESP_LOGI(TAG, "==========================================================");
    ESP_LOGI(TAG, " HP LaserJet M1005 MFP Wireless AirPrint/IPP Print Server ");
    ESP_LOGI(TAG, " Hardware: ESP32-S3 N16R8 (16MB Flash + 8MB Octal PSRAM)  ");
    ESP_LOGI(TAG, "==========================================================");
    ESP_LOGI(TAG, "Initial Free Internal RAM: %u KB, Free PSRAM: %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    ESP_ERROR_CHECK(app_config_init());
    ESP_ERROR_CHECK(status_led_init());
    ESP_ERROR_CHECK(print_pipeline_init());
    ESP_ERROR_CHECK(usb_m1005_init(on_usb_connection_changed));
    ESP_ERROR_CHECK(wifi_mgr_init(on_wifi_got_ip));
    ESP_ERROR_CHECK(web_ui_start());
    ESP_ERROR_CHECK(ipp_server_start());
    ESP_ERROR_CHECK(raw9100_start());

    /* Confirm running firmware image so OTA bootloader rollback protection locks in valid boot */
    esp_ota_mark_app_valid_cancel_rollback();

    ESP_LOGI(TAG, "All services running! Post-init Free Internal RAM: %u KB, Free PSRAM: %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}
