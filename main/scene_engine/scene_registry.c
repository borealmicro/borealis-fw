#include "scene_registry.h"
#include <esp_log.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>


static const char *TAG = "scene_registry";

#define NVS_NAMESPACE        "brl_scenes"
#define NVS_KEY_NEXT_ID      "nid"
#define NVS_KEY_IDS          "ids"       // blob: uint32_t[]
#define NVS_SCENE_KEY_PREFIX "s"         // scene key = "s" + decimal ID (≤ 15 chars)
#define NVS_PAINTING_KEY_PREFIX "p"      // its painting, if any: scene_painted_panel_t[]

// -------------------------------------------------------------------------
// Internal state
// -------------------------------------------------------------------------

typedef struct {
    scene_t scenes[SCENE_REGISTRY_MAX_USER];   // user scenes only
    uint8_t count;
} registry_t;

static registry_t        s_registry;
static SemaphoreHandle_t s_mutex;
static uint32_t          s_next_user_id = SCENE_USER_ID_START;

// -------------------------------------------------------------------------
// NVS helpers
// -------------------------------------------------------------------------

// Remove stored parameters the scene's engine no longer has (e.g. the
// "brightness" parameter older firmware gave several effects), so they
// aren't reported by the API or sent back unchanged by an editing client,
// which the API would reject as unknown. The change is saved the next time
// the scene is.
static void drop_unknown_params(scene_t *s)
{
    const scene_engine_desc_t *eng = scene_engine_find_engine(s->engine_type);
    if (eng == NULL) return;
    uint8_t kept = 0;
    for (uint8_t i = 0; i < s->param_count; i++) {
        if (scene_engine_find_param(eng, s->params[i].name) == NULL) {
            ESP_LOGI(TAG, "Scene %lu: dropping unknown parameter '%s'",
                     (unsigned long)s->scene_id, s->params[i].name);
            continue;
        }
        s->params[kept++] = s->params[i];
    }
    s->param_count = kept;
}

static void nvs_scene_key(uint32_t scene_id, char *key_out, size_t key_max)
{
    // Key format: "s1000" — always fits in NVS 15-char limit
    snprintf(key_out, key_max, "%s%lu", NVS_SCENE_KEY_PREFIX, (unsigned long)scene_id);
}

static esp_err_t nvs_save_scene(nvs_handle_t h, const scene_t *s)
{
    char key[16];
    nvs_scene_key(s->scene_id, key, sizeof(key));
    // Store the scene as a raw blob of the scene_t struct.
    // This is simple, fast, and requires no JSON library in the registry path.
    return nvs_set_blob(h, key, s, sizeof(scene_t));
}

static esp_err_t nvs_load_scene(nvs_handle_t h, uint32_t scene_id, scene_t *out)
{
    char   key[16];
    size_t sz = sizeof(scene_t);
    nvs_scene_key(scene_id, key, sizeof(key));
    return nvs_get_blob(h, key, out, &sz);
}

static esp_err_t nvs_delete_scene(nvs_handle_t h, uint32_t scene_id)
{
    char key[16];
    nvs_scene_key(scene_id, key, sizeof(key));
    return nvs_erase_key(h, key);
}

static void nvs_painting_key(uint32_t scene_id, char *key_out, size_t key_max)
{
    snprintf(key_out, key_max, "%s%lu", NVS_PAINTING_KEY_PREFIX, (unsigned long)scene_id);
}

// Save the scene's painting, or drop one it no longer uses. NULL keeps it.
static esp_err_t nvs_save_painting(nvs_handle_t h, const scene_t *s,
                                   const scene_painted_panel_t *painting, size_t count)
{
    char key[16];
    nvs_painting_key(s->scene_id, key, sizeof(key));
    const scene_engine_desc_t *eng = scene_engine_find_engine(s->engine_type);
    if (eng == NULL || !eng->per_panel) {
        esp_err_t err = nvs_erase_key(h, key);
        return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
    }
    if (painting == NULL) return ESP_OK;
    return nvs_set_blob(h, key, painting, count * sizeof(*painting));
}

// Persist the list of user scene IDs and the next-ID counter.
static esp_err_t nvs_save_id_list(nvs_handle_t h)
{
    uint32_t ids[SCENE_REGISTRY_MAX_USER];
    int      cnt = 0;

    for (int i = 0; i < s_registry.count; i++)
        ids[cnt++] = s_registry.scenes[i].scene_id;

    esp_err_t err = nvs_set_blob(h, NVS_KEY_IDS, ids, (size_t)cnt * sizeof(uint32_t));
    if (err != ESP_OK) return err;
    return nvs_set_u32(h, NVS_KEY_NEXT_ID, s_next_user_id);
}

// -------------------------------------------------------------------------
// Registry mutation helpers (caller must hold s_mutex)
// -------------------------------------------------------------------------

static scene_t *registry_alloc(void)
{
    if (s_registry.count >= SCENE_REGISTRY_MAX_USER) return NULL;
    return &s_registry.scenes[s_registry.count++];
}

static scene_t *registry_find_id(uint32_t scene_id)
{
    for (int i = 0; i < s_registry.count; i++) {
        if (s_registry.scenes[i].scene_id == scene_id)
            return &s_registry.scenes[i];
    }
    return NULL;
}

static void registry_remove_idx(int idx)
{
    // Compact the array — ordering not guaranteed
    s_registry.scenes[idx] = s_registry.scenes[--s_registry.count];
}

// -------------------------------------------------------------------------
// Built-in scene definitions
// -------------------------------------------------------------------------

// Built-ins are const, so they live in flash and cost no RAM; the RAM array
// above holds user scenes only.

#define RGB(r, g, b)       { (r), (g), (b), 0 }
#define PF(n, v)           { .name = (n), .type = PARAM_FLOAT, .value = { .f = (v) } }
#define PI_(n, v)          { .name = (n), .type = PARAM_INT,   .value = { .i = (v) } }
#define PB(n, v)           { .name = (n), .type = PARAM_BOOL,  .value = { .b = (v) } }

static const scene_t k_builtins[] = {
    {
        .scene_id = 2, .name = "Rainbow Wave", .engine_type = "gradient_wave",
        .builtin = true,
        .palette = {
            RGB(255,   0,   0),                             // red
            RGB(255, 128,   0),                             // orange
            RGB(255, 255,   0),                             // yellow
            RGB(  0, 255,   0),                             // green
            RGB(  0, 128, 255),                             // blue
            RGB(128,   0, 255),                             // violet
        },
        .palette_count = 6,
        .params = { PF("speed", 0.08f), PF("scale", 1.0f), PF("direction_deg", 0.0f) },
        .param_count = 3,
    },
    {
        .scene_id = 3, .name = "Aurora", .engine_type = "gradient_wave",
        .builtin = true,
        .palette = {
            RGB(  0, 255, 170),                             // teal
            RGB(  0, 136, 255),                             // sky blue
            RGB(170,   0, 255),                             // violet
        },
        .palette_count = 3,
        .params = { PF("speed", 0.05f), PF("scale", 1.2f), PF("direction_deg", 30.0f) },
        .param_count = 3,
    },
    {
        .scene_id = 4, .name = "Fireplace", .engine_type = "fireplace",
        .builtin = true,
        .palette = {
            RGB(  0,   0,   0),                             // black
            RGB(180,  10,   0),                             // dark red
            RGB(255,  80,   0),                             // orange
            RGB(255, 200,   0),                             // yellow
            RGB(255, 255, 200),                             // warm white
        },
        .palette_count = 5,
        .params = { PF("speed", 1.0f) },
        .param_count = 1,
    },
    {
        .scene_id = 5, .name = "Sparkle", .engine_type = "sparkle",
        .builtin = true,
        .palette = {
            RGB(255, 255, 255),                             // white
            RGB(255, 180,   0),                             // gold
            RGB(  0, 200, 255),                             // cyan
            RGB(220,  60, 255),                             // violet
        },
        .palette_count = 4,
        .params = { PF("rate", 0.02f), PF("decay", 0.93f) },
        .param_count = 2,
    },
    {
        .scene_id = 6, .name = "Pulse", .engine_type = "pulse",
        .builtin = true,
        .palette = {
            RGB(  0, 100, 255),                             // deep blue
            RGB(  0, 200, 255),                             // cyan
        },
        .palette_count = 2,
        .params = { PF("speed", 0.2f), PI_("min_bright", 80), PI_("max_bright", 255), PB("radial", false) },
        .param_count = 4,
    },
    // Audio-reactive: the mic runs only while one of these is active.
    {
        .scene_id = 7, .name = "Music Pulse", .engine_type = "audio_pulse",
        .builtin = true,
        .palette = {                                        // quiet -> loud
            RGB( 32,   0,  64),                             // indigo
            RGB(255,  32, 128),                             // magenta
            RGB(255, 170,  60),                             // amber
        },
        .palette_count = 3,
    },
    {
        .scene_id = 8, .name = "Beat Ripple", .engine_type = "audio_ripple",
        .builtin = true,
        .palette = {                                        // one colour per beat, in turn
            RGB(  0, 200, 255),                             // cyan
            RGB(255,  32, 160),                             // magenta
            RGB(255, 170,   0),                             // amber
            RGB(140,  60, 255),                             // violet
        },
        .palette_count = 4,
    },
    {
        .scene_id = 9, .name = "Spectrum", .engine_type = "audio_spectrum",
        .builtin = true,
        .palette = {                                        // bass (centre) -> treble (edge)
            RGB(255,  20,   0),                             // red
            RGB(255, 120,   0),                             // orange
            RGB(255, 220,   0),                             // yellow
            RGB(  0, 220,  90),                             // green
            RGB(  0, 160, 255),                             // blue
            RGB(150,  50, 255),                             // violet
        },
        .palette_count = 6,
    },
};

#define BUILTIN_COUNT (sizeof(k_builtins) / sizeof(k_builtins[0]))

_Static_assert(BUILTIN_COUNT <= SCENE_BUILTIN_ID_MAX, "too many built-in scenes");

// Built-ins are declared by hand, so check them against their engine's
// descriptors once at boot: a misspelt parameter would otherwise be
// silently ignored.
static void builtin_check(void)
{
    for (size_t i = 0; i < BUILTIN_COUNT; i++) {
        const scene_t *s = &k_builtins[i];
        const scene_engine_desc_t *eng = scene_engine_find_engine(s->engine_type);
        if (eng == NULL) {
            ESP_LOGE(TAG, "Built-in scene %lu: unknown engine '%s'", (unsigned long)s->scene_id, s->engine_type);
            continue;
        }
        if (s->palette_count < eng->palette_min || s->palette_count > eng->palette_max)
            ESP_LOGE(TAG, "Built-in scene %lu: palette of %d, engine allows %d-%d", (unsigned long)s->scene_id,
                     s->palette_count, eng->palette_min, eng->palette_max);
        for (int j = 0; j < s->param_count; j++) {
            if (scene_engine_find_param(eng, s->params[j].name) == NULL)
                ESP_LOGE(TAG, "Built-in scene %lu: unknown parameter '%s'", (unsigned long)s->scene_id,
                         s->params[j].name);
        }
    }
}

static const scene_t *builtin_find(uint32_t scene_id)
{
    for (size_t i = 0; i < BUILTIN_COUNT; i++) {
        if (k_builtins[i].scene_id == scene_id) return &k_builtins[i];
    }
    return NULL;
}

// -------------------------------------------------------------------------
// Public API
// -------------------------------------------------------------------------

esp_err_t scene_registry_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) return ESP_ERR_NO_MEM;

    memset(&s_registry, 0, sizeof(s_registry));
    builtin_check();

    // Load user scenes from NVS
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        // No NVS data yet — first boot
        ESP_LOGI(TAG, "No user scenes in NVS (first boot)");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS open failed: %s — user scenes unavailable", esp_err_to_name(err));
        return ESP_OK;
    }

    nvs_get_u32(h, NVS_KEY_NEXT_ID, &s_next_user_id);
    if (s_next_user_id < SCENE_USER_ID_START) s_next_user_id = SCENE_USER_ID_START;

    // Load list of user scene IDs
    uint32_t ids[SCENE_REGISTRY_MAX_USER] = {0};
    size_t   ids_sz = sizeof(ids);
    err = nvs_get_blob(h, NVS_KEY_IDS, ids, &ids_sz);
    if (err == ESP_OK) {
        int id_count = (int)(ids_sz / sizeof(uint32_t));
        for (int i = 0; i < id_count; i++) {
            if (ids[i] < SCENE_USER_ID_START) continue;
            scene_t tmp = {0};
            if (nvs_load_scene(h, ids[i], &tmp) == ESP_OK) {
                tmp.builtin = false; // safety: never trust builtin flag from NVS
                drop_unknown_params(&tmp);
                scene_t *slot = registry_alloc();
                if (slot) {
                    *slot = tmp;
                    ESP_LOGI(TAG, "Loaded user scene %lu: %s", (unsigned long)tmp.scene_id, tmp.name);
                }
            }
        }
    }

    nvs_close(h);
    ESP_LOGI(TAG, "Registry ready: %d built-in, %d user scene(s)", (int)BUILTIN_COUNT, s_registry.count);
    return ESP_OK;
}

esp_err_t scene_registry_register_user(scene_t *scene, const scene_painted_panel_t *painting,
                                       size_t painting_count)
{
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    if (scene->scene_id == 0) {
        scene->scene_id = s_next_user_id++;
    } else if (scene->scene_id <= SCENE_BUILTIN_ID_MAX) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_INVALID_ARG;
    }
    scene->builtin = false;

    scene_t *slot = registry_find_id(scene->scene_id);
    bool     added = slot == NULL;
    scene_t  previous;
    if (added) {
        slot = registry_alloc();
        if (slot == NULL) {
            xSemaphoreGive(s_mutex);
            return ESP_ERR_NO_MEM;
        }
    } else {
        previous = *slot;
    }
    *slot = *scene;

    // Persist to NVS
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    const bool opened = err == ESP_OK;
    if (opened) {
        err = nvs_save_scene(h, scene);
        if (err == ESP_OK) err = nvs_save_id_list(h);
        // Last, as it's the largest and so the likeliest not to fit. If it
        // fails, the old painting is still there.
        if (err == ESP_OK) err = nvs_save_painting(h, scene, painting, painting_count);
        if (err == ESP_OK) err = nvs_commit(h);
    }
    if (err != ESP_OK) {
        // Undo, so what the API reports matches what survives a restart.
        ESP_LOGW(TAG, "NVS save failed for scene %lu: %s", (unsigned long)scene->scene_id,
                 esp_err_to_name(err));
        if (added) registry_remove_idx((int)(slot - s_registry.scenes));
        else       *slot = previous;
        if (opened) {
            if (added) nvs_delete_scene(h, scene->scene_id);
            else       nvs_save_scene(h, &previous);
            nvs_save_id_list(h);
            nvs_commit(h);
        }
    }
    if (opened) nvs_close(h);

    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t scene_registry_delete(uint32_t scene_id)
{
    if (scene_id == 0 || scene_id <= SCENE_BUILTIN_ID_MAX)
        return ESP_ERR_INVALID_ARG;

    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int idx = -1;
    for (int i = 0; i < s_registry.count; i++) {
        if (s_registry.scenes[i].scene_id == scene_id) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    registry_remove_idx(idx);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_delete_scene(h, scene_id);
        char painting_key[16];
        nvs_painting_key(scene_id, painting_key, sizeof(painting_key));
        nvs_erase_key(h, painting_key); // most scenes have none
        err = nvs_save_id_list(h);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS delete failed for scene %lu: %s", (unsigned long)scene_id, esp_err_to_name(err));
    }

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

const scene_t *scene_registry_find(uint32_t scene_id)
{
    const scene_t *b = builtin_find(scene_id);
    if (b) return b;

    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return NULL;
    scene_t *s = registry_find_id(scene_id);
    xSemaphoreGive(s_mutex);
    return s;
}

esp_err_t scene_registry_get(uint32_t scene_id, scene_t *out)
{
    const scene_t *b = builtin_find(scene_id);
    if (b) {
        *out = *b;
        return ESP_OK;
    }

    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return ESP_ERR_TIMEOUT;
    const scene_t *s = registry_find_id(scene_id);
    if (s) *out = *s;
    xSemaphoreGive(s_mutex);
    return s ? ESP_OK : ESP_ERR_NOT_FOUND;
}

size_t scene_registry_get_painting(uint32_t scene_id, scene_painted_panel_t *out, size_t max)
{
    char key[16];
    nvs_painting_key(scene_id, key, sizeof(key));

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    size_t size = max * sizeof(*out);
    esp_err_t err = nvs_get_blob(h, key, out, &size);
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Scene %lu: no painting: %s", (unsigned long)scene_id, esp_err_to_name(err));
        return 0;
    }
    return size / sizeof(*out);
}

uint32_t scene_registry_count(void)
{
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return 0;
    uint32_t c = BUILTIN_COUNT + s_registry.count;
    xSemaphoreGive(s_mutex);
    return c;
}

void scene_registry_foreach(scene_registry_foreach_fn fn, void *user)
{
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE) return;
    for (size_t i = 0; i < BUILTIN_COUNT; i++)
        fn(&k_builtins[i], user);
    for (int i = 0; i < s_registry.count; i++)
        fn(&s_registry.scenes[i], user);
    xSemaphoreGive(s_mutex);
}
