#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

// WLED's WebSocket (/ws), which WLED apps keep open to follow and change
// the light. A client gets {"state", "info"} when it connects and after
// every change, and sends the same objects as POST /json/state. Only while
// WLED compatibility is on (wled_compat.h).

/** @brief Register /ws on the server and start sending changes. */
esp_err_t wled_ws_start(httpd_handle_t server);

/** @brief Tell the clients something changed. Safe to call from any task. */
void wled_ws_notify(void);

/** @brief Number of clients connected. Call from the server's task. */
int wled_ws_client_count(void);

#ifdef __cplusplus
}
#endif
