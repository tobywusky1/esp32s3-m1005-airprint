#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start internal-RAM-stacked HTTP Web Admin Dashboard & Wireless OTA server on port 80. */
esp_err_t web_ui_start(void);

#ifdef __cplusplus
}
#endif
