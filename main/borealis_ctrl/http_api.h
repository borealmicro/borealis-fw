#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOREALIS_HTTP_PORT  80

/**
 * @brief Start the HTTP REST API server.
 *
 * Registers all /api/v1/ endpoints. Should be called once after the network
 * interface is up (from the kInterfaceIpAddressChanged event). Idempotent —
 * safe to call more than once; subsequent calls are no-ops.
 */
esp_err_t borealis_http_start(void);

#ifdef __cplusplus
}
#endif
