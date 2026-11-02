#include "handlers.h"
#include "borealis_ctrl.h"
#include <nanoleaf_fw.h>
#include <scene_engine.h>
#include <auto_brightness.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <string.h>

static const char *TAG = "borealis_handlers";

// ---------------------------------------------------------------------------
// Param helpers
// ---------------------------------------------------------------------------

// Advance past a map value whose key we're not interested in.
static CborError skip_value(CborValue *it)
{
    return cbor_value_advance(it);
}

// Read a uint8 from a CBOR unsigned integer. Negative integers are rejected
// here: cbor_value_get_uint64() asserts on them, which would abort.
static CborError read_u8(CborValue *it, uint8_t *out)
{
    if (!cbor_value_is_unsigned_integer(it)) return CborErrorIllegalType;
    uint64_t v;
    CborError err = cbor_value_get_uint64(it, &v);
    if (err != CborNoError) return err;
    if (v > 255) return CborErrorDataTooLarge;
    *out = (uint8_t)v;
    return cbor_value_advance(it);
}

// Read a float from a CBOR float, double, or integer value — permissive of
// whichever numeric encoding the client's CBOR library chose.
static CborError read_float(CborValue *it, float *out)
{
    CborError err;
    if (cbor_value_is_float(it)) {
        err = cbor_value_get_float(it, out);
    } else if (cbor_value_is_double(it)) {
        double d;
        err = cbor_value_get_double(it, &d);
        if (err == CborNoError) *out = (float)d;
    } else if (cbor_value_is_integer(it)) {
        int64_t v;
        err = cbor_value_get_int64(it, &v);
        if (err == CborNoError) *out = (float)v;
    } else {
        return CborErrorIllegalType;
    }
    if (err != CborNoError) return err;
    return cbor_value_advance(it);
}

// ---------------------------------------------------------------------------
// get_diagnostics
// ---------------------------------------------------------------------------

static CborError handle_get_diagnostics(const CborValue *params, CborEncoder *result_enc)
{
    (void)params;

    wifi_ap_record_t ap = {0};
    esp_wifi_sta_get_ap_info(&ap);  // best-effort; rssi stays 0 if not connected

    CborEncoder map;
    CborError err = cbor_encoder_create_map(result_enc, &map, 5);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "firmware_version");
    if (err != CborNoError) return err;
    err = cbor_encode_text_stringz(&map, BOREALIS_CTRL_FIRMWARE_VER);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "hardware_version");
    if (err != CborNoError) return err;
    err = cbor_encode_text_stringz(&map, BOREALIS_CTRL_HARDWARE_VER);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "uptime_sec");
    if (err != CborNoError) return err;
    err = cbor_encode_uint(&map, (uint64_t)(esp_timer_get_time() / 1000000));
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "free_heap");
    if (err != CborNoError) return err;
    err = cbor_encode_uint(&map, (uint64_t)esp_get_free_heap_size());
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "wifi_rssi");
    if (err != CborNoError) return err;
    err = cbor_encode_int(&map, (int64_t)ap.rssi);
    if (err != CborNoError) return err;

    return cbor_encoder_close_container(result_enc, &map);
}

// ---------------------------------------------------------------------------
// get_tiles
// ---------------------------------------------------------------------------

static CborError handle_get_tiles(const CborValue *params, CborEncoder *result_enc)
{
    (void)params;

    const nanoleaf_network_t *net = nanoleaf_get_network();

    CborEncoder outer, tiles_array, tile_map;
    CborError err;

    err = cbor_encoder_create_map(result_enc, &outer, 1);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&outer, "tiles");
    if (err != CborNoError) return err;

    err = cbor_encoder_create_array(&outer, &tiles_array, net->count);
    if (err != CborNoError) return err;

    for (int i = 0; i < net->count; i++) {
        const nanoleaf_tile_t *t = &net->tiles[i];

        err = cbor_encoder_create_map(&tiles_array, &tile_map, 5);
        if (err != CborNoError) return err;

        err = cbor_encode_text_stringz(&tile_map, "short_id");
        if (err != CborNoError) return err;
        err = cbor_encode_uint(&tile_map, t->short_id);
        if (err != CborNoError) return err;

        err = cbor_encode_text_stringz(&tile_map, "r");
        if (err != CborNoError) return err;
        err = cbor_encode_uint(&tile_map, t->r);
        if (err != CborNoError) return err;

        err = cbor_encode_text_stringz(&tile_map, "g");
        if (err != CborNoError) return err;
        err = cbor_encode_uint(&tile_map, t->g);
        if (err != CborNoError) return err;

        err = cbor_encode_text_stringz(&tile_map, "b");
        if (err != CborNoError) return err;
        err = cbor_encode_uint(&tile_map, t->b);
        if (err != CborNoError) return err;

        err = cbor_encode_text_stringz(&tile_map, "brightness");
        if (err != CborNoError) return err;
        err = cbor_encode_uint(&tile_map, t->brightness);
        if (err != CborNoError) return err;

        err = cbor_encoder_close_container(&tiles_array, &tile_map);
        if (err != CborNoError) return err;
    }

    err = cbor_encoder_close_container(&outer, &tiles_array);
    if (err != CborNoError) return err;

    return cbor_encoder_close_container(result_enc, &outer);
}

// ---------------------------------------------------------------------------
// set_tile
// ---------------------------------------------------------------------------

static CborError handle_set_tile(const CborValue *params, CborEncoder *result_enc)
{
    CborValue it;
    CborError err = cbor_value_enter_container(params, &it);
    if (err != CborNoError) return err;

    uint8_t short_id = 0, r = 0, g = 0, b = 0, brightness = 255;
    bool got_id = false;

    while (!cbor_value_at_end(&it)) {
        if (!cbor_value_is_text_string(&it)) return CborErrorIllegalType;

        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&it, key, &key_len, &it);
        if (err != CborNoError) return err;

        if      (strcmp(key, "short_id")   == 0) { err = read_u8(&it, &short_id);   got_id = true; }
        else if (strcmp(key, "r")          == 0) { err = read_u8(&it, &r); }
        else if (strcmp(key, "g")          == 0) { err = read_u8(&it, &g); }
        else if (strcmp(key, "b")          == 0) { err = read_u8(&it, &b); }
        else if (strcmp(key, "brightness") == 0) { err = read_u8(&it, &brightness); }
        else                                      { err = skip_value(&it); }

        if (err != CborNoError) return err;
    }

    if (!got_id) return CborErrorUnknownLength;

    esp_err_t hw_err = ESP_ERR_TIMEOUT;
    if (nanoleaf_tile_lock()) {
        hw_err = nanoleaf_set_tile(short_id, r, g, b, brightness);
        nanoleaf_tile_unlock();
    }
    if (hw_err != ESP_OK) {
        ESP_LOGW(TAG, "set_tile(%d) failed: %s", short_id, esp_err_to_name(hw_err));
        // Encode result as null — the UDP layer will still send success:false via
        // borealis_cbor_error_response if we return an error here. Instead encode
        // a minimal null result and return the error so the caller can wrap it.
        cbor_encode_null(result_enc);
        return CborErrorUnknownType;  // signals the UDP layer to emit an error response
    }

    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// set_tiles (broadcast)
// ---------------------------------------------------------------------------

static CborError handle_set_tiles(const CborValue *params, CborEncoder *result_enc)
{
    CborValue it;
    CborError err = cbor_value_enter_container(params, &it);
    if (err != CborNoError) return err;

    uint8_t r = 0, g = 0, b = 0, brightness = 255;

    while (!cbor_value_at_end(&it)) {
        if (!cbor_value_is_text_string(&it)) return CborErrorIllegalType;

        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&it, key, &key_len, &it);
        if (err != CborNoError) return err;

        if      (strcmp(key, "r")          == 0) { err = read_u8(&it, &r); }
        else if (strcmp(key, "g")          == 0) { err = read_u8(&it, &g); }
        else if (strcmp(key, "b")          == 0) { err = read_u8(&it, &b); }
        else if (strcmp(key, "brightness") == 0) { err = read_u8(&it, &brightness); }
        else                                      { err = skip_value(&it); }

        if (err != CborNoError) return err;
    }

    esp_err_t hw_err = ESP_ERR_TIMEOUT;
    if (nanoleaf_tile_lock()) {
        hw_err = nanoleaf_set_all(r, g, b, 0, brightness);
        nanoleaf_tile_unlock();
    }
    if (hw_err != ESP_OK) {
        ESP_LOGW(TAG, "set_tiles failed: %s", esp_err_to_name(hw_err));
        cbor_encode_null(result_enc);
        return CborErrorUnknownType;
    }

    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// set_power
// ---------------------------------------------------------------------------

static CborError handle_set_power(const CborValue *params, CborEncoder *result_enc)
{
    CborValue it;
    CborError err = cbor_value_enter_container(params, &it);
    if (err != CborNoError) return err;

    bool on = true;
    bool got_on = false;

    while (!cbor_value_at_end(&it)) {
        if (!cbor_value_is_text_string(&it)) return CborErrorIllegalType;
        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&it, key, &key_len, &it);
        if (err != CborNoError) return err;

        if (strcmp(key, "on") == 0) {
            if (!cbor_value_is_boolean(&it)) return CborErrorIllegalType;
            err = cbor_value_get_boolean(&it, &on);
            if (err != CborNoError) return err;
            err = cbor_value_advance(&it);
            if (err != CborNoError) return err;
            got_on = true;
        } else {
            err = skip_value(&it);
            if (err != CborNoError) return err;
        }
    }

    if (!got_on) return CborErrorUnknownLength;
    scene_engine_set_power(on);
    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// set_brightness
// ---------------------------------------------------------------------------

static CborError handle_set_brightness(const CborValue *params, CborEncoder *result_enc)
{
    CborValue it;
    CborError err = cbor_value_enter_container(params, &it);
    if (err != CborNoError) return err;

    uint8_t brightness = 255;
    bool got_bri = false;

    while (!cbor_value_at_end(&it)) {
        if (!cbor_value_is_text_string(&it)) return CborErrorIllegalType;
        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&it, key, &key_len, &it);
        if (err != CborNoError) return err;

        if (strcmp(key, "brightness") == 0) {
            err = read_u8(&it, &brightness);
            if (err != CborNoError) return err;
            got_bri = true;
        } else {
            err = skip_value(&it);
            if (err != CborNoError) return err;
        }
    }

    if (!got_bri) return CborErrorUnknownLength;
    scene_engine_set_brightness(brightness);
    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// set_auto_brightness
// ---------------------------------------------------------------------------

static CborError handle_set_auto_brightness(const CborValue *params, CborEncoder *result_enc)
{
    CborValue it;
    CborError err = cbor_value_enter_container(params, &it);
    if (err != CborNoError) return err;

    bool enabled = false;
    bool got_enabled = false;

    while (!cbor_value_at_end(&it)) {
        if (!cbor_value_is_text_string(&it)) return CborErrorIllegalType;
        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&it, key, &key_len, &it);
        if (err != CborNoError) return err;

        if (strcmp(key, "enabled") == 0) {
            if (!cbor_value_is_boolean(&it)) return CborErrorIllegalType;
            err = cbor_value_get_boolean(&it, &enabled);
            if (err != CborNoError) return err;
            err = cbor_value_advance(&it);
            if (err != CborNoError) return err;
            got_enabled = true;
        } else {
            err = skip_value(&it);
            if (err != CborNoError) return err;
        }
    }

    if (!got_enabled) return CborErrorUnknownLength;
    auto_brightness_set_enabled(enabled);
    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// set_auto_brightness_curve
// ---------------------------------------------------------------------------

// Parses one {"lux": .., "brightness": ..} point map. `it` must already be
// positioned at (and enters/leaves) the point map.
static CborError parse_curve_point(CborValue *arr_it, auto_brightness_point_t *out)
{
    if (!cbor_value_is_map(arr_it)) return CborErrorIllegalType;

    CborValue pt_it;
    CborError err = cbor_value_enter_container(arr_it, &pt_it);
    if (err != CborNoError) return err;

    float   lux        = 0.0f;
    uint8_t brightness = 0;

    while (!cbor_value_at_end(&pt_it)) {
        if (!cbor_value_is_text_string(&pt_it)) return CborErrorIllegalType;
        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&pt_it, key, &key_len, &pt_it);
        if (err != CborNoError) return err;

        if (strcmp(key, "lux") == 0) {
            err = read_float(&pt_it, &lux);
        } else if (strcmp(key, "brightness") == 0) {
            err = read_u8(&pt_it, &brightness);
        } else {
            err = skip_value(&pt_it);
        }
        if (err != CborNoError) return err;
    }

    out->lux        = lux;
    out->brightness = brightness;
    return cbor_value_leave_container(arr_it, &pt_it);
}

static CborError handle_set_auto_brightness_curve(const CborValue *params, CborEncoder *result_enc)
{
    CborValue it;
    CborError err = cbor_value_enter_container(params, &it);
    if (err != CborNoError) return err;

    auto_brightness_point_t points[AUTO_BRIGHTNESS_MAX_POINTS];
    uint8_t count = 0;
    bool    got_points = false;

    while (!cbor_value_at_end(&it)) {
        if (!cbor_value_is_text_string(&it)) return CborErrorIllegalType;
        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&it, key, &key_len, &it);
        if (err != CborNoError) return err;

        if (strcmp(key, "points") == 0) {
            if (!cbor_value_is_array(&it)) return CborErrorIllegalType;
            CborValue arr_it;
            err = cbor_value_enter_container(&it, &arr_it);
            if (err != CborNoError) return err;

            while (!cbor_value_at_end(&arr_it)) {
                if (count >= AUTO_BRIGHTNESS_MAX_POINTS) return CborErrorDataTooLarge;
                err = parse_curve_point(&arr_it, &points[count]);
                if (err != CborNoError) return err;
                count++;
            }

            err = cbor_value_leave_container(&it, &arr_it);
            if (err != CborNoError) return err;
            got_points = true;
        } else {
            err = skip_value(&it);
            if (err != CborNoError) return err;
        }
    }

    if (!got_points) return CborErrorUnknownLength;
    if (auto_brightness_set_curve(points, count) != ESP_OK) {
        cbor_encode_null(result_enc);
        return CborErrorUnknownType;
    }
    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// activate_scene
// ---------------------------------------------------------------------------

static CborError handle_activate_scene(const CborValue *params, CborEncoder *result_enc)
{
    CborValue it;
    CborError err = cbor_value_enter_container(params, &it);
    if (err != CborNoError) return err;

    uint32_t scene_id = 0;
    bool got_id = false;

    while (!cbor_value_at_end(&it)) {
        if (!cbor_value_is_text_string(&it)) return CborErrorIllegalType;

        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&it, key, &key_len, &it);
        if (err != CborNoError) return err;

        if (strcmp(key, "scene_id") == 0) {
            if (!cbor_value_is_unsigned_integer(&it)) return CborErrorIllegalType;
            uint64_t v;
            err = cbor_value_get_uint64(&it, &v);
            if (err != CborNoError) return err;
            err = cbor_value_advance(&it);
            if (err != CborNoError) return err;
            scene_id = (uint32_t)v;
            got_id   = true;
        } else {
            err = skip_value(&it);
            if (err != CborNoError) return err;
        }
    }

    if (!got_id) return CborErrorUnknownLength;

    esp_err_t hw_err = scene_engine_activate(scene_id);
    if (hw_err == ESP_ERR_NOT_FOUND) {
        cbor_encode_null(result_enc);
        return CborErrorUnknownType;
    }

    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// streaming_frame — notifies the engine to yield the tile bus
// ---------------------------------------------------------------------------

static CborError handle_streaming_frame(const CborValue *params, CborEncoder *result_enc)
{
    (void)params;
    scene_engine_streaming_keepalive();
    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// streaming_end — explicitly resume the scene engine
// ---------------------------------------------------------------------------

static CborError handle_streaming_end(const CborValue *params, CborEncoder *result_enc)
{
    (void)params;
    scene_engine_streaming_end();
    return cbor_encode_null(result_enc);
}

// ---------------------------------------------------------------------------
// Dispatch table
// ---------------------------------------------------------------------------

static const borealis_method_t k_methods[] = {
    {"get_diagnostics", handle_get_diagnostics},
    {"get_tiles",       handle_get_tiles},
    {"set_tile",        handle_set_tile},
    {"set_tiles",       handle_set_tiles},
    {"activate_scene",  handle_activate_scene},
    {"streaming_frame", handle_streaming_frame},
    {"streaming_end",   handle_streaming_end},
    {"set_power",       handle_set_power},
    {"set_brightness",  handle_set_brightness},
    {"set_auto_brightness",       handle_set_auto_brightness},
    {"set_auto_brightness_curve", handle_set_auto_brightness_curve},
};

CborError borealis_handlers_dispatch(const borealis_request_t *req, CborEncoder *result_enc)
{
    for (size_t i = 0; i < sizeof(k_methods) / sizeof(k_methods[0]); i++) {
        if (strcmp(req->method, k_methods[i].method) == 0) {
            return k_methods[i].handler(&req->params, result_enc);
        }
    }
    ESP_LOGW(TAG, "Unknown method: %s", req->method);
    return CborErrorUnknownType;
}
