#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RAW9100_PORT 9100

/** Start TCP port 9100 RAW / JetDirect server for Windows PC wireless printing. */
esp_err_t raw9100_start(void);

#ifdef __cplusplus
}
#endif
