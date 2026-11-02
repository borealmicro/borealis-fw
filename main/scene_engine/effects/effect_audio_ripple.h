#pragma once
#include "scene_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

// Parameters, palette use and defaults: see k_params and the descriptor in
// effect_audio_ripple.c (also served by GET /api/v1/engines).
extern const scene_engine_desc_t effect_audio_ripple_desc;

#ifdef __cplusplus
}
#endif
