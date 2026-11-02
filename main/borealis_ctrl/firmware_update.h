#pragma once

#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// -------------------------------------------------------------------------
// Firmware updates
//
// A new image is streamed into the OTA slot that isn't running, checked
// (right chip, this project, signed with our key — see sdkconfig.defaults),
// and made the boot slot. After the restart the new firmware is on
// probation: the bootloader rolls back to the previous one if it restarts
// before firmware_update_confirm() marks it good.
// -------------------------------------------------------------------------

/**
 * @brief Start receiving an image of @p image_size bytes.
 *
 * @return ESP_ERR_INVALID_STATE if an update is already in progress or has
 *         just been installed (until the restart),
 *         ESP_ERR_INVALID_SIZE if the image can't fit the OTA slot.
 *         @p err gets a message for the client on failure.
 */
esp_err_t firmware_update_begin(size_t image_size, char *err, size_t err_len);

/**
 * @brief Write the next part of the image. The image header is checked as
 *        soon as enough of it has arrived; a bad one aborts the update.
 */
esp_err_t firmware_update_write(const void *data, size_t len, char *err, size_t err_len);

/**
 * @brief Finish: verify the whole image (including its signature) and boot
 *        from it next time. @p version gets the new image's version.
 */
esp_err_t firmware_update_finish(char *version, size_t version_len, char *err, size_t err_len);

/** @brief Abandon an update in progress; the running firmware is untouched. */
void firmware_update_abort(void);

/** @brief Restart into the new firmware shortly (after a response is sent). */
void firmware_update_restart_soon(void);

/**
 * @brief Mark the running firmware good if it's on probation after an
 *        update. Call once it has proved it works: the HTTP API is up, so
 *        the app can reach it (and update it again).
 */
void firmware_update_confirm(void);

#ifdef __cplusplus
}
#endif
