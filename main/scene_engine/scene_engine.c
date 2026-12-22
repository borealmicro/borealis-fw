#include "scene_engine.h"
#include "scene_registry.h"
#include "scene_runtime.h"
#include "nanoleaf_fw.h"
#include "board.h"
#include "effects/effect_gradient_wave.h"
#include "effects/effect_fireplace.h"
#include "effects/effect_sparkle.h"
#include "effects/effect_pulse.h"
#include "effects/effect_painted.h"
#include "effects/effect_audio_pulse.h"
#include "effects/effect_audio_ripple.h"
#include "effects/effect_audio_spectrum.h"
#include "audio_engine_fw.h"
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs.h>
#include <stdlib.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

static const char *TAG = "scene_engine";

// -------------------------------------------------------------------------
// Engine dispatch table
// -------------------------------------------------------------------------

// Every effect, in the order GET /api/v1/engines lists them. To add an
// effect, define its descriptor in its source file and add it here; clients
// discover it (name, palette use, parameters) from the API.
static const scene_engine_desc_t *const k_engines[] = {
    &effect_gradient_wave_desc,
    &effect_fireplace_desc,
    &effect_sparkle_desc,
    &effect_pulse_desc,
    &effect_painted_desc,
    &effect_audio_pulse_desc,
    &effect_audio_ripple_desc,
    &effect_audio_spectrum_desc,
};

const scene_engine_desc_t *scene_engine_find_engine(const char *engine_type)
{
    for (size_t i = 0; i < sizeof(k_engines) / sizeof(k_engines[0]); i++) {
        if (strcmp(k_engines[i]->engine_type, engine_type) == 0)
            return k_engines[i];
    }
    return NULL;
}

const scene_engine_desc_t *const *scene_engine_get_engines(size_t *count)
{
    *count = sizeof(k_engines) / sizeof(k_engines[0]);
    return k_engines;
}

const scene_param_desc_t *scene_engine_find_param(const scene_engine_desc_t *engine, const char *name)
{
    for (int i = 0; i < engine->param_count; i++) {
        if (strcmp(engine->params[i].name, name) == 0) return &engine->params[i];
    }
    return NULL;
}

// -------------------------------------------------------------------------
// Engine global state
// -------------------------------------------------------------------------

static scene_t           s_active_scene;
static bool              s_has_active_scene    = false;
// The active scene's painting, if its engine is painted. Guarded by
// s_active_mutex, like s_active_scene.
static EXT_RAM_BSS_ATTR scene_painted_panel_t s_active_painting[NANOLEAF_MAX_TILES];
static size_t            s_active_painting_count = 0;
static EXT_RAM_BSS_ATTR scene_runtime_ctx_t s_runtime_ctx; // the engine task's
// Asks the engine task to start s_runtime_ctx afresh. Only it touches the
// context, so a reset never lands in the middle of a frame.
static volatile bool       s_ctx_stale = true;
static SemaphoreHandle_t s_active_mutex;

// Set while the status display shows setup progress on the tiles.
static volatile bool     s_output_suspended    = false;
// False until the saved colour or scene is loaded (scene_engine_start_output()),
// so the tiles don't show the built-in default, full-brightness warm white,
// between discovery and the restore.
static volatile bool     s_output_started      = false;

static float             s_measured_fps        = 0.0f;
static uint32_t          s_active_scene_id     = 0;
static volatile bool     s_active_uses_audio   = false;
static bool              s_active_painted      = false; // under s_active_mutex
static uint32_t          s_tiles_generation    = 0;  // engine task only

// Power and brightness — written from any task, read from the engine task.
// uint8_t and bool reads/writes are atomic on Xtensa/RISC-V so no mutex needed.
static volatile bool    s_power      = true;
static volatile uint8_t s_brightness = 255;

// Direct colour — the static colour shown when no scene is active.
// Restored to tiles whenever a scene is deactivated.
static uint8_t s_direct_r = 255;
static uint8_t s_direct_g = 240;
static uint8_t s_direct_b = 200;

// Fired after power/brightness/color/scene changes so other layers (the
// Matter attribute bridge, auto-brightness) can follow them.
static scene_engine_notify_fn_t s_notify_cbs[SCENE_ENGINE_MAX_NOTIFY_CBS];
static uint8_t                  s_notify_cb_count = 0;

static void notify_state_change(void)
{
    for (uint8_t i = 0; i < s_notify_cb_count; i++) {
        s_notify_cbs[i]();
    }
}

// -------------------------------------------------------------------------
// What the light shows, kept across restarts
//
// The direct colour and the running scene are saved to NVS a moment after
// they last change (dragging the colour wheel sends many colours a second;
// only the last needs writing) and restored at boot by scene_engine_restore().
// -------------------------------------------------------------------------

#define STATE_NVS_NAMESPACE "brl_state"
#define STATE_NVS_KEY       "shown"
#define STATE_SAVE_DELAY_US (2 * 1000 * 1000)

typedef struct {
    uint8_t  r, g, b;
    uint32_t scene_id; // 0: the direct colour
} saved_state_t;

static esp_timer_handle_t s_save_timer = NULL;

static void save_state_cb(void *arg)
{
    saved_state_t state = {
        .r = s_direct_r, .g = s_direct_g, .b = s_direct_b,
        .scene_id = s_has_active_scene ? s_active_scene_id : 0,
    };
    nvs_handle_t h;
    if (nvs_open(STATE_NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, STATE_NVS_KEY, &state, sizeof(state)) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static void schedule_save(void)
{
    if (s_save_timer == NULL) {
        const esp_timer_create_args_t args = { .callback = save_state_cb, .name = "scene_save" };
        if (esp_timer_create(&args, &s_save_timer) != ESP_OK) return;
    }
    esp_timer_stop(s_save_timer); // restart the delay; fails harmlessly if not running
    esp_timer_start_once(s_save_timer, STATE_SAVE_DELAY_US);
}

// -------------------------------------------------------------------------
// Realtime mode state (see scene_engine.h)
//
// Written by the DDP task and by whoever changes the scene or colour, read by
// the engine task. Transitions happen under s_rt_lock.
// -------------------------------------------------------------------------

static portMUX_TYPE      s_rt_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool     s_realtime        = false; // showing a stream
static volatile bool     s_rt_blocked      = false; // taken back by a person; ignore the stream until it pauses
static volatile uint32_t s_rt_last_ms      = 0;     // last stream data
static uint8_t           s_rt_pending[NANOLEAF_MAX_TILES * 3]; // newest frame, under s_rt_lock
static size_t            s_rt_pending_pixels = 0;
static bool              s_rt_has_pending  = false;
// Engine task only:
static uint8_t           s_rt_shown[NANOLEAF_MAX_TILES * 3]; // frame on the tiles
static size_t            s_rt_shown_pixels = 0;
static uint16_t          s_rt_map[NANOLEAF_MAX_TILES];      // pixel -> index in the network
static size_t            s_rt_map_count    = 0;
static bool              s_rt_dirty        = false; // s_rt_shown not yet on the tiles
static int               s_rt_last_bri     = -1;
// Set by any task, cleared by the engine task:
static volatile bool     s_rt_redraw       = false; // rebuild the map and rewrite every tile
static volatile bool     s_rt_new_stream   = false; // don't show the last stream's frame

static inline uint32_t clock_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

#define ENGINE_TASK_STACK     BOARD_STACK(4096)
#define ENGINE_TASK_PRIORITY     7
#define ENGINE_FPS           SCENE_ENGINE_FPS_DEFAULT
#define ENGINE_FRAME_MS      (1000u / ENGINE_FPS)

// The mic runs only while an audio-reactive scene is active and the lights
// are on. Call after any change to the active scene or power state.
static void update_mic(void)
{
    audio_engine_set_enabled(s_power && s_has_active_scene && s_active_uses_audio && !s_realtime);
}

// Defined here (before first use) rather than near scene_write_tile so that
// scene_engine_deactivate and scene_engine_set_color can call it.
static inline uint8_t apply_global(uint8_t brightness)
{
    if (!s_power) return 0;
    return (uint8_t)((uint16_t)brightness * s_brightness / 255u);
}

// Show the direct colour (or black when off) on all tiles. Used whenever the
// engine task isn't drawing a scene, since then nothing else refreshes them.
static void write_direct(void)
{
    if (!s_output_started || s_output_suspended || s_realtime) return;
    if (nanoleaf_tile_lock()) {
        nanoleaf_set_all(s_direct_r, s_direct_g, s_direct_b, 0, apply_global(255));
        nanoleaf_tile_unlock();
    }
}

// -------------------------------------------------------------------------
// Realtime mode
// -------------------------------------------------------------------------

// Milliseconds since the last stream data. Signed: another task may have
// stamped s_rt_last_ms after the caller read the clock.
static inline int32_t rt_idle_ms(uint32_t now)
{
    return (int32_t)(now - s_rt_last_ms);
}

// Leave realtime mode. `blocked`: a person changed the scene or colour, so
// ignore the stream until it pauses. `only_if_idle`: only if the stream has
// paused (checked under the lock, so a packet arriving meanwhile wins).
// Returns whether a stream was showing.
static bool realtime_stop_ex(bool blocked, bool only_if_idle)
{
    taskENTER_CRITICAL(&s_rt_lock);
    if (only_if_idle && rt_idle_ms(clock_ms()) <= SCENE_REALTIME_TIMEOUT_MS) {
        taskEXIT_CRITICAL(&s_rt_lock);
        return false;
    }
    bool was = s_realtime;
    s_realtime = false;
    s_rt_has_pending = false;
    if (!blocked)  s_rt_blocked = false;
    else if (was)  s_rt_blocked = true; // already blocked stays blocked
    taskEXIT_CRITICAL(&s_rt_lock);

    if (was) {
        ESP_LOGI(TAG, "Realtime ended%s", blocked ? " (taken over)" : "");
        update_mic();
        // With a scene, the engine task draws it on its next frame.
        if (!blocked && !s_has_active_scene) write_direct();
    }
    return was;
}

static bool realtime_stop(bool blocked)
{
    return realtime_stop_ex(blocked, false);
}

// Record stream activity; enter realtime mode unless a person took over.
static void realtime_touch(const uint8_t *rgb, size_t pixels)
{
    uint32_t now = clock_ms();
    bool entered = false;

    taskENTER_CRITICAL(&s_rt_lock);
    if (s_rt_blocked && rt_idle_ms(now) > SCENE_REALTIME_TIMEOUT_MS) s_rt_blocked = false;
    s_rt_last_ms = now;
    if (!s_rt_blocked) {
        if (!s_realtime) {
            s_realtime  = true;
            s_rt_redraw = true; // the tiles show something else: rewrite them all
            s_rt_new_stream = true;
            entered = true;
        }
        if (rgb != NULL) {
            if (pixels > NANOLEAF_MAX_TILES) pixels = NANOLEAF_MAX_TILES;
            memcpy(s_rt_pending, rgb, pixels * 3);
            s_rt_pending_pixels = pixels;
            s_rt_has_pending = true;
        }
    }
    taskEXIT_CRITICAL(&s_rt_lock);

    if (entered) {
        ESP_LOGI(TAG, "Realtime started");
        update_mic();
    }
}

// Engine task: show the newest streamed frame. Only tiles whose colour or
// brightness changed are written; the serial bus is the bottleneck.
static void draw_realtime(void)
{
    bool fresh = false;
    taskENTER_CRITICAL(&s_rt_lock);
    if (s_rt_has_pending) {
        memcpy(s_rt_shown, s_rt_pending, s_rt_pending_pixels * 3);
        s_rt_shown_pixels = s_rt_pending_pixels;
        s_rt_has_pending = false;
        fresh = true;
    }
    bool new_stream = s_rt_new_stream;
    s_rt_new_stream = false;
    taskEXIT_CRITICAL(&s_rt_lock);
    if (new_stream && !fresh) s_rt_shown_pixels = 0;
    if (fresh) s_rt_dirty = true;

    int bri = apply_global(255);
    if (!s_rt_dirty && !s_rt_redraw && bri == s_rt_last_bri) return;

    if (!nanoleaf_tile_lock()) return; // try again next frame
    bool redraw = s_rt_redraw;
    const nanoleaf_network_t *net = nanoleaf_get_network();
    if (redraw) s_rt_map_count = scene_engine_pixel_order(net, s_rt_map, NANOLEAF_MAX_TILES);
    for (size_t i = 0; i < s_rt_map_count; i++) {
        uint8_t r = 0, g = 0, b = 0; // pixels the sender doesn't fill are black
        if (i < s_rt_shown_pixels) {
            r = s_rt_shown[i * 3];
            g = s_rt_shown[i * 3 + 1];
            b = s_rt_shown[i * 3 + 2];
        }
        uint16_t id = net->tiles[s_rt_map[i]].short_id;
        if (redraw) nanoleaf_set_tile(id, r, g, b, (uint8_t)bri);
        else        nanoleaf_update_tile(id, r, g, b, (uint8_t)bri);
    }
    nanoleaf_tile_unlock();
    if (redraw) s_rt_redraw = false;
    s_rt_dirty    = false;
    s_rt_last_bri = bri;
}

// -------------------------------------------------------------------------
// Engine task
// -------------------------------------------------------------------------

static void scene_engine_task(void *arg)
{
    (void)arg;

    // Use 64-bit µs timestamps for drift-free frame scheduling.
    int64_t  next_frame_us = esp_timer_get_time();
    uint32_t last_frame_ms = (uint32_t)(next_frame_us / 1000);

    while (true) {
        // Drift-free sleep: advance next_frame_us by exactly one frame period.
        next_frame_us += (int64_t)ENGINE_FRAME_MS * 1000;
        int64_t now_us = esp_timer_get_time();
        if (next_frame_us > now_us) {
            int64_t sleep_us = next_frame_us - now_us;
            if (sleep_us > 1000) // skip tiny sleeps
                vTaskDelay(pdMS_TO_TICKS(sleep_us / 1000));
        } else if (now_us - next_frame_us > 500000) {
            // We've fallen more than 500 ms behind (e.g. after long blockage).
            // Re-anchor to now to prevent a burst of catch-up frames.
            next_frame_us = now_us;
        }

        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

        // FPS measurement — exponential moving average (alpha = 0.1)
        uint32_t dt = now_ms - last_frame_ms;
        if (dt > 0) {
            float inst_fps = 1000.0f / (float)dt;
            s_measured_fps = s_measured_fps * 0.9f + inst_fps * 0.1f;
        }
        last_frame_ms = now_ms;

        // Realtime mode ends once the stream pauses.
        if ((s_realtime || s_rt_blocked) && rt_idle_ms(now_ms) > SCENE_REALTIME_TIMEOUT_MS) {
            realtime_stop_ex(false, true);
        }

        if (!s_output_started || s_output_suspended) continue;

        // Tiles plugged in, unplugged or rediscovered: per-tile effect state
        // no longer matches, so start the scene afresh. Without a scene,
        // nothing else would paint new tiles the direct colour.
        uint32_t tiles_gen = nanoleaf_get_generation();
        if (tiles_gen != s_tiles_generation) {
            s_tiles_generation = tiles_gen;
            s_rt_redraw = true;
            s_ctx_stale = true;
            if (!s_has_active_scene) write_direct();
        }

        if (s_realtime) {
            draw_realtime();
            continue;
        }

        // Snapshot active scene under mutex
        bool     has_scene = false;
        scene_t  scene_snap;

        if (xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(5)) == pdTRUE) {
            has_scene = s_has_active_scene;
            if (has_scene) {
                scene_snap = s_active_scene;
                if (s_ctx_stale) {
                    s_ctx_stale = false;
                    scene_runtime_reset(&s_runtime_ctx);
                    s_runtime_ctx.start_time_ms = now_ms; // not after this frame's time
                    if (s_active_painted) {
                        effect_painted_prepare(&scene_snap, &s_runtime_ctx,
                                               s_active_painting, s_active_painting_count);
                    }
                }
            }
            xSemaphoreGive(s_active_mutex);
        }

        if (!has_scene) continue;

        const scene_engine_desc_t *engine = scene_engine_find_engine(scene_snap.engine_type);
        if (engine == NULL) {
            ESP_LOGW(TAG, "Unknown engine type '%s' for scene %lu",
                     scene_snap.engine_type, (unsigned long)scene_snap.scene_id);
            continue;
        }

        if (engine->uses_audio) {
            scene_runtime_ctx_t *ctx = &s_runtime_ctx;
            audio_engine_get_snapshot(&ctx->audio);
            // Beats arrive every 16 ms hop but frames only every 33 ms, so
            // compare counts rather than sampling a per-hop flag. The first
            // frame after activation only records the current count.
            ctx->audio_beat = ctx->frame_count > 0 && ctx->audio.beat_count != ctx->audio_beats_seen;
            ctx->audio_beats_seen = ctx->audio.beat_count;
            ctx->audio_tempo_beat = ctx->frame_count > 0 &&
                                    ctx->audio.tempo_beat_count != ctx->audio_tempo_beats_seen;
            ctx->audio_tempo_beats_seen = ctx->audio.tempo_beat_count;
        }

        // Acquire tile bus before writing hardware
        if (!nanoleaf_tile_lock()) {
            if (!nanoleaf_is_discovering())
                ESP_LOGW(TAG, "Could not acquire tile mutex — skipping frame");
            continue;
        }

        esp_err_t err = engine->update(&scene_snap, &s_runtime_ctx, now_ms);
        nanoleaf_tile_unlock();

        if (err != ESP_OK)
            ESP_LOGD(TAG, "Effect update returned %s", esp_err_to_name(err));

        s_runtime_ctx.frame_count++;
    }
}

// -------------------------------------------------------------------------
// Public API
// -------------------------------------------------------------------------

esp_err_t scene_engine_init(void)
{
    s_active_mutex = xSemaphoreCreateMutex();
    if (s_active_mutex == NULL) return ESP_ERR_NO_MEM;

    esp_err_t err = scene_registry_init();
    if (err != ESP_OK) return err;

    BaseType_t ret = xTaskCreate(scene_engine_task, "scene_eng",
                                 ENGINE_TASK_STACK, NULL, ENGINE_TASK_PRIORITY, NULL);
    if (ret != pdPASS) return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "Scene engine started at %d FPS target", ENGINE_FPS);
    return ESP_OK;
}

esp_err_t scene_engine_activate(uint32_t scene_id)
{
    if (s_active_mutex == NULL) return ESP_ERR_INVALID_STATE;
    if (!scene_registry_find(scene_id)) return ESP_ERR_NOT_FOUND;
    realtime_stop(true);
    if (xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    // Copied straight into the active slot, which the mutex guards.
    esp_err_t err = scene_registry_get(scene_id, &s_active_scene);
    if (err != ESP_OK) {
        xSemaphoreGive(s_active_mutex);
        ESP_LOGW(TAG, "activate: scene %lu not found", (unsigned long)scene_id);
        return err;
    }

    const scene_engine_desc_t *engine = scene_engine_find_engine(s_active_scene.engine_type);
    s_has_active_scene  = true;
    s_active_scene_id   = scene_id;
    s_active_uses_audio = engine != NULL && engine->uses_audio;
    s_active_painted    = engine != NULL && engine->per_panel;
    s_active_painting_count = s_active_painted
        ? scene_registry_get_painting(scene_id, s_active_painting, NANOLEAF_MAX_TILES) : 0;
    s_ctx_stale = true;

    xSemaphoreGive(s_active_mutex);
    update_mic();

    ESP_LOGI(TAG, "Scene %lu '%s' activated", (unsigned long)scene_id, s_active_scene.name);
    schedule_save();
    notify_state_change();
    return ESP_OK;
}

esp_err_t scene_engine_deactivate(void)
{
    if (s_active_mutex == NULL) return ESP_ERR_INVALID_STATE;
    realtime_stop(true);
    if (xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(100)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    s_has_active_scene = false;
    s_active_scene_id  = 0;
    xSemaphoreGive(s_active_mutex);
    update_mic();

    // Restore direct colour to tiles so they don't freeze on the last scene frame.
    write_direct();

    ESP_LOGI(TAG, "Scene engine deactivated");
    schedule_save();
    notify_state_change();
    return ESP_OK;
}

void scene_engine_start_output(void)
{
    s_output_started = true;
    // The engine task picks up the tile generation and draws a running
    // scene; the direct colour needs writing.
    s_rt_redraw = true;
    if (!s_has_active_scene) write_direct();
}

void scene_engine_set_output_suspended(bool suspended)
{
    s_output_suspended = suspended;
    if (!suspended) s_rt_redraw = true; // a stream overwrites the status display
    // A running scene resumes on its next frame; the direct colour needs
    // writing back.
    if (!suspended && !s_has_active_scene) write_direct();
}

void scene_engine_realtime_frame(const uint8_t *rgb, size_t pixels)
{
    realtime_touch(rgb, pixels);
}

void scene_engine_realtime_keepalive(void)
{
    realtime_touch(NULL, 0);
}

bool scene_engine_realtime_active(void)
{
    return s_realtime;
}

// Tiles whose centres are within this of the next one's are in one column.
// Positions add up from tile to tile, so equal ones differ slightly.
#define COLUMN_GAP_M 0.002f

typedef struct {
    float    x, y;
    uint16_t tile;
} pixel_t;

static int by_x(const void *a, const void *b)
{
    const pixel_t *p = a, *q = b;
    if (p->x != q->x) return p->x < q->x ? -1 : 1;
    return (int)p->tile - (int)q->tile;
}

static int by_y(const void *a, const void *b)
{
    const pixel_t *p = a, *q = b;
    if (p->y != q->y) return p->y < q->y ? -1 : 1;
    return (int)p->tile - (int)q->tile;
}

size_t scene_engine_pixel_order(const nanoleaf_network_t *net, uint16_t *tiles, size_t max)
{
    size_t n = net->count < NANOLEAF_MAX_TILES ? net->count : NANOLEAF_MAX_TILES;
    pixel_t *px = malloc((n + 1) * sizeof(*px)); // too big for the stack with 500
    if (px == NULL) return 0;

    size_t placed = 0;
    for (size_t i = 0; i < n; i++) {
        const nanoleaf_tile_t *t = &net->tiles[i];
        if (t->positioned) px[placed++] = (pixel_t){ t->x, t->y, (uint16_t)i };
    }
    qsort(px, placed, sizeof(*px), by_x);
    for (size_t from = 0, to; from < placed; from = to) {
        for (to = from + 1; to < placed && px[to].x - px[to - 1].x < COLUMN_GAP_M; to++) {}
        qsort(&px[from], to - from, sizeof(*px), by_y);
    }
    for (size_t i = 0; i < n; i++) {
        if (!net->tiles[i].positioned) px[placed++].tile = (uint16_t)i;
    }

    if (n > max) n = max;
    for (size_t i = 0; i < n; i++) tiles[i] = px[i].tile;
    free(px);
    return n;
}

uint32_t scene_engine_get_active_id(void)
{
    return s_active_scene_id;
}

float scene_engine_get_fps(void)
{
    return s_measured_fps;
}

void scene_engine_add_notify_cb(scene_engine_notify_fn_t cb)
{
    if (cb == NULL || s_notify_cb_count >= SCENE_ENGINE_MAX_NOTIFY_CBS) return;
    s_notify_cbs[s_notify_cb_count++] = cb;
}

// -------------------------------------------------------------------------
// Power and brightness
// -------------------------------------------------------------------------

void scene_engine_set_power(bool on)
{
    s_power = on;
    ESP_LOGI(TAG, "Power %s", on ? "on" : "off");
    update_mic();

    // When no scene is active the engine task never writes tiles, so apply
    // the change immediately: restore direct colour on power-on, blank on off.
    if (!s_has_active_scene) write_direct();

    notify_state_change();
}

bool scene_engine_get_power(void)
{
    return s_power;
}

void scene_engine_set_brightness(uint8_t brightness)
{
    s_brightness = brightness;
    ESP_LOGI(TAG, "Global brightness %u", brightness);

    // When no scene is active, re-apply the direct colour with the new scale.
    if (!s_has_active_scene && s_power) write_direct();

    notify_state_change();
}

uint8_t scene_engine_get_brightness(void)
{
    return s_brightness;
}

// -------------------------------------------------------------------------
// Tile write helpers
// -------------------------------------------------------------------------

esp_err_t scene_write_tile(uint16_t short_id,
                            uint8_t r, uint8_t g, uint8_t b,
                            uint8_t brightness)
{
    return nanoleaf_set_tile(short_id, r, g, b, apply_global(brightness));
}

esp_err_t scene_update_tile(uint16_t short_id,
                             uint8_t r, uint8_t g, uint8_t b,
                             uint8_t brightness)
{
    return nanoleaf_update_tile(short_id, r, g, b, apply_global(brightness));
}

esp_err_t scene_write_all(uint8_t r, uint8_t g, uint8_t b,
                           uint8_t w, uint8_t brightness)
{
    return nanoleaf_set_all(r, g, b, w, apply_global(brightness));
}

// -------------------------------------------------------------------------
// Direct colour control
// -------------------------------------------------------------------------

void scene_engine_set_color(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_active_mutex == NULL) return;
    realtime_stop(true);
    if (xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;

    s_direct_r = r;
    s_direct_g = g;
    s_direct_b = b;
    s_has_active_scene = false;
    s_active_scene_id  = 0;

    xSemaphoreGive(s_active_mutex);
    update_mic();

    // Write immediately so tiles update without waiting for the engine task.
    write_direct();

    schedule_save();
    notify_state_change();
}

bool scene_engine_restore(void)
{
    saved_state_t state;
    size_t len = sizeof(state);
    nvs_handle_t h;
    if (nvs_open(STATE_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;
    esp_err_t err = nvs_get_blob(h, STATE_NVS_KEY, &state, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(state)) return false;

    // The colour first, so stopping a restored scene goes back to it.
    s_direct_r = state.r;
    s_direct_g = state.g;
    s_direct_b = state.b;
    if (state.scene_id != 0 && scene_engine_activate(state.scene_id) == ESP_OK) {
        ESP_LOGI(TAG, "Restored scene %lu", (unsigned long)state.scene_id);
        return true;
    }
    // No scene, or it was deleted.
    scene_engine_set_color(state.r, state.g, state.b);
    ESP_LOGI(TAG, "Restored colour #%02X%02X%02X", state.r, state.g, state.b);
    return true;
}

void scene_engine_get_color(uint8_t *r, uint8_t *g, uint8_t *b)
{
    *r = s_direct_r;
    *g = s_direct_g;
    *b = s_direct_b;
}

void scene_engine_get_display_color(uint8_t *r, uint8_t *g, uint8_t *b)
{
    scene_engine_get_color(r, g, b);
    if (s_active_mutex == NULL || xSemaphoreTake(s_active_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return;

    if (s_has_active_scene && s_active_scene.palette_count > 0) {
        // The most vivid entry: highest chroma (max - min), then brightest.
        // An average would blend a multi-colour palette into a muddy grey,
        // and the first entry is often a dim "quiet" colour.
        int best = -1, best_score = -1;
        for (int i = 0; i < s_active_scene.palette_count; i++) {
            const uint8_t *c = s_active_scene.palette[i];
            int mx = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
            int mn = c[0] < c[1] ? (c[0] < c[2] ? c[0] : c[2]) : (c[1] < c[2] ? c[1] : c[2]);
            int score = (mx - mn) * 256 + mx;
            if (score > best_score) { best_score = score; best = i; }
        }
        *r = s_active_scene.palette[best][0];
        *g = s_active_scene.palette[best][1];
        *b = s_active_scene.palette[best][2];
    }
    xSemaphoreGive(s_active_mutex);
}
