#include "status_led.h"
#include "print_pipeline.h"
#include "usb_m1005.h"
#include "wifi_mgr.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "status_led";

/* Standard ESP32-S3-DevKitC-1 N16R8 onboard WS2812 RGB GPIO (48) and BOOT button (0) */
#define LED_WS2812_GPIO     48
#define BOOT_BTN_GPIO       0
#define LED_MAX_VAL         20  /* Gentle brightness (0..255) */

static rmt_channel_handle_t s_rmt_chan = NULL;
static rmt_encoder_handle_t s_ws_enc = NULL;

static volatile bool s_wifi_ok = false;
static volatile bool s_ap_mode = false;
static volatile bool s_usb_ok = false;
static volatile bool s_printing = false;
static volatile int  s_identify_ticks = 0;

static void ws2812_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_rmt_chan || !s_ws_enc) return;
    uint8_t grb[3] = { g, r, b };
    rmt_transmit_config_t tx_cfg = { .loop_count = 0 };
    rmt_transmit(s_rmt_chan, s_ws_enc, grb, sizeof(grb), &tx_cfg);
    rmt_tx_wait_all_done(s_rmt_chan, pdMS_TO_TICKS(20));
}

static void init_ws2812_rmt(void)
{
    rmt_tx_channel_config_t chan_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .gpio_num = LED_WS2812_GPIO,
        .mem_block_symbols = 64,
        .resolution_hz = 10 * 1000 * 1000, /* 10 MHz = 0.1 us per tick */
        .trans_queue_depth = 2,
    };
    if (rmt_new_tx_channel(&chan_cfg, &s_rmt_chan) != ESP_OK) {
        s_rmt_chan = NULL;
        return;
    }

    rmt_bytes_encoder_config_t enc_cfg = {
        .bit0 = { .level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9 },
        .bit1 = { .level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3 },
        .flags.msb_first = 1,
    };
    if (rmt_new_bytes_encoder(&enc_cfg, &s_ws_enc) != ESP_OK ||
        rmt_enable(s_rmt_chan) != ESP_OK) {
        s_rmt_chan = NULL;
        s_ws_enc = NULL;
    }
}

static void led_and_button_task(void *arg)
{
    (void)arg;
    uint32_t tick = 0;
    int btn_hold_ticks = 0;
    bool btn_handled_long = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        tick++;

        /* Poll BOOT button (GPIO0 active low) */
        int level = gpio_get_level(BOOT_BTN_GPIO);
        if (level == 0) {
            btn_hold_ticks++;
            if (btn_hold_ticks == 20 && print_pipeline_is_busy()) {
                /* Held 2.0s while printing -> Cancel job */
                ESP_LOGW(TAG, "BOOT button held 2s -> Canceling active print job");
                print_pipeline_request_cancel();
                btn_handled_long = true;
            } else if (btn_hold_ticks == 60) {
                /* Held 6.0s -> Force Setup AP hotspot ON */
                ESP_LOGW(TAG, "BOOT button held 6s -> Enabling Wi-Fi Setup Hotspot");
                wifi_mgr_start_setup_ap();
                s_identify_ticks = 15;
                btn_handled_long = true;
            }
        } else {
            if (btn_hold_ticks >= 1 && btn_hold_ticks < 15 && !btn_handled_long) {
                /* Short click -> Print 600 DPI Hardware Test Page */
                if (!print_pipeline_is_busy() && usb_m1005_is_connected()) {
                    ESP_LOGI(TAG, "BOOT button short press -> Triggering 600 DPI Test Page");
                    print_pipeline_trigger_test_page();
                } else {
                    status_led_identify();
                }
            }
            btn_hold_ticks = 0;
            btn_handled_long = false;
        }

        /* Drive RGB status LED */
        if (s_identify_ticks > 0) {
            s_identify_ticks--;
            bool on = (s_identify_ticks & 1) != 0;
            ws2812_set_rgb(0, on ? LED_MAX_VAL : 0, on ? LED_MAX_VAL : 0); /* Cyan blink */
        } else if (s_printing) {
            bool on = ((tick / 2) & 1) != 0;
            ws2812_set_rgb(0, on ? LED_MAX_VAL : 2, 0); /* Fast green pulse */
        } else if (s_ap_mode && !s_wifi_ok) {
            bool on = ((tick / 5) & 1) != 0;
            ws2812_set_rgb(0, 0, on ? LED_MAX_VAL : 2); /* Blue slow blink: Setup AP */
        } else if (!s_wifi_ok) {
            bool on = ((tick / 3) & 1) != 0;
            ws2812_set_rgb(0, 0, on ? LED_MAX_VAL : 0); /* Blue blink: connecting Wi-Fi */
        } else if (!s_usb_ok) {
            ws2812_set_rgb(LED_MAX_VAL, LED_MAX_VAL / 2, 0); /* Amber solid: waiting for USB M1005 */
        } else {
            ws2812_set_rgb(0, LED_MAX_VAL / 2, 0); /* Green solid: Ready to print! */
        }
    }
}

esp_err_t status_led_init(void)
{
    gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << BOOT_BTN_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_cfg);

    init_ws2812_rmt();
    ws2812_set_rgb(0, 0, LED_MAX_VAL / 2);

    xTaskCreatePinnedToCore(led_and_button_task, "led_btn", 3072, NULL, 2, NULL, 0);
    return ESP_OK;
}

void status_led_set_wifi_ready(bool ready, bool ap_mode)
{
    s_wifi_ok = ready;
    s_ap_mode = ap_mode;
}

void status_led_set_usb_ready(bool connected)
{
    s_usb_ok = connected;
}

void status_led_set_printing(bool printing)
{
    s_printing = printing;
}

void status_led_identify(void)
{
    s_identify_ticks = 12;
}
