#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Create the UDP socket and start the receive task.
 *
 * Called once by borealis_ctrl_start(). The task runs indefinitely.
 */
esp_err_t borealis_udp_start(void);

#ifdef __cplusplus
}
#endif
