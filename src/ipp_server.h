#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IPP_LISTEN_PORT 631

/** Start mDNS responder (_ipp._tcp + _universal + _print) and HTTP/IPP :631 server. */
esp_err_t ipp_server_start(void);

/** Re-announce mDNS records immediately after printer name or hostname change. */
esp_err_t ipp_server_refresh_mdns(void);

/** Get deterministic RFC 4122 printer UUID string (36 chars + NUL). */
void ipp_server_get_uuid(char out_uuid[37]);

#ifdef __cplusplus
}
#endif
