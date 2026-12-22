#include "http_api.h"
#include "borealis_ctrl.h"
#include "device_name.h"
#include "firmware_update.h"
#include "wled_compat.h"
#include "wled_ws.h"
#include "scene_engine.h"
#include "scene_registry.h"
#include "nanoleaf_fw.h"
#include "board.h"
#include "auto_brightness.h"
#include "lux_sensor_fw.h"
#include "audio_engine_fw.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <mdns.h>
#include <nvs.h>
#include <esp_http_server.h>
#include <cJSON.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

static const char *TAG = "borealis_http";

static httpd_handle_t s_server = NULL;

// -------------------------------------------------------------------------
// JSON response helpers
// -------------------------------------------------------------------------

static const char *status_line(int code)
{
    switch (code) {
        case 201: return "201 Created";
        case 400: return "400 Bad Request";
        case 403: return "403 Forbidden";
        case 404: return "404 Not Found";
        case 405: return "405 Method Not Allowed";
        case 409: return "409 Conflict";
        case 413: return "413 Payload Too Large";
        case 500: return "500 Internal Server Error";
        case 507: return "507 Insufficient Storage";
        default:  return "200 OK";
    }
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root, int status_code)
{
    char *body = cJSON_PrintUnformatted(root);
    if (body == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON serialisation failed");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    // esp_http_server does not expose a direct status setter via a public API,
    // but we can set the status string before sending.
    httpd_resp_set_status(req, status_line(status_code));

    esp_err_t err = httpd_resp_sendstr(req, body);
    free(body);
    return err;
}

// Long lists are sent as they're written: 500 panels as one cJSON tree would
// take 280 KB.
typedef struct {
    httpd_req_t *req;
    esp_err_t    err;
    size_t       len;
    char         buf[1024];
} json_stream_t;

static void stream_flush(json_stream_t *s)
{
    if (s->len > 0 && s->err == ESP_OK) s->err = httpd_resp_send_chunk(s->req, s->buf, s->len);
    s->len = 0;
}

static void stream_text(json_stream_t *s, const char *text, size_t len)
{
    while (len > 0) {
        size_t n = sizeof(s->buf) - s->len;
        if (n > len) n = len;
        memcpy(&s->buf[s->len], text, n);
        s->len += n;
        text   += n;
        len    -= n;
        if (s->len == sizeof(s->buf)) stream_flush(s);
    }
}

// Start a response with `root`'s fields, leaving the object open for more.
static void stream_begin(json_stream_t *s, httpd_req_t *req, const char *root)
{
    s->req = req;
    s->err = ESP_OK;
    s->len = 0;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    stream_text(s, root, strlen(root) - 1); // without its }
}

static esp_err_t stream_end(json_stream_t *s)
{
    stream_flush(s);
    if (s->err == ESP_OK) s->err = httpd_resp_send_chunk(s->req, NULL, 0);
    return s->err;
}

static esp_err_t send_error(httpd_req_t *req, int code, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", msg);
    cJSON_AddNumberToObject(root, "code",  code);
    esp_err_t err = send_json(req, root, code);
    cJSON_Delete(root);
    return err;
}

// Read the entire request body into a heap buffer. Caller must free().
static char *read_body(httpd_req_t *req)
{
    if (req->content_len == 0) return NULL;
    if (req->content_len > 4096) return NULL; // safety cap

    char *buf = malloc(req->content_len + 1);
    if (buf == NULL) return NULL;

    int received = 0;
    while (received < (int)req->content_len) {
        int ret = httpd_req_recv(req, buf + received,
                                 req->content_len - received);
        if (ret <= 0) {
            free(buf);
            return NULL;
        }
        received += ret;
    }
    buf[received] = '\0';
    return buf;
}

// Read and parse the body as a JSON object. Returns NULL if it's missing,
// too large, not JSON or not an object; reply with BAD_BODY then.
#define BAD_BODY "Body must be a JSON object"
static cJSON *read_json_body(httpd_req_t *req)
{
    char *body = read_body(req);
    if (body == NULL) return NULL;
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (root != NULL && !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

// -------------------------------------------------------------------------
// Scene → JSON serialisation
// -------------------------------------------------------------------------

// A float as the double with the same 6 significant digits, so e.g. 0.05f
// serialises as 0.05 rather than 0.05000000074505806.
static double tidy(float f)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%.6g", (double)f);
    return strtod(buf, NULL);
}

// Metres to a tenth of a millimetre, without the noise of adding positions up.
static double tidy_m(float m)
{
    return tidy(roundf(m * 10000.0f) / 10000.0f + 0.0f); // + 0: never "-0"
}

// Adds the scene's palette as an array of "#RRGGBB" strings.
static void add_palette_array(cJSON *obj, const scene_t *s)
{
    cJSON *palette = cJSON_AddArrayToObject(obj, "palette");
    for (int i = 0; i < s->palette_count; i++) {
        char hex[8];
        snprintf(hex, sizeof(hex), "#%02X%02X%02X",
                 s->palette[i][0], s->palette[i][1], s->palette[i][2]);
        cJSON_AddItemToArray(palette, cJSON_CreateString(hex));
    }
}

static cJSON *scene_to_json(const scene_t *s)
{
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "scene_id",    (double)s->scene_id);
    cJSON_AddStringToObject(obj, "name",         s->name);
    cJSON_AddStringToObject(obj, "engine_type",  s->engine_type);
    cJSON_AddBoolToObject  (obj, "builtin",      s->builtin);

    add_palette_array(obj, s);

    // Parameters object
    cJSON *params = cJSON_CreateObject();
    for (int i = 0; i < s->param_count; i++) {
        const scene_param_t *p = &s->params[i];
        switch (p->type) {
            case PARAM_FLOAT: cJSON_AddNumberToObject(params, p->name, tidy(p->value.f)); break;
            case PARAM_INT:   cJSON_AddNumberToObject(params, p->name, (double)p->value.i); break;
            case PARAM_BOOL:  cJSON_AddBoolToObject  (params, p->name, p->value.b);         break;
        }
    }
    cJSON_AddItemToObject(obj, "parameters", params);

    return obj;
}

// Replace s's parameters with those in `params`, validated against the
// engine's descriptors: unknown names, wrong types and out-of-range values
// are rejected. Values equal to the default aren't stored (they read back
// as the default anyway), so a client can send every parameter and only
// the SCENE_ENGINE_MAX_PARAMS slots that differ are used.
static bool parse_params(const cJSON *params, const scene_engine_desc_t *eng, scene_t *s,
                         char *err, size_t err_len)
{
    scene_param_t out[SCENE_ENGINE_MAX_PARAMS];
    int n = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, params) {
        const scene_param_desc_t *d = scene_engine_find_param(eng, item->string);
        if (d == NULL) {
            snprintf(err, err_len, "Unknown parameter '%s' for engine '%s'", item->string, eng->engine_type);
            return false;
        }
        scene_param_t p = { .type = d->type };
        strncpy(p.name, d->name, sizeof(p.name) - 1);
        bool is_default;
        if (d->type == PARAM_BOOL) {
            if (!cJSON_IsBool(item)) {
                snprintf(err, err_len, "Parameter '%s' must be true or false", d->name);
                return false;
            }
            p.value.b  = cJSON_IsTrue(item);
            is_default = p.value.b == (d->def != 0.0f);
        } else {
            if (!cJSON_IsNumber(item)) {
                snprintf(err, err_len, "Parameter '%s' must be a number", d->name);
                return false;
            }
            double v = item->valuedouble;
            // Small tolerance: clients may send e.g. 0.1 steps as 0.30000000000000004.
            if (v < d->min - 1e-4 || v > d->max + 1e-4) {
                snprintf(err, err_len, "Parameter '%s' must be between %g and %g",
                         d->name, (double)d->min, (double)d->max);
                return false;
            }
            if (d->type == PARAM_INT) {
                if (v != (double)(int32_t)v) {
                    snprintf(err, err_len, "Parameter '%s' must be a whole number", d->name);
                    return false;
                }
                p.value.i  = (int32_t)v;
                is_default = p.value.i == (int32_t)d->def;
            } else {
                p.value.f  = (float)v;
                is_default = fabsf(p.value.f - d->def) < 1e-6f;
            }
        }
        if (is_default) continue;
        if (n == SCENE_ENGINE_MAX_PARAMS) {
            snprintf(err, err_len, "At most %d parameters may differ from their defaults",
                     SCENE_ENGINE_MAX_PARAMS);
            return false;
        }
        out[n++] = p;
    }
    memcpy(s->params, out, sizeof(out[0]) * n);
    s->param_count = (uint8_t)n;
    return true;
}

// Apply the fields present in a create (POST) or edit (PUT) body to s.
// Absent fields keep their current values, except that changing the engine
// without sending parameters resets them (they belonged to the old engine),
// and creating without a palette uses the engine's default palette. Returns
// false with a message in err on invalid input.
static bool apply_scene_json(const cJSON *root, scene_t *s, char *err, size_t err_len)
{
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    if (name != NULL) {
        size_t len = cJSON_IsString(name) ? strlen(name->valuestring) : 0;
        if (len == 0 || len >= sizeof(s->name)) {
            snprintf(err, err_len, "'name' must be 1-%d characters", (int)sizeof(s->name) - 1);
            return false;
        }
        memset(s->name, 0, sizeof(s->name));
        memcpy(s->name, name->valuestring, len);
    }

    bool engine_changed = false;
    const cJSON *engine = cJSON_GetObjectItemCaseSensitive(root, "engine_type");
    if (engine != NULL) {
        if (!cJSON_IsString(engine) || scene_engine_find_engine(engine->valuestring) == NULL) {
            snprintf(err, err_len, "Unknown engine_type (see GET /api/v1/engines)");
            return false;
        }
        engine_changed = strcmp(s->engine_type, engine->valuestring) != 0;
        memset(s->engine_type, 0, sizeof(s->engine_type));
        strncpy(s->engine_type, engine->valuestring, sizeof(s->engine_type) - 1);
    }
    const scene_engine_desc_t *eng = scene_engine_find_engine(s->engine_type);
    if (eng == NULL) { snprintf(err, err_len, "Missing 'engine_type'"); return false; }

    // Palette — array of "#RRGGBB" strings
    const cJSON *palette = cJSON_GetObjectItemCaseSensitive(root, "palette");
    if (palette != NULL) {
        int cnt = cJSON_IsArray(palette) ? cJSON_GetArraySize(palette) : -1;
        if (cnt < eng->palette_min || cnt > eng->palette_max) {
            snprintf(err, err_len, "'palette' must have %d-%d colours for engine '%s'",
                     eng->palette_min, eng->palette_max, eng->engine_type);
            return false;
        }
        for (int i = 0; i < cnt; i++) {
            const cJSON *entry = cJSON_GetArrayItem(palette, i);
            const char *hex = cJSON_IsString(entry) ? entry->valuestring : "";
            if (*hex == '#') hex++;
            unsigned int r, g, b;
            if (strlen(hex) != 6 || sscanf(hex, "%02x%02x%02x", &r, &g, &b) != 3) {
                snprintf(err, err_len, "Palette entries must be \"#RRGGBB\"");
                return false;
            }
            s->palette[i][0] = (uint8_t)r;
            s->palette[i][1] = (uint8_t)g;
            s->palette[i][2] = (uint8_t)b;
            s->palette[i][3] = 0;
        }
        s->palette_count = (uint8_t)cnt;
    } else if (s->palette_count == 0) {
        for (int i = 0; i < eng->default_palette_count; i++) {
            memcpy(s->palette[i], eng->default_palette[i], 3);
            s->palette[i][3] = 0;
        }
        s->palette_count = eng->default_palette_count;
    } else if (s->palette_count < eng->palette_min || s->palette_count > eng->palette_max) {
        snprintf(err, err_len, "The current palette doesn't fit engine '%s' (%d-%d colours); send a new 'palette'",
                 eng->engine_type, eng->palette_min, eng->palette_max);
        return false;
    }

    const cJSON *params = cJSON_GetObjectItemCaseSensitive(root, "parameters");
    if (params != NULL) {
        if (!cJSON_IsObject(params)) { snprintf(err, err_len, "'parameters' must be an object"); return false; }
        if (!parse_params(params, eng, s, err, err_len)) return false;
    } else if (engine_changed) {
        s->param_count = 0;
    }
    return true;
}

// What the panel lists are sent from, and paintings matched to. The panels are
// copied, so slow clients don't hold up the lights and a list never mixes two
// layouts.
typedef struct {
    json_stream_t      out;
    nanoleaf_network_t net;
    uint16_t           order[NANOLEAF_MAX_TILES];
} panel_list_t;

static panel_list_t *panel_list_new(void)
{
    panel_list_t *list = malloc(sizeof(*list));
    if (list == NULL) return NULL;
    // On borealis-A1 discovery can hold the lock for seconds; answer anyway.
    bool locked = nanoleaf_tile_lock();
    list->net = *nanoleaf_get_network();
    if (locked) nanoleaf_tile_unlock();
    return list;
}

// Fill list->order with the panels in pixel order. False if out of memory.
static bool panel_list_sort(panel_list_t *list)
{
    return scene_engine_pixel_order(&list->net, list->order, NANOLEAF_MAX_TILES) == list->net.count;
}

// -------------------------------------------------------------------------
// Paintings: `pixels`, "RRGGBB" for each panel in pixel order
// -------------------------------------------------------------------------

typedef struct {
    scene_painted_panel_t *panels; // NULL: no `pixels` sent. free() it
    size_t                 count;
} painting_t;

static bool parse_hex(const char *hex, uint8_t *out, size_t bytes)
{
    for (size_t i = 0; i < bytes * 2; i++) {
        char c = hex[i];
        int  v = c >= '0' && c <= '9' ? c - '0'
               : c >= 'a' && c <= 'f' ? c - 'a' + 10
               : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return false;
        out[i / 2] = (uint8_t)(i % 2 == 0 ? v << 4 : out[i / 2] | v);
    }
    return true;
}

// Read `pixels` for scene s, which has its new engine but not yet a saved
// painting if `is_new`. Without a `palette`, the first different colours
// become it. Returns 0, or the HTTP status to fail with and a message in err.
static int parse_pixels(const cJSON *root, scene_t *s, bool is_new, painting_t *out,
                        char *err, size_t err_len)
{
    const scene_engine_desc_t *eng = scene_engine_find_engine(s->engine_type);
    const cJSON *pixels = cJSON_GetObjectItemCaseSensitive(root, "pixels");
    if (!eng->per_panel) {
        if (pixels == NULL) return 0;
        snprintf(err, err_len, "Engine '%s' doesn't take 'pixels'", eng->engine_type);
        return 400;
    }
    if (pixels == NULL) {
        if (!is_new) return 0;
        snprintf(err, err_len, "Engine '%s' needs 'pixels'", eng->engine_type);
        return 400;
    }
    size_t len = cJSON_IsString(pixels) ? strlen(pixels->valuestring) : 0;
    if (len == 0 || len % 6 != 0) {
        snprintf(err, err_len, "'pixels' must be \"RRGGBB\" for each panel");
        return 400;
    }

    panel_list_t *list = panel_list_new();
    if (list == NULL || !panel_list_sort(list)) {
        free(list);
        snprintf(err, err_len, "Out of memory");
        return 500;
    }
    size_t count = list->net.count;
    if (len / 6 != count) {
        free(list);
        snprintf(err, err_len, "'pixels' has %u panels, but the layout has %u; read it again",
                 (unsigned)(len / 6), (unsigned)count);
        return 409;
    }

    scene_painted_panel_t *panels = malloc(count * sizeof(*panels));
    if (panels == NULL) {
        free(list);
        snprintf(err, err_len, "Out of memory");
        return 500;
    }
    bool   own_palette = cJSON_GetObjectItemCaseSensitive(root, "palette") == NULL;
    size_t n = 0;
    if (own_palette) s->palette_count = 0;
    for (size_t i = 0; i < count; i++) {
        uint8_t rgb[4] = {0}; // as a palette entry
        if (!parse_hex(&pixels->valuestring[i * 6], rgb, 3)) {
            free(panels);
            free(list);
            snprintf(err, err_len, "'pixels' must be \"RRGGBB\" for each panel");
            return 400;
        }
        if (own_palette && s->palette_count < eng->palette_max) {
            int j = 0;
            while (j < s->palette_count && memcmp(s->palette[j], rgb, 4) != 0) j++;
            if (j == s->palette_count) memcpy(s->palette[s->palette_count++], rgb, 4);
        }
        // A panel without a position has nothing to be remembered by.
        const nanoleaf_tile_t *t = &list->net.tiles[list->order[i]];
        if (t->positioned) panels[n++] = scene_painting_entry(t->x, t->y, rgb);
    }
    free(list);
    if (n == 0) {
        free(panels);
        snprintf(err, err_len, "The layout has no panels with a known position");
        return 409;
    }
    out->panels = panels;
    out->count  = n;
    return 0;
}

// Add a painted scene's `pixels`, matched to the panels there are now. Left
// out if there's no painting, or not enough memory for it.
static void add_pixels(cJSON *obj, const scene_t *s)
{
    const scene_engine_desc_t *eng = scene_engine_find_engine(s->engine_type);
    if (eng == NULL || !eng->per_panel) return;

    scene_painted_panel_t *panels = malloc(NANOLEAF_MAX_TILES * sizeof(*panels));
    size_t painted = panels != NULL ? scene_registry_get_painting(s->scene_id, panels, NANOLEAF_MAX_TILES) : 0;
    panel_list_t *list = painted > 0 ? panel_list_new() : NULL;
    char *text = list != NULL && panel_list_sort(list) ? malloc(list->net.count * 6 + 1) : NULL;
    if (text != NULL) {
        text[0] = '\0';
        for (size_t i = 0; i < list->net.count; i++) {
            const nanoleaf_tile_t *t = &list->net.tiles[list->order[i]];
            uint8_t rgb[3] = {0};
            if (t->positioned) scene_painting_color_at(panels, painted, t->x, t->y, rgb);
            snprintf(&text[i * 6], 7, "%02X%02X%02X", rgb[0], rgb[1], rgb[2]);
        }
        cJSON_AddStringToObject(obj, "pixels", text);
    }
    free(text);
    free(list);
    free(panels);
}

// -------------------------------------------------------------------------
// Foreach accumulator for GET /api/v1/scenes
// -------------------------------------------------------------------------

typedef struct {
    cJSON    *array;
    uint32_t  active_id;
} scene_list_ctx_t;

static void scene_list_cb(const scene_t *s, void *user)
{
    scene_list_ctx_t *ctx = (scene_list_ctx_t *)user;
    cJSON *obj = scene_to_json(s);
    if (s->scene_id == ctx->active_id)
        cJSON_AddBoolToObject(obj, "active", true);
    cJSON_AddItemToArray(ctx->array, obj);
}

// -------------------------------------------------------------------------
// HTTP handlers
// -------------------------------------------------------------------------

// GET /api/v1/scenes
static esp_err_t handler_get_scenes(httpd_req_t *req)
{
    cJSON *root  = cJSON_CreateObject();
    cJSON *arr   = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "scenes", arr);
    cJSON_AddNumberToObject(root, "count", (double)scene_registry_count());
    cJSON_AddNumberToObject(root, "active_scene_id", (double)scene_engine_get_active_id());

    scene_list_ctx_t ctx = { .array = arr, .active_id = scene_engine_get_active_id() };
    scene_registry_foreach(scene_list_cb, &ctx);

    esp_err_t err = send_json(req, root, 200);
    cJSON_Delete(root);
    return err;
}

// GET /api/v1/scenes/{id}
static esp_err_t handler_get_scene(httpd_req_t *req, uint32_t scene_id)
{
    const scene_t *s = scene_registry_find(scene_id);
    if (s == NULL) return send_error(req, 404, "Scene not found");

    cJSON *obj = scene_to_json(s);
    add_pixels(obj, s);
    if (s->scene_id == scene_engine_get_active_id())
        cJSON_AddBoolToObject(obj, "active", true);

    esp_err_t err = send_json(req, obj, 200);
    cJSON_Delete(obj);
    return err;
}

// POST /api/v1/scenes/activate
static esp_err_t handler_activate_scene(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);

    cJSON *id_node = cJSON_GetObjectItemCaseSensitive(root, "scene_id");
    if (!cJSON_IsNumber(id_node)) {
        cJSON_Delete(root);
        return send_error(req, 400, "Missing or invalid 'scene_id'");
    }
    uint32_t scene_id = (uint32_t)id_node->valueint;
    cJSON_Delete(root);

    esp_err_t err = scene_engine_activate(scene_id);
    if (err == ESP_ERR_NOT_FOUND) return send_error(req, 404, "Scene not found");
    if (err != ESP_OK) return send_error(req, 500, "Activation failed");

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject  (resp, "success",         true);
    cJSON_AddNumberToObject(resp, "active_scene_id", (double)scene_id);
    esp_err_t send_err = send_json(req, resp, 200);
    cJSON_Delete(resp);
    return send_err;
}

// The scene couldn't be saved to flash (and so wasn't kept).
static esp_err_t send_scene_save_error(httpd_req_t *req, esp_err_t err)
{
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE) return send_error(req, 507, "Not enough storage to save the scene");
    return send_error(req, 500, "Saving the scene failed");
}

// POST /api/v1/scenes
static esp_err_t handler_create_scene(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);

    scene_t s = {0};
    char err[96] = "";
    bool ok = cJSON_IsString(cJSON_GetObjectItemCaseSensitive(root, "name"))
                  ? apply_scene_json(root, &s, err, sizeof(err))
                  : (snprintf(err, sizeof(err), "Missing 'name'"), false);
    painting_t painting = {0};
    int status = ok ? parse_pixels(root, &s, true, &painting, err, sizeof(err)) : 400;
    cJSON_Delete(root);
    if (status != 0) return send_error(req, status, err);

    esp_err_t reg = scene_registry_register_user(&s, painting.panels, painting.count);
    free(painting.panels);
    if (reg == ESP_ERR_NO_MEM) return send_error(req, 507, "Scene registry full");
    if (reg != ESP_OK)         return send_scene_save_error(req, reg);

    cJSON *resp = scene_to_json(&s);
    add_pixels(resp, &s);
    esp_err_t send_err = send_json(req, resp, 201);
    cJSON_Delete(resp);
    return send_err;
}

// PUT /api/v1/scenes/{id} — edit a user scene. Any subset of the create
// fields; `parameters`, when present, replaces the whole set.
static esp_err_t handler_update_scene(httpd_req_t *req, uint32_t scene_id)
{
    const scene_t *found = scene_registry_find(scene_id);
    if (found == NULL) return send_error(req, 404, "Scene not found");
    if (found->builtin) {
        return send_error(req, 403, "Built-in scenes are read-only; create a copy to customise");
    }
    scene_t s = *found;
    const scene_engine_desc_t *old_engine = scene_engine_find_engine(s.engine_type);
    bool was_painted = old_engine != NULL && old_engine->per_panel;

    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);
    char err[96] = "";
    bool ok = apply_scene_json(root, &s, err, sizeof(err));
    painting_t painting = {0};
    int status = ok ? parse_pixels(root, &s, !was_painted, &painting, err, sizeof(err)) : 400;
    cJSON_Delete(root);
    if (status != 0) return send_error(req, status, err);

    esp_err_t reg = scene_registry_register_user(&s, painting.panels, painting.count);
    free(painting.panels);
    if (reg != ESP_OK) return send_scene_save_error(req, reg);

    // Pick up the changes if the scene is running.
    if (scene_engine_get_active_id() == scene_id) scene_engine_activate(scene_id);

    cJSON *resp = scene_to_json(&s);
    add_pixels(resp, &s);
    if (scene_engine_get_active_id() == scene_id) cJSON_AddBoolToObject(resp, "active", true);
    esp_err_t send_err = send_json(req, resp, 200);
    cJSON_Delete(resp);
    return send_err;
}

// GET /api/v1/engines — every effect with its palette use and parameters.
// Sent one engine per chunk so only one engine's JSON is in memory at a time.
static cJSON *engine_to_json(const scene_engine_desc_t *e)
{
    static const char *const k_types[] = { [PARAM_FLOAT] = "float", [PARAM_INT] = "int", [PARAM_BOOL] = "bool" };

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "engine_type", e->engine_type);
    cJSON_AddStringToObject(obj, "name",        e->name);
    cJSON_AddStringToObject(obj, "description", e->description);
    cJSON_AddBoolToObject  (obj, "uses_audio",  e->uses_audio);
    if (e->per_panel) cJSON_AddBoolToObject(obj, "per_panel", true);

    cJSON *pal = cJSON_AddObjectToObject(obj, "palette");
    cJSON_AddNumberToObject(pal, "min",  e->palette_min);
    cJSON_AddNumberToObject(pal, "max",  e->palette_max);
    cJSON_AddStringToObject(pal, "hint", e->palette_hint);
    cJSON *def_pal = cJSON_AddArrayToObject(pal, "default");
    for (int i = 0; i < e->default_palette_count; i++) {
        char hex[8];
        snprintf(hex, sizeof(hex), "#%02X%02X%02X",
                 e->default_palette[i][0], e->default_palette[i][1], e->default_palette[i][2]);
        cJSON_AddItemToArray(def_pal, cJSON_CreateString(hex));
    }

    cJSON *params = cJSON_AddArrayToObject(obj, "parameters");
    for (int i = 0; i < e->param_count; i++) {
        const scene_param_desc_t *d = &e->params[i];
        cJSON *p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "name",        d->name);
        cJSON_AddStringToObject(p, "label",       d->label);
        cJSON_AddStringToObject(p, "description", d->description);
        cJSON_AddStringToObject(p, "type",        k_types[d->type]);
        if (d->type == PARAM_BOOL) {
            cJSON_AddBoolToObject(p, "default", d->def != 0.0f);
        } else {
            cJSON_AddNumberToObject(p, "default", tidy(d->def));
            cJSON_AddNumberToObject(p, "min",     tidy(d->min));
            cJSON_AddNumberToObject(p, "max",     tidy(d->max));
            cJSON_AddNumberToObject(p, "step",    tidy(d->step));
            cJSON_AddStringToObject(p, "unit",    d->unit);
            if (d->percent) cJSON_AddBoolToObject(p, "percent", true);
        }
        cJSON_AddItemToArray(params, p);
    }
    return obj;
}

static esp_err_t handler_get_engines(httpd_req_t *req)
{
    size_t count;
    const scene_engine_desc_t *const *engines = scene_engine_get_engines(&count);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t err = httpd_resp_send_chunk(req, "{\"engines\":[", HTTPD_RESP_USE_STRLEN);
    for (size_t i = 0; i < count && err == ESP_OK; i++) {
        cJSON *obj = engine_to_json(engines[i]);
        char *body = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
        if (body == NULL) {
            err = ESP_ERR_NO_MEM;
            break;
        }
        if (i > 0) err = httpd_resp_send_chunk(req, ",", 1);
        if (err == ESP_OK) err = httpd_resp_send_chunk(req, body, HTTPD_RESP_USE_STRLEN);
        free(body);
    }
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, "]}", 2);
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, NULL, 0);
    return err;
}

// DELETE /api/v1/scenes/{id}
static esp_err_t handler_delete_scene(httpd_req_t *req, uint32_t scene_id)
{
    esp_err_t err = scene_registry_delete(scene_id);
    if (err == ESP_ERR_INVALID_ARG) return send_error(req, 403, "Cannot delete built-in scene");
    if (err == ESP_ERR_NOT_FOUND)   return send_error(req, 404, "Scene not found");
    if (err != ESP_OK)              return send_error(req, 500, "Delete failed");

    // If the deleted scene was active, deactivate the engine
    if (scene_engine_get_active_id() == scene_id)
        scene_engine_deactivate();

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "success", true);
    esp_err_t send_err = send_json(req, resp, 200);
    cJSON_Delete(resp);
    return send_err;
}

// The fields both lists have.
static void stream_panel(json_stream_t *s, const nanoleaf_tile_t *t)
{
    char text[160];
    int n = snprintf(text, sizeof(text), "\"short_id\":%u,\"shape\":\"%s\",\"n_edges\":%u,\"side_m\":%.6g",
                     t->short_id, t->shape != NULL ? t->shape : "unknown", t->n_edges, tidy_m(t->side_m));
    stream_text(s, text, n);
}

// GET /api/v1/diagnostics
static esp_err_t handler_diagnostics(httpd_req_t *req)
{
    panel_list_t *list = panel_list_new();
    if (list == NULL) return send_error(req, 500, "Out of memory");

    wifi_ap_record_t ap = {0};
    esp_wifi_sta_get_ap_info(&ap);

    char name[DEVICE_NAME_MAX + 1];
    device_name_get(name, sizeof(name));

    // Where clients can reach it: its mDNS hostname and IPv4 address.
    char hostname[64] = "";
    if (mdns_hostname_get(hostname) == ESP_OK) strlcat(hostname, ".local", sizeof(hostname));
    char ip[16] = "";
    esp_netif_ip_info_t ip_info = {0};
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != NULL && esp_netif_get_ip_info(sta, &ip_info) == ESP_OK) {
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip_info.ip));
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id",               device_id_get());
    cJSON_AddStringToObject(root, "name",             name);
    cJSON_AddStringToObject(root, "model",            BOREALIS_CTRL_MODEL);
    cJSON_AddStringToObject(root, "model_name",       BOREALIS_CTRL_MODEL_NAME);
    cJSON_AddStringToObject(root, "firmware_version", BOREALIS_CTRL_FIRMWARE_VER);
    cJSON_AddStringToObject(root, "hardware_version", BOREALIS_CTRL_HARDWARE_VER);
    cJSON_AddNumberToObject(root, "api_version",      BOREALIS_CTRL_API_VERSION);
    cJSON_AddStringToObject(root, "hostname",         hostname);
    cJSON_AddStringToObject(root, "ip",               ip);
    cJSON_AddNumberToObject(root, "uptime_sec",       (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(root, "free_heap",        (double)esp_get_free_heap_size());
    // Lowest free heap since boot, and the largest single allocation that
    // would succeed now. A falling free_heap over days, or a largest block
    // far below it (fragmentation), is what stops audio scenes starting.
    cJSON_AddNumberToObject(root, "min_free_heap",    (double)esp_get_minimum_free_heap_size());
    cJSON_AddNumberToObject(root, "largest_free_block",
                            (double)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(root, "wifi_rssi",        (double)ap.rssi);
    cJSON_AddNumberToObject(root, "tile_count",       (double)list->net.count);
    cJSON_AddNumberToObject(root, "active_scene_id",  (double)scene_engine_get_active_id());
    cJSON_AddNumberToObject(root, "scene_fps",        (double)scene_engine_get_fps());

    nanoleaf_bus_stats_t bus;
    if (nanoleaf_get_bus_stats(&bus)) {
        cJSON *o = cJSON_AddObjectToObject(root, "panel_bus");
        cJSON_AddNumberToObject(o, "power_supplies", (double)bus.supplies);
        cJSON_AddNumberToObject(o, "frame_rate",     tidy(roundf(bus.frame_rate * 10.0f) / 10.0f));
        cJSON_AddNumberToObject(o, "poll_us",        (double)bus.poll_us);
        cJSON_AddNumberToObject(o, "polls_failed",   (double)bus.polls_failed);
        cJSON_AddNumberToObject(o, "discoveries",    (double)bus.discoveries);
        cJSON_AddNumberToObject(o, "discovery_ms",   (double)bus.discovery_ms);
    }

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text == NULL) {
        free(list);
        return send_error(req, 500, "Out of memory");
    }

    json_stream_t *s = &list->out;
    stream_begin(s, req, text);
    free(text);
    stream_text(s, ",\"tiles\":[", 10);
    for (int i = 0; i < list->net.count && s->err == ESP_OK; i++) {
        const nanoleaf_tile_t *t = &list->net.tiles[i];
        stream_text(s, i > 0 ? ",{" : "{", i > 0 ? 2 : 1);
        stream_panel(s, t);
        char more[96];
        int n = snprintf(more, sizeof(more), ",\"x\":%.6g,\"y\":%.6g,\"rotation\":%u,\"positioned\":%s}",
                         tidy_m(t->x), tidy_m(t->y), t->rotation, t->positioned ? "true" : "false");
        stream_text(s, more, n);
    }
    stream_text(s, "]}", 2);
    esp_err_t err = stream_end(s);
    free(list);
    return err;
}

// GET /api/v1/audio — live audio analysis (only meaningful while an
// audio-reactive scene has the mic running)
static esp_err_t handler_get_audio(httpd_req_t *req)
{
    audio_snapshot_t au;
    audio_engine_get_snapshot(&au);
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject  (root, "mic_active", audio_engine_is_present());
    cJSON_AddBoolToObject  (root, "mic_low_memory", audio_engine_is_low_memory());
    cJSON_AddBoolToObject  (root, "ready",      au.active);
    cJSON_AddBoolToObject  (root, "silent",     au.silent);
    cJSON_AddNumberToObject(root, "level",      (double)au.level);
    cJSON_AddNumberToObject(root, "level_db",   (double)au.level_db);

    float edges[AUDIO_ANALYSIS_BANDS + 1];
    audio_analysis_band_edges_hz(edges);
    cJSON *bands = cJSON_AddArrayToObject(root, "bands");
    cJSON *band_edges = cJSON_AddArrayToObject(root, "band_edges_hz");
    for (int b = 0; b < AUDIO_ENGINE_BANDS; b++) {
        cJSON_AddItemToArray(bands, cJSON_CreateNumber((double)au.bands[b]));
    }
    for (int b = 0; b <= AUDIO_ENGINE_BANDS; b++) {
        cJSON_AddItemToArray(band_edges, cJSON_CreateNumber((double)(int)(edges[b] + 0.5f)));
    }

    cJSON_AddNumberToObject(root, "beat_count", (double)au.beat_count);
    if (au.beat_count > 0) {
        cJSON_AddNumberToObject(root, "last_beat_age_ms",   (double)(now_ms - au.last_beat_ms));
        cJSON_AddNumberToObject(root, "last_beat_strength", (double)au.last_beat_strength);
    }
    cJSON_AddNumberToObject(root, "tempo_bpm",        (double)au.tempo_bpm);
    cJSON_AddNumberToObject(root, "tempo_confidence", (double)au.tempo_confidence);
    cJSON_AddNumberToObject(root, "beat_phase",       (double)au.beat_phase);
    cJSON_AddNumberToObject(root, "tempo_beat_count", (double)au.tempo_beat_count);
    if (au.tempo_beat_count > 0) {
        cJSON_AddNumberToObject(root, "last_tempo_beat_age_ms", (double)(now_ms - au.last_tempo_beat_ms));
    }
    cJSON_AddNumberToObject(root, "analysis_us", (double)au.analysis_us);

    esp_err_t err = send_json(req, root, 200);
    cJSON_Delete(root);
    return err;
}

// -------------------------------------------------------------------------
// URI dispatch shim for scene/:id endpoints
// -------------------------------------------------------------------------

// "/api/v1/scenes/*" is registered for GET, PUT and DELETE; this parses the
// ID once and dispatches on the method.
static esp_err_t handler_scene_by_id(httpd_req_t *req)
{
    const char *slash = strrchr(req->uri, '/');
    uint32_t scene_id = slash != NULL ? (uint32_t)strtoul(slash + 1, NULL, 10) : 0;
    if (scene_id == 0) return send_error(req, 400, "Missing scene ID in URI");

    if (req->method == HTTP_GET)    return handler_get_scene(req, scene_id);
    if (req->method == HTTP_DELETE) return handler_delete_scene(req, scene_id);
    if (req->method == HTTP_PUT)    return handler_update_scene(req, scene_id);
    return send_error(req, 405, "Method Not Allowed");
}

// -------------------------------------------------------------------------
// GET /api/v1/lights
// POST /api/v1/lights/power                 { "on": bool }
// POST /api/v1/lights/brightness            { "brightness": 0-255 }
// POST /api/v1/lights/color                 { "r": 0-255, "g": 0-255, "b": 0-255 }
// POST /api/v1/lights/auto_brightness       { "enabled": bool }
// POST /api/v1/lights/auto_brightness/curve { "points": [{"lux": .., "brightness": ..}, ...] }
// -------------------------------------------------------------------------

static void add_curve_array(cJSON *root, const char *key)
{
    auto_brightness_point_t points[AUTO_BRIGHTNESS_MAX_POINTS];
    uint8_t count = auto_brightness_get_curve(points, AUTO_BRIGHTNESS_MAX_POINTS);

    cJSON *arr = cJSON_AddArrayToObject(root, key);
    for (uint8_t i = 0; i < count; i++) {
        cJSON *pt = cJSON_CreateObject();
        cJSON_AddNumberToObject(pt, "lux",        (double)points[i].lux);
        cJSON_AddNumberToObject(pt, "brightness", (double)points[i].brightness);
        cJSON_AddItemToArray(arr, pt);
    }
}

static esp_err_t send_lights_state(httpd_req_t *req)
{
    uint8_t r, g, b;
    scene_engine_get_color(&r, &g, &b);
    char name[DEVICE_NAME_MAX + 1];
    device_name_get(name, sizeof(name));

    cJSON *root = cJSON_CreateObject();
    // Polled by every client, so a rename shows up everywhere within a poll.
    cJSON_AddStringToObject(root, "name",        name);
    cJSON_AddBoolToObject  (root, "on",         scene_engine_get_power());
    cJSON_AddNumberToObject(root, "brightness",  (double)scene_engine_get_brightness());
    cJSON_AddNumberToObject(root, "r",           (double)r);
    cJSON_AddNumberToObject(root, "g",           (double)g);
    cJSON_AddNumberToObject(root, "b",           (double)b);

    // The running scene, if any, so clients can show it in place of r/g/b
    // without a second request to /scenes.
    uint32_t active_id = scene_engine_get_active_id();
    const scene_t *active = active_id != 0 ? scene_registry_find(active_id) : NULL;
    cJSON_AddNumberToObject(root, "active_scene_id", (double)(active != NULL ? active_id : 0));

    uint8_t dr, dg, db;
    scene_engine_get_display_color(&dr, &dg, &db);
    char display[8];
    snprintf(display, sizeof(display), "#%02X%02X%02X", dr, dg, db);
    cJSON_AddStringToObject(root, "display_color", display);
    if (active != NULL) {
        cJSON *scene = cJSON_AddObjectToObject(root, "active_scene");
        cJSON_AddNumberToObject(scene, "scene_id",    (double)active->scene_id);
        cJSON_AddStringToObject(scene, "name",        active->name);
        cJSON_AddStringToObject(scene, "engine_type", active->engine_type);
        add_palette_array(scene, active);
    }

    cJSON_AddBoolToObject  (root, "auto_brightness_enabled", auto_brightness_get_enabled());
    add_curve_array(root, "auto_brightness_curve");
    if (lux_sensor_is_present()) {
        cJSON_AddNumberToObject(root, "lux", (double)lux_sensor_get_lux());
    }
    cJSON *realtime = cJSON_AddObjectToObject(root, "realtime");
    bool streaming = scene_engine_realtime_active();
    cJSON_AddBoolToObject(realtime, "active", streaming);
    if (streaming) cJSON_AddStringToObject(realtime, "source", "ddp");
    cJSON_AddBoolToObject  (root, "mic_active", audio_engine_is_present());
    cJSON_AddBoolToObject  (root, "mic_low_memory", audio_engine_is_low_memory());
    esp_err_t err = send_json(req, root, 200);
    cJSON_Delete(root);
    return err;
}

static esp_err_t handler_get_lights(httpd_req_t *req)
{
    return send_lights_state(req);
}

static esp_err_t handler_set_power(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);

    cJSON *on_node = cJSON_GetObjectItemCaseSensitive(root, "on");
    if (!cJSON_IsBool(on_node)) {
        cJSON_Delete(root);
        return send_error(req, 400, "'on' must be a boolean");
    }

    scene_engine_set_power((bool)cJSON_IsTrue(on_node));
    cJSON_Delete(root);
    return send_lights_state(req);
}

static esp_err_t handler_set_brightness(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);

    cJSON *bri_node = cJSON_GetObjectItemCaseSensitive(root, "brightness");
    if (!cJSON_IsNumber(bri_node) || bri_node->valueint < 0 || bri_node->valueint > 255) {
        cJSON_Delete(root);
        return send_error(req, 400, "'brightness' must be an integer 0-255");
    }

    scene_engine_set_brightness((uint8_t)bri_node->valueint);
    cJSON_Delete(root);
    return send_lights_state(req);
}

static esp_err_t handler_set_color(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);

    cJSON *r_node = cJSON_GetObjectItemCaseSensitive(root, "r");
    cJSON *g_node = cJSON_GetObjectItemCaseSensitive(root, "g");
    cJSON *b_node = cJSON_GetObjectItemCaseSensitive(root, "b");

    if (!cJSON_IsNumber(r_node) || r_node->valueint < 0 || r_node->valueint > 255 ||
        !cJSON_IsNumber(g_node) || g_node->valueint < 0 || g_node->valueint > 255 ||
        !cJSON_IsNumber(b_node) || b_node->valueint < 0 || b_node->valueint > 255) {
        cJSON_Delete(root);
        return send_error(req, 400, "'r', 'g', 'b' must be integers 0-255");
    }

    scene_engine_set_color((uint8_t)r_node->valueint,
                           (uint8_t)g_node->valueint,
                           (uint8_t)b_node->valueint);
    cJSON_Delete(root);
    return send_lights_state(req);
}

static esp_err_t handler_set_auto_brightness(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);

    cJSON *enabled_node = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    if (!cJSON_IsBool(enabled_node)) {
        cJSON_Delete(root);
        return send_error(req, 400, "'enabled' must be a boolean");
    }

    auto_brightness_set_enabled((bool)cJSON_IsTrue(enabled_node));
    cJSON_Delete(root);
    return send_lights_state(req);
}

static esp_err_t handler_set_auto_brightness_curve(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);

    cJSON *points_node = cJSON_GetObjectItemCaseSensitive(root, "points");
    if (!cJSON_IsArray(points_node)) {
        cJSON_Delete(root);
        return send_error(req, 400, "'points' must be an array");
    }

    int count = cJSON_GetArraySize(points_node);
    if (count < 2 || count > AUTO_BRIGHTNESS_MAX_POINTS) {
        cJSON_Delete(root);
        return send_error(req, 400, "'points' must have 2-16 entries");
    }

    auto_brightness_point_t points[AUTO_BRIGHTNESS_MAX_POINTS];
    for (int i = 0; i < count; i++) {
        cJSON *pt = cJSON_GetArrayItem(points_node, i);
        cJSON *lux_node = cJSON_GetObjectItemCaseSensitive(pt, "lux");
        cJSON *bri_node = cJSON_GetObjectItemCaseSensitive(pt, "brightness");
        if (!cJSON_IsNumber(lux_node) || !cJSON_IsNumber(bri_node) ||
            bri_node->valueint < 0 || bri_node->valueint > 255) {
            cJSON_Delete(root);
            return send_error(req, 400, "each point needs numeric 'lux' and 'brightness' (0-255)");
        }
        points[i].lux        = (float)lux_node->valuedouble;
        points[i].brightness = (uint8_t)bri_node->valueint;
    }
    cJSON_Delete(root);

    if (auto_brightness_set_curve(points, (uint8_t)count) != ESP_OK) {
        return send_error(req, 400, "'points' must have ascending lux values");
    }
    return send_lights_state(req);
}

// -------------------------------------------------------------------------
// GET /api/v1/layout — the panels in streamed (DDP) pixel order
// -------------------------------------------------------------------------

static esp_err_t handler_get_layout(httpd_req_t *req)
{
    panel_list_t *list = panel_list_new();
    if (list == NULL) return send_error(req, 500, "Out of memory");
    if (!panel_list_sort(list)) {
        free(list);
        return send_error(req, 500, "Out of memory");
    }
    size_t count = list->net.count;

    json_stream_t *s = &list->out;
    stream_begin(s, req, "{\"pixels\":[}");
    for (size_t i = 0; i < count && s->err == ESP_OK; i++) {
        const nanoleaf_tile_t *t = &list->net.tiles[list->order[i]];
        char text[96];
        int n = snprintf(text, sizeof(text), "%s{\"index\":%u,", i > 0 ? "," : "", (unsigned)i);
        stream_text(s, text, n);
        stream_panel(s, t);
        n = 0;
        if (t->positioned) {
            n = snprintf(text, sizeof(text), ",\"x\":%.6g,\"y\":%.6g,\"rotation\":%u",
                         tidy_m(t->x), tidy_m(t->y), t->rotation);
        }
        stream_text(s, text, n);
        stream_text(s, "}", 1);
    }
    stream_text(s, "]}", 2);
    esp_err_t err = stream_end(s);
    free(list);
    return err;
}

// -------------------------------------------------------------------------
// GET /api/v1/device
// PUT /api/v1/device   { "name": string, "wled_compat": bool }, either or both
// -------------------------------------------------------------------------

static esp_err_t send_device(httpd_req_t *req)
{
    char name[DEVICE_NAME_MAX + 1];
    device_name_get(name, sizeof(name));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id",               device_id_get());
    cJSON_AddStringToObject(root, "name",             name);
    cJSON_AddBoolToObject  (root, "default_name",     device_name_is_default());
    cJSON_AddStringToObject(root, "model",            BOREALIS_CTRL_MODEL);
    cJSON_AddStringToObject(root, "model_name",       BOREALIS_CTRL_MODEL_NAME);
    cJSON_AddStringToObject(root, "firmware_version", BOREALIS_CTRL_FIRMWARE_VER);
    cJSON_AddStringToObject(root, "hardware_version", BOREALIS_CTRL_HARDWARE_VER);
    cJSON_AddNumberToObject(root, "api_version",      BOREALIS_CTRL_API_VERSION);
    cJSON_AddBoolToObject  (root, "wled_compat",      wled_compat_get_enabled());
    esp_err_t err = send_json(req, root, 200);
    cJSON_Delete(root);
    return err;
}

static esp_err_t handler_get_device(httpd_req_t *req)
{
    return send_device(req);
}

static esp_err_t handler_set_device(httpd_req_t *req)
{
    cJSON *root = read_json_body(req);
    if (root == NULL) return send_error(req, 400, BAD_BODY);

    cJSON *name_node = cJSON_GetObjectItemCaseSensitive(root, "name");
    cJSON *wled_node = cJSON_GetObjectItemCaseSensitive(root, "wled_compat");
    if (wled_node != NULL && !cJSON_IsBool(wled_node)) {
        cJSON_Delete(root);
        return send_error(req, 400, "'wled_compat' must be a boolean");
    }
    // The name can only be left out when there's something else to set.
    if (!cJSON_IsString(name_node) && (name_node != NULL || wled_node == NULL)) {
        cJSON_Delete(root);
        return send_error(req, 400, "'name' must be a string");
    }
    bool set_wled = wled_node != NULL;
    bool wled     = cJSON_IsTrue(wled_node);
    esp_err_t err = name_node != NULL ? device_name_set(name_node->valuestring) : ESP_OK;
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return send_error(req, 400, "'name' must be at most 32 bytes, without control characters");
    }
    if (set_wled && wled_compat_set_enabled(wled) != ESP_OK) {
        return send_error(req, 500, "Saving 'wled_compat' failed");
    }
    return send_device(req);
}

// GET /json, /json/info, ... — WLED's JSON API, while WLED compatibility is
// on. Requests are logged to show what an app asks for.
static esp_err_t handler_wled_json(httpd_req_t *req)
{
    cJSON *root = wled_compat_get_enabled() ? wled_compat_get_json(req->uri) : NULL;
    ESP_LOGI(TAG, "WLED request: GET %s%s", req->uri, root == NULL ? " (not found)" : "");
    if (root == NULL) return send_error(req, 404, "Not found");
    esp_err_t err = send_json(req, root, 200);
    cJSON_Delete(root);
    return err;
}

// POST /json/state (or /json) — replies with the new state if the body has
// "v": true, as WLED does.
static esp_err_t handler_wled_set_state(httpd_req_t *req)
{
    size_t len = strcspn(req->uri, "?");
    bool known = (len == 5 && strncmp(req->uri, "/json", len) == 0) ||
                 (len == 11 && strncmp(req->uri, "/json/state", len) == 0);
    if (!known || !wled_compat_get_enabled()) {
        ESP_LOGI(TAG, "WLED request: POST %s (not found)", req->uri);
        return send_error(req, 404, "Not found");
    }
    char *body = read_body(req);
    ESP_LOGI(TAG, "WLED request: POST %s %.200s", req->uri, body != NULL ? body : "(no body)");
    cJSON *state = body != NULL ? cJSON_Parse(body) : NULL;
    free(body);
    if (!cJSON_IsObject(state)) {
        cJSON_Delete(state);
        return send_error(req, 400, BAD_BODY);
    }
    wled_compat_apply_state(state);
    bool verbose = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(state, "v"));
    cJSON_Delete(state);

    cJSON *reply = verbose ? wled_compat_get_json("/json/state") : cJSON_CreateObject();
    if (!verbose) cJSON_AddBoolToObject(reply, "success", true);
    esp_err_t err = send_json(req, reply, 200);
    cJSON_Delete(reply);
    return err;
}

// GET / — a page to control the light from a browser, through /api/v1.
static esp_err_t handler_index(httpd_req_t *req)
{
    // Compressed by the build (CMakeLists.txt). Every browser accepts gzip.
    extern const char start[] asm("_binary_index_html_gz_start");
    extern const char end[]   asm("_binary_index_html_gz_end");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, start, end - start);
}

// GET /settings/... — where apps send people to change WLED's settings.
static esp_err_t handler_wled_settings(httpd_req_t *req)
{
    ESP_LOGI(TAG, "WLED request: GET %s", req->uri);
    if (!wled_compat_get_enabled()) return send_error(req, 404, "Not found");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req,
        "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Borealis</title></head>"
        "<body style=\"font:17px/1.5 system-ui,sans-serif;max-width:32em;margin:2em auto;padding:0 1em\">"
        "<h1>Nothing to set up</h1>"
        "<p>This is a Borealis controller, not WLED. It always accepts realtime "
        "streams (DDP), for all of its panels.</p>"
        "<p>Go back to your app and check again.</p></body></html>");
}

// POST /api/v1/firmware — body is the signed .bin, streamed into the spare
// OTA slot. On success the light restarts into it a second after replying.
static esp_err_t handler_firmware_update(httpd_req_t *req)
{
    char err[96] = "";
    esp_err_t e = firmware_update_begin(req->content_len, err, sizeof(err));
    if (e == ESP_ERR_INVALID_STATE) return send_error(req, 409, err);
    if (e == ESP_ERR_INVALID_SIZE)  return send_error(req, 413, err);
    if (e != ESP_OK)                return send_error(req, 500, err);

    const size_t chunk = 4096;
    char *buf = malloc(chunk);
    if (buf == NULL) {
        firmware_update_abort();
        return send_error(req, 500, "Out of memory");
    }

    size_t remaining = req->content_len;
    int timeouts = 0;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, remaining < chunk ? remaining : chunk);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
        if (n <= 0) {
            free(buf);
            firmware_update_abort();
            ESP_LOGW(TAG, "Firmware upload stopped with %u bytes to go", (unsigned)remaining);
            return ESP_FAIL; // connection is gone; nothing to reply to
        }
        timeouts = 0;
        if (firmware_update_write(buf, n, err, sizeof(err)) != ESP_OK) {
            free(buf);
            return send_error(req, 400, err);
        }
        remaining -= n;
    }
    free(buf);

    char version[33];
    if (firmware_update_finish(version, sizeof(version), err, sizeof(err)) != ESP_OK) {
        return send_error(req, 400, err);
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject  (root, "success", true);
    cJSON_AddStringToObject(root, "version", version);
    esp_err_t send_err = send_json(req, root, 200);
    cJSON_Delete(root);
    firmware_update_restart_soon();
    return send_err;
}

// -------------------------------------------------------------------------
// Server start / stop
// -------------------------------------------------------------------------

esp_err_t borealis_http_start(void)
{
    if (s_server != NULL) return ESP_OK; // already running

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port          = BOREALIS_HTTP_PORT;
    cfg.max_uri_handlers     = 28;
    cfg.stack_size           = BOARD_STACK(5120);
    // At most this many clients at once; a new connection beyond that closes
    // the least recently used one (lru_purge). Must leave sockets free for
    // the rest of the firmware: the server itself takes 3 more, and the
    // total must stay below CONFIG_LWIP_MAX_SOCKETS.
    cfg.max_open_sockets     = 9;
    cfg.lru_purge_enable     = true;
    cfg.uri_match_fn         = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    // Register URI handlers ---

    static const httpd_uri_t uris[] = {
        {
            .uri     = "/api/v1/scenes",
            .method  = HTTP_GET,
            .handler = handler_get_scenes,
        },
        {
            .uri     = "/api/v1/scenes",
            .method  = HTTP_POST,
            .handler = handler_create_scene,
        },
        {
            .uri     = "/api/v1/scenes/activate",
            .method  = HTTP_POST,
            .handler = handler_activate_scene,
        },
        {
            .uri     = "/api/v1/scenes/*",
            .method  = HTTP_GET,
            .handler = handler_scene_by_id,
        },
        {
            .uri     = "/api/v1/scenes/*",
            .method  = HTTP_DELETE,
            .handler = handler_scene_by_id,
        },
        {
            .uri     = "/api/v1/scenes/*",
            .method  = HTTP_PUT,
            .handler = handler_scene_by_id,
        },
        {
            .uri     = "/api/v1/engines",
            .method  = HTTP_GET,
            .handler = handler_get_engines,
        },
        {
            .uri     = "/api/v1/diagnostics",
            .method  = HTTP_GET,
            .handler = handler_diagnostics,
        },
        {
            .uri     = "/api/v1/lights",
            .method  = HTTP_GET,
            .handler = handler_get_lights,
        },
        {
            .uri     = "/api/v1/device",
            .method  = HTTP_GET,
            .handler = handler_get_device,
        },
        {
            .uri     = "/api/v1/device",
            .method  = HTTP_PUT,
            .handler = handler_set_device,
        },
        {
            .uri     = "/api/v1/audio",
            .method  = HTTP_GET,
            .handler = handler_get_audio,
        },
        {
            .uri     = "/api/v1/lights/power",
            .method  = HTTP_POST,
            .handler = handler_set_power,
        },
        {
            .uri     = "/api/v1/lights/brightness",
            .method  = HTTP_POST,
            .handler = handler_set_brightness,
        },
        {
            .uri     = "/api/v1/lights/color",
            .method  = HTTP_POST,
            .handler = handler_set_color,
        },
        {
            .uri     = "/api/v1/lights/auto_brightness",
            .method  = HTTP_POST,
            .handler = handler_set_auto_brightness,
        },
        {
            .uri     = "/api/v1/lights/auto_brightness/curve",
            .method  = HTTP_POST,
            .handler = handler_set_auto_brightness_curve,
        },
        {
            .uri     = "/api/v1/firmware",
            .method  = HTTP_POST,
            .handler = handler_firmware_update,
        },
        {
            .uri     = "/api/v1/layout",
            .method  = HTTP_GET,
            .handler = handler_get_layout,
        },
        {
            .uri     = "/json*",
            .method  = HTTP_GET,
            .handler = handler_wled_json,
        },
        {
            .uri     = "/json*",
            .method  = HTTP_POST,
            .handler = handler_wled_set_state,
        },
        {
            .uri     = "/settings*",
            .method  = HTTP_GET,
            .handler = handler_wled_settings,
        },
        {
            .uri     = "/presets.json",
            .method  = HTTP_GET,
            .handler = handler_wled_json,
        },
        {
            .uri     = "/",
            .method  = HTTP_GET,
            .handler = handler_index,
        },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        err = httpd_register_uri_handler(s_server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register URI %s: %s", uris[i].uri, esp_err_to_name(err));
        }
    }

    err = wled_ws_start(s_server);
    if (err != ESP_OK) ESP_LOGE(TAG, "WLED WebSocket failed to start: %s", esp_err_to_name(err));

    ESP_LOGI(TAG, "HTTP API listening on port %d", BOREALIS_HTTP_PORT);

    // Reachable again, so the app can see (and update) this firmware: if it
    // has just been installed, keep it.
    firmware_update_confirm();
    return ESP_OK;
}
