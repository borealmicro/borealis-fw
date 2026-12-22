#include "effect_audio_spectrum.h"
#include "effect_util.h"
#include "../palette.h"
#include <nanoleaf_fw.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

// Audio spectrum algorithm:
//
// Each tile follows one frequency band: bass at the layout centroid, treble
// at the edges (or the reverse with bass_outside).
//
//   position  tiles ranked by distance from the centroid, spread evenly over
//             0 (centre) .. 1 (edge); equal distances share a position.
//             Ranking rather than raw distance uses every band on any
//             layout, however the distances bunch up.
//   band      position * (bands - 1), interpolated between the two nearest
//   env       that band's level, smoothed per tile (attack / release)
//   boost     beat_boost on a beat, then fades over 0.15 s
//   v         level_weight * env + boost
//   colour    palette sampled at the tile's position
//   brightness lerp(min_bright, max_bright, v ^ 2.2)
//
// As with audio_pulse, level_weight < 1 keeps the tiles from sitting near
// full brightness (band levels swing 0-1 many times a second) and leaves
// the top of the range for beats. Beats are tracked tempo beats while
// tempo tracking is locked, raw onsets above beat_threshold otherwise.
//
// ctx->tile_float[i] holds tile i's envelope, ctx->tile_state[i] its position
// (a float) and ctx->fx[0] the beat boost.

#define SPECTRUM_GAMMA        2.2f
#define SPECTRUM_BOOST_FADE_S 0.15f

// Parameters: read through these descriptors, and published by GET
// /api/v1/engines.
enum {
    P_MIN_BRIGHT,
    P_MAX_BRIGHT,
    P_ATTACK,
    P_RELEASE,
    P_LEVEL_WEIGHT,
    P_BEAT_BOOST,
    P_BEAT_THRESHOLD,
    P_TEMPO_SYNC,
    P_BASS_OUTSIDE,
};

static const scene_param_desc_t k_params[] = {
    [P_MIN_BRIGHT] = { "min_bright", "Minimum brightness",
        "Brightness when quiet or silent",
        PARAM_INT, 10.0f, 0.0f, 255.0f, 1.0f, "", true },
    [P_MAX_BRIGHT] = { "max_bright", "Maximum brightness",
        "Brightness at full level",
        PARAM_INT, 255.0f, 0.0f, 255.0f, 1.0f, "", true },
    [P_ATTACK] = { "attack", "Attack",
        "How quickly a tile rises with its band",
        PARAM_FLOAT, 0.03f, 0.01f, 0.5f, 0.01f, "s" },
    [P_RELEASE] = { "release", "Release",
        "How quickly a tile falls",
        PARAM_FLOAT, 0.25f, 0.05f, 2.0f, 0.05f, "s" },
    [P_LEVEL_WEIGHT] = { "level_weight", "Loudness range",
        "How bright a band alone can make its tile; the rest is kept for beats",
        PARAM_FLOAT, 0.6f, 0.0f, 1.0f, 0.05f, "" },
    [P_BEAT_BOOST] = { "beat_boost", "Beat boost",
        "Extra brightness on every tile on a beat",
        PARAM_FLOAT, 0.35f, 0.0f, 1.0f, 0.05f, "" },
    [P_BEAT_THRESHOLD] = { "beat_threshold", "Beat sensitivity",
        "Weakest onset that boosts before the tempo locks (higher = only strong hits)",
        PARAM_FLOAT, 1.5f, 1.0f, 10.0f, 0.1f, "" },
    [P_TEMPO_SYNC] = { "tempo_sync", "Sync to tempo",
        "Once a steady tempo is found, react to the beat itself rather than every onset",
        PARAM_BOOL, 1.0f, 0.0f, 1.0f, 1.0f, "" },
    [P_BASS_OUTSIDE] = { "bass_outside", "Bass outside",
        "Put bass at the edges and treble in the centre",
        PARAM_BOOL, 0.0f, 0.0f, 1.0f, 1.0f, "" },
};

typedef struct {
    float    dist;
    uint16_t tile;
} ranked_t;

static int by_distance(const void *a, const void *b)
{
    const ranked_t *p = a, *q = b;
    if (p->dist != q->dist) return p->dist < q->dist ? -1 : 1;
    return (int)p->tile - (int)q->tile;
}

_Static_assert(SCENE_TILE_STATE_BYTES >= sizeof(float), "tile_state holds a position");

// Work out each tile's position, 0 in the centre to 1 at the edge. Only when
// the scene starts: the engine starts it afresh when the tiles change.
static bool rank_tiles(const nanoleaf_network_t *net, scene_runtime_ctx_t *ctx)
{
    ranked_t *ranked = malloc((net->count + 1) * sizeof(*ranked));
    if (ranked == NULL) return false;

    float cx, cy;
    effect_layout_centroid(net, &cx, &cy);
    for (int i = 0; i < net->count; i++) {
        const nanoleaf_tile_t *t = &net->tiles[i];
        float dx = t->x - cx, dy = t->y - cy;
        ranked[i].dist = t->positioned ? sqrtf(dx * dx + dy * dy) : 0.0f;
        ranked[i].tile = (uint16_t)i;
    }
    qsort(ranked, net->count, sizeof(*ranked), by_distance);

    // Number the distinct distances (within 1 cm counts as equal), so they
    // spread evenly over 0..1.
    int   level = -1;
    float group_d = 0.0f;
    for (int i = 0; i < net->count; i++) {
        if (i == 0 || ranked[i].dist - group_d >= 0.01f) { level++; group_d = ranked[i].dist; }
        ranked[i].dist = (float)level;
    }
    for (int i = 0; i < net->count; i++) {
        float pos = level > 0 ? ranked[i].dist / (float)level : 0.0f;
        memcpy(ctx->tile_state[ranked[i].tile], &pos, sizeof(pos));
    }
    free(ranked);
    return true;
}

static esp_err_t effect_audio_spectrum_update(const scene_t *scene, scene_runtime_ctx_t *ctx, uint32_t ts_ms)
{
    (void)ts_ms;

    int32_t min_b   = scene_param_int(scene, &k_params[P_MIN_BRIGHT]);
    int32_t max_b   = scene_param_int(scene, &k_params[P_MAX_BRIGHT]);
    float   attack  = scene_param_float(scene, &k_params[P_ATTACK]);
    float   release = scene_param_float(scene, &k_params[P_RELEASE]);
    float   weight  = scene_param_float(scene, &k_params[P_LEVEL_WEIGHT]);
    float   boost_a = scene_param_float(scene, &k_params[P_BEAT_BOOST]);
    float   min_str = scene_param_float(scene, &k_params[P_BEAT_THRESHOLD]);
    bool    sync    = scene_param_bool(scene, &k_params[P_TEMPO_SYNC]);
    bool    invert  = scene_param_bool(scene, &k_params[P_BASS_OUTSIDE]);

    const float frame_s = 1.0f / SCENE_ENGINE_FPS_DEFAULT;
    const audio_snapshot_t *au = &ctx->audio;
    bool live = au->active && !au->silent;

    // Beat boost
    float boost = ctx->fx[0] * (1.0f - effect_env_coef(SPECTRUM_BOOST_FADE_S, frame_s));
    bool tracked = sync && au->tempo_bpm > 0.0f;
    bool beat = tracked ? ctx->audio_tempo_beat
                        : ctx->audio_beat && au->last_beat_strength >= min_str;
    if (live && beat) boost = 1.0f;
    ctx->fx[0] = boost;

    const nanoleaf_network_t *net = nanoleaf_get_network();
    if (ctx->frame_count == 0 && !rank_tiles(net, ctx)) return ESP_ERR_NO_MEM;

    float a_c = effect_env_coef(attack, frame_s), r_c = effect_env_coef(release, frame_s);

    for (int i = 0; i < net->count; i++) {
        const nanoleaf_tile_t *t = &net->tiles[i];

        float pos;
        memcpy(&pos, ctx->tile_state[i], sizeof(pos));
        if (invert) pos = 1.0f - pos;

        float band_f = pos * (float)(AUDIO_ENGINE_BANDS - 1);
        int   b0 = (int)band_f;
        int   b1 = b0 + 1 < AUDIO_ENGINE_BANDS ? b0 + 1 : b0;
        float fr = band_f - (float)b0;
        float target = live ? au->bands[b0] * (1.0f - fr) + au->bands[b1] * fr : 0.0f;

        float env = ctx->tile_float[i];
        env += (target - env) * (target > env ? a_c : r_c);
        ctx->tile_float[i] = env;

        float v = weight * env + boost_a * boost;
        v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);

        float bri_f = (float)min_b + powf(v, SPECTRUM_GAMMA) * (float)(max_b - min_b);
        uint8_t bri = (uint8_t)(bri_f < 0 ? 0 : (bri_f > 255 ? 255 : bri_f));
        palette_color_t c = palette_sample(scene, pos, false);

        esp_err_t err = scene_write_tile(t->short_id, c.r, c.g, c.b, bri);
        if (err != ESP_OK) return err;
    }

    return ESP_OK;
}

static const uint8_t k_default_palette[][3] = {
    { 255,  20,   0 },
    { 255, 120,   0 },
    { 255, 220,   0 },
    {   0, 220,  90 },
    {   0, 160, 255 },
    { 150,  50, 255 },
};

const scene_engine_desc_t effect_audio_spectrum_desc = {
    .engine_type           = "audio_spectrum",
    .name                  = "Spectrum",
    .description           = "Each tile follows one frequency band: bass in the centre, treble at the edges. Uses the microphone.",
    .uses_audio            = true,
    .palette_min           = 1,
    .palette_max           = 8,
    .palette_hint          = "First colour for bass, last for treble",
    .default_palette       = k_default_palette,
    .default_palette_count = SCENE_ARRAY_LEN(k_default_palette),
    .params                = k_params,
    .param_count           = SCENE_ARRAY_LEN(k_params),
    .update                = effect_audio_spectrum_update,
};
