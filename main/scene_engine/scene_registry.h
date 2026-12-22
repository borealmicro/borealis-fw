#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "scene_engine.h"
#include "scene_painting.h"

#ifdef __cplusplus
extern "C" {
#endif

// -------------------------------------------------------------------------
// Registry lifecycle
// -------------------------------------------------------------------------

/**
 * @brief Initialise the registry: load user scenes from NVS. Built-in scenes
 *        (IDs 1–SCENE_BUILTIN_ID_MAX) are a const table and always present.
 *
 * Must be called once before any other registry function.
 */
esp_err_t scene_registry_init(void);

// -------------------------------------------------------------------------
// Registration and deletion
// -------------------------------------------------------------------------

/**
 * @brief Register or update a user scene.
 *
 * If scene->scene_id == 0 a new ID is allocated (≥ SCENE_USER_ID_START).
 * The assigned ID is written back into scene->scene_id. The scene is
 * persisted to NVS immediately.
 *
 * Returns ESP_ERR_NO_MEM if the registry is full, or the NVS error if the
 * scene couldn't be saved (e.g. ESP_ERR_NVS_NOT_ENOUGH_SPACE); the registry
 * is then left unchanged.
 *
 * `painting` is the panel colours of a scene whose engine is per_panel. NULL
 * keeps the ones the scene already has. A scene of any other engine has none.
 */
esp_err_t scene_registry_register_user(scene_t *scene, const scene_painted_panel_t *painting,
                                       size_t painting_count);

/**
 * @brief Delete a user scene by ID.
 *
 * Returns ESP_ERR_INVALID_ARG if scene_id refers to a built-in scene.
 * Returns ESP_ERR_NOT_FOUND if the ID does not exist.
 */
esp_err_t scene_registry_delete(uint32_t scene_id);

// -------------------------------------------------------------------------
// Lookup and enumeration
// -------------------------------------------------------------------------

/**
 * @brief Find a scene by ID.
 *
 * Returns a pointer to the scene (a built-in in flash, or a user scene in
 * the registry's array, valid until the registry is modified). Returns NULL
 * if not found.
 */
const scene_t *scene_registry_find(uint32_t scene_id);

/**
 * @brief Copy a scene by ID into out, under the registry lock, so the copy
 *        can't be torn by a concurrent delete on another task.
 *
 * @return ESP_OK, or ESP_ERR_NOT_FOUND (or ESP_ERR_TIMEOUT).
 */
esp_err_t scene_registry_get(uint32_t scene_id, scene_t *out);

/**
 * @brief Read a scene's painting into out (at most max panels). It's only in
 *        NVS, not kept in memory.
 *
 * @return The number of panels, 0 if the scene has no painting.
 */
size_t scene_registry_get_painting(uint32_t scene_id, scene_painted_panel_t *out, size_t max);

/**
 * @brief Return the total number of registered scenes.
 */
uint32_t scene_registry_count(void);

/**
 * @brief Enumerate all registered scenes.
 *
 * The callback is invoked for each scene while the registry mutex is held.
 * Do not call any registry-mutating functions from the callback.
 */
typedef void (*scene_registry_foreach_fn)(const scene_t *scene, void *user);
void scene_registry_foreach(scene_registry_foreach_fn fn, void *user);

#ifdef __cplusplus
}
#endif
