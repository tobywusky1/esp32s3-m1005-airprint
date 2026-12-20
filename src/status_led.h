#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize onboard WS2812 RGB status LED (GPIO48) and BOOT button (GPIO0) monitor. */
esp_err_t status_led_init(void);

void status_led_set_wifi_ready(bool ready, bool ap_mode);
void status_led_set_usb_ready(bool connected);
void status_led_set_printing(bool printing);
void status_led_identify(void);

#ifdef __cplusplus
}
#endif
