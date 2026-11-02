#pragma once

#include "esp_err.h"
#include "esp_app_desc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOREALIS_CTRL_UDP_PORT      9000
#define BOREALIS_CTRL_FIRMWARE_VER  (esp_app_get_description()->version) // PROJECT_VER
// The board, as named in borealis-hw (borealis-<family><revision>). Matter's
// numeric HardwareVersion (CONFIG_DEFAULT_DEVICE_HARDWARE_VERSION) is the
// revision number.
#define BOREALIS_CTRL_HARDWARE_VER  "A1"
#define BOREALIS_CTRL_MODEL         BOREALIS_MODEL      // set in the top-level CMakeLists.txt
#define BOREALIS_CTRL_MODEL_NAME    BOREALIS_MODEL_NAME
// Bumped when the HTTP API changes in a way existing clients can't handle.
#define BOREALIS_CTRL_API_VERSION   1

/**
 * @brief Start the Borealis UDP control service.
 *
 * Registers the _borealis._udp mDNS service and starts the UDP listener task.
 * Safe to call from the kInterfaceIpAddressChanged event — idempotent after
 * the first successful call.
 *
 * @return ESP_OK (failures are logged; mDNS registration is retried on the
 *         next call).
 */
esp_err_t borealis_ctrl_start(void);

#ifdef __cplusplus
}
#endif
