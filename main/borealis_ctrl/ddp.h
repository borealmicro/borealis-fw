#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the DDP receiver on UDP port 4048 (see docs/ddp.md).
 *
 * Called once by borealis_ctrl_start(). The task runs indefinitely.
 */
esp_err_t ddp_start(void);

#ifdef __cplusplus
}
#endif
