#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// The light's user-facing name, stored on the device so every client shows
// the same one: the app and Home Assistant read it from the HTTP API, mDNS
// advertises it as the service instance name, and Matter carries it as the
// Basic Information NodeLabel.

// Longest name in bytes (UTF-8) — Matter's NodeLabel limit.
#define DEVICE_NAME_MAX 32

/**
 * @brief Load the stored name, or make the default ("Borealis" plus the last
 * four hex digits of the Wi-Fi MAC). Call once at boot, before anything reads
 * the name.
 */
void device_name_init(void);

/**
 * @brief The light's stable ID: its Wi-Fi MAC as 12 lower-case hex digits.
 *
 * Unlike the IP address or name it never changes, so clients identify the
 * light by it (mDNS TXT "id", and "id" in the HTTP API). Valid after
 * device_name_init().
 */
const char *device_id_get(void);

/** @brief Copy the current name into out (always NUL-terminated). */
void device_name_get(char *out, size_t out_len);

/**
 * @brief Set and persist the name; an empty name restores the default.
 *
 * Leading and trailing spaces are trimmed. Listeners are called after a
 * change, with no lock held.
 *
 * @return ESP_OK (also when unchanged), or ESP_ERR_INVALID_ARG if the name is
 * longer than DEVICE_NAME_MAX bytes or contains control characters.
 */
esp_err_t device_name_set(const char *name);

/** @brief Whether the name is the default one, never set by the user. */
bool device_name_is_default(void);

typedef void (*device_name_listener_t)(const char *name);

#define DEVICE_NAME_MAX_LISTENERS 2

/** @brief Call cb with the new name whenever it changes. */
void device_name_add_listener(device_name_listener_t cb);

#ifdef __cplusplus
}
#endif
