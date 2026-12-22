#pragma once
#include "scene_engine.h"
#include "../scene_painting.h"

#ifdef __cplusplus
extern "C" {
#endif

// Palette use and defaults: see the descriptor in effect_painted.c (also
// served by GET /api/v1/engines).
extern const scene_engine_desc_t effect_painted_desc;

/**
 * @brief Give each panel its colour from the painting. Call after resetting
 * the context, before the first frame.
 */
void effect_painted_prepare(const scene_t *scene, scene_runtime_ctx_t *ctx,
                            const scene_painted_panel_t *panels, size_t count);

#ifdef __cplusplus
}
#endif
