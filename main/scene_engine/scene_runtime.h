#pragma once

#include "esp_err.h"
#include "scene_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Reset the runtime context for a newly activated scene.
 *
 * Copies per-tile phase offsets from the tile network and zeroes all state.
 * Only the engine task may call it.
 */
esp_err_t scene_runtime_reset(scene_runtime_ctx_t *ctx);

#ifdef __cplusplus
}
#endif
