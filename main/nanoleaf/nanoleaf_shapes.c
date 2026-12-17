// Panel layer for borealis-S1: finds Nanoleaf Shapes panels and where they
// are, sends them colours, and watches for panels that come and go.
// Implements nanoleaf_fw.h, so the scene engine and API work as on
// borealis-A1.

#include "nanoleaf_fw.h"
#include "shapes_bus.h"
#include "shapes_layout.h"
#include "board.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <stdio.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

static const char *TAG = "nanoleaf_shapes";

// What the bus layer can read. The API and scene engine take the first
// NANOLEAF_MAX_TILES of them.
#define MAX_PANELS        256
#define MAX_LAYOUT_BYTES  (MAX_PANELS * 5 + 64) // a hexagon takes 5

#define UID_BYTES         18   // with its checksum

#define POLL_INTERVAL_MS    50   // what the stock controller does
#define SEARCH_INTERVAL_MS  1000
#define SETTLE_MS           200  // between rediscoveries while panels move
#define POLL_MISSES         3    // in a row before the panels count as changed
#define ROOT_DETECT_MS      20
#define LAYOUT_READS        6    // until two in a row match
#define REPLY_WAIT_MS       100
#define REPLY_GAP_MS        40
#define REPAINT_MS          1000 // panels don't confirm colours, so repeat them

#define COLOUR_CHUNK        6    // bytes per panel in a colour frame
#define MAX_FRAME_BYTES     (2 + MAX_PANELS * COLOUR_CHUNK)

static nanoleaf_network_t s_network;
static SemaphoreHandle_t  s_tile_mutex;
static volatile bool      s_discovering;
static volatile uint32_t  s_generation;

static size_t s_panel_count; // on the bus; can exceed s_network.count

static bool    s_painted;       // someone has set colours since the panels were found
static size_t  s_sent_len;      // of s_work->sent; 0 = send the next frame regardless
static int64_t s_sent_at_us;

// Working memory for discovery and polling, in PSRAM. Used with the mutex held.
typedef struct {
    uint8_t            layout[2][MAX_LAYOUT_BYTES];
    shapes_panel_t     panels[MAX_PANELS];
    uint8_t            poll[MAX_PANELS * 2 + 1];
    nanoleaf_network_t network;
    uint8_t            frame[MAX_FRAME_BYTES];
    uint8_t            sent[MAX_FRAME_BYTES]; // the last frame sent
} work_t;
static work_t *s_work;

// --------------------------------------------------------------------------
// Discovery
// --------------------------------------------------------------------------

static size_t read_layout(uint8_t *out)
{
    const uint8_t root = SHAPES_CMD_ROOT_DETECT, layout = SHAPES_CMD_LAYOUT_DETECT;
    shapes_bus_send(&root, 1);
    vTaskDelay(pdMS_TO_TICKS(ROOT_DETECT_MS));
    return shapes_bus_request(&layout, 1, out, MAX_LAYOUT_BYTES, MAX_LAYOUT_BYTES,
                              SHAPES_LAYOUT_END, REPLY_WAIT_MS, REPLY_GAP_MS);
}

// Read the layout string until two in a row match and make sense: nothing
// on the bus protects it, and long ones can arrive damaged. Returns its
// index in s_work->layout, or -1.
static int read_layout_twice(size_t *len, size_t *count, size_t *supplies)
{
    size_t prev_len = 0;
    for (int i = 0; i < LAYOUT_READS; i++) {
        uint8_t *now = s_work->layout[i & 1], *prev = s_work->layout[!(i & 1)];
        size_t n = read_layout(now);
        if (n == 0 && i == 0) return -1; // nothing connected
        if (n > 0 && n == prev_len && memcmp(now, prev, n) == 0) {
            *count = shapes_layout_parse(now, n, s_work->panels, MAX_PANELS, supplies);
            if (*count > 0) {
                *len = n;
                return i & 1;
            }
        }
        prev_len = n;
    }
    ESP_LOGW(TAG, "Panels answer, but their layout can't be read");
    return -1;
}

// A panel's permanent ID. Each panel the request passes answers 00, the
// addressed one 01 and then its UID. Bus ids are places in the layout.
static bool read_uid(size_t index, uint8_t uid[UID_BYTES])
{
    const uint8_t cmd[] = {SHAPES_CMD_NODE, index & 0xFF, index >> 8, SHAPES_NODE_GET_UID};
    uint8_t reply[MAX_PANELS + UID_BYTES];
    for (int attempt = 0; attempt < 2; attempt++) {
        size_t n = shapes_bus_request(cmd, sizeof(cmd), reply, sizeof(reply), sizeof(reply),
                                      -1, REPLY_GAP_MS, 0);
        size_t at = 0;
        while (at < n && reply[at] == 0x00) at++;
        if (at < n && reply[at] == 0x01 && n - at - 1 == UID_BYTES &&
            shapes_bus_crc_ok(&reply[at + 1], UID_BYTES)) {
            memcpy(uid, &reply[at + 1], UID_BYTES);
            return true;
        }
    }
    return false;
}

// FNV-1a. The tile struct has room for 8 bytes, and the UIDs of two panels
// can share any 8 of theirs.
static void long_id_from_uid(const uint8_t *uid, uint8_t long_id[8])
{
    uint64_t h = 0xCBF29CE484222325ULL;
    for (int i = 0; i < UID_BYTES; i++) h = (h ^ uid[i]) * 0x100000001B3ULL;
    memcpy(long_id, &h, 8);
}

static void build_network(nanoleaf_network_t *net, size_t count)
{
    static const char *KINDS[] = {"unknown panel", "Hexagon", "Triangle", "Mini Triangle"};

    memset(net, 0, sizeof(*net));
    net->count = count < NANOLEAF_MAX_TILES ? count : NANOLEAF_MAX_TILES;
    for (size_t i = 0; i < net->count; i++) {
        const shapes_panel_t *p = &s_work->panels[i];
        nanoleaf_tile_t      *t = &net->tiles[i];

        t->short_id   = i + 1;
        t->n_edges    = p->n_edges;
        t->side_m     = p->side_m;
        t->x          = p->x;
        t->y          = p->y;
        t->rotation   = p->rotation;
        t->positioned = p->positioned;

        // By connector, so a Triangle has two per side.
        if (p->root_conn < NANOLEAF_MAX_EDGES_PER_TILE) {
            t->neighbor_short_id[p->root_conn] =
                p->parent < 0 ? NANOLEAF_SHORT_ID_CONTROLLER : p->parent + 1;
            t->neighbor_edge[p->root_conn] = p->parent_conn;
        }
        if (p->parent >= 0 && p->parent_conn < NANOLEAF_MAX_EDGES_PER_TILE) {
            nanoleaf_tile_t *on = &net->tiles[p->parent];
            on->neighbor_short_id[p->parent_conn] = t->short_id;
            on->neighbor_edge[p->parent_conn]     = p->root_conn;
        }

        uint8_t uid[UID_BYTES];
        if (read_uid(i, uid)) {
            long_id_from_uid(uid, t->long_id);
        } else {
            ESP_LOGW(TAG, "Panel %u didn't give its ID", (unsigned)(i + 1));
            t->long_id[0] = i + 1;
        }
        t->phase_offset = (t->long_id[0] | t->long_id[1] << 8) / 65535.0f * 6.2832f;

        char where[40];
        if (p->parent < 0) snprintf(where, sizeof(where), "at the controller");
        else snprintf(where, sizeof(where), "on connector %d of panel %d", p->parent_conn, p->parent + 1);
        ESP_LOGI(TAG, "Panel %d: %s %s, (%.0f, %.0f) mm, %d°", t->short_id, KINDS[p->kind], where,
                 t->x * 1000, t->y * 1000, t->rotation);
    }
}

static bool same_panels(const nanoleaf_network_t *a, const nanoleaf_network_t *b)
{
    if (a->count != b->count) return false;
    for (int i = 0; i < a->count; i++) {
        const nanoleaf_tile_t *p = &a->tiles[i], *q = &b->tiles[i];
        if (memcmp(p->long_id, q->long_id, sizeof(p->long_id)) != 0 ||
            p->n_edges != q->n_edges || p->side_m != q->side_m || p->x != q->x || p->y != q->y ||
            p->rotation != q->rotation || p->positioned != q->positioned) return false;
    }
    return true;
}

// Find the panels and publish them if anything changed. The caller holds
// the mutex.
static esp_err_t discover_locked(void)
{
    s_discovering = true;
    size_t len = 0, count = 0, supplies = 0;
    nanoleaf_network_t *net = &s_work->network;

    int which = read_layout_twice(&len, &count, &supplies);
    if (which >= 0) {
        ESP_LOGI(TAG, "%u panel(s), %u power supply(ies)", (unsigned)count, (unsigned)supplies);
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, s_work->layout[which], len, ESP_LOG_DEBUG);
        if (count > NANOLEAF_MAX_TILES)
            ESP_LOGW(TAG, "Only the first %d panels are used for now", NANOLEAF_MAX_TILES);
        shapes_layout_place(s_work->panels, count);
        build_network(net, count);
    } else {
        memset(net, 0, sizeof(*net));
    }

    s_panel_count = count;
    if (!same_panels(net, &s_network)) {
        // The scene engine repaints when the generation changes. Until then
        // panels keep what they show.
        s_network = *net;
        s_painted = false;
        s_generation++;
    }
    if (count > 0) {
        // Colours carry the brightness, so each panel can have its own.
        const uint8_t full[] = {SHAPES_CMD_GLOBAL, SHAPES_SET_BRIGHTNESS, 255};
        shapes_bus_send(full, sizeof(full));
    }
    s_sent_len = 0;
    s_discovering = false;
    return count > 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t nanoleaf_discover_tiles(void)
{
    xSemaphoreTake(s_tile_mutex, portMAX_DELAY);
    esp_err_t err = discover_locked();
    xSemaphoreGive(s_tile_mutex);
    return err;
}

// Discovery places the panels, since their layout string says where they are.
esp_err_t nanoleaf_compute_positions(void)
{
    return s_network.count > 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
}

bool     nanoleaf_is_discovering(void) { return s_discovering; }
uint32_t nanoleaf_get_generation(void) { return s_generation; }

const nanoleaf_network_t *nanoleaf_get_network(void) { return &s_network; }

// --------------------------------------------------------------------------
// Colours
//
// One frame colours every panel, so the setters only note what each panel
// should show, and nanoleaf_tile_unlock() sends it all at once.
// --------------------------------------------------------------------------

static inline uint8_t scale(uint8_t v, uint8_t brightness)
{
    return (uint8_t)((v * brightness + 127) / 255);
}

// Send the panels' colours if they changed or are due a repeat. The caller
// holds the mutex.
static void push_colours_locked(void)
{
    if (s_panel_count == 0 || !s_painted) return;

    uint8_t *f = s_work->frame;
    size_t   n = 0;
    f[n++] = SHAPES_CMD_COLOURS;
    f[n++] = 0x03;
    for (size_t i = s_panel_count; i-- > 0;) {
        if (i >= s_network.count) { // past NANOLEAF_MAX_TILES: leave as it is
            f[n++] = 0x01;
            f[n++] = 0xFF;
            continue;
        }
        const nanoleaf_tile_t *t = &s_network.tiles[i];
        f[n++] = 5;
        f[n++] = 0; // fade time, in 0.1 s
        f[n++] = scale(t->r, t->brightness);
        f[n++] = scale(t->g, t->brightness);
        f[n++] = scale(t->b, t->brightness);
        f[n++] = scale(t->w, t->brightness);
    }

    int64_t now = esp_timer_get_time();
    if (n == s_sent_len && memcmp(f, s_work->sent, n) == 0 &&
        now - s_sent_at_us < REPAINT_MS * 1000) return;

    if (shapes_bus_send(f, n) != ESP_OK) {
        s_sent_len = 0;
        return;
    }
    memcpy(s_work->sent, f, n);
    s_sent_len   = n;
    s_sent_at_us = now;
}

static void set_colour(nanoleaf_tile_t *t, uint8_t r, uint8_t g, uint8_t b, uint8_t w, uint8_t brightness)
{
    t->r = r; t->g = g; t->b = b; t->w = w;
    t->brightness = brightness;
    s_painted = true;
}

esp_err_t nanoleaf_set_all(uint8_t r, uint8_t g, uint8_t b, uint8_t w, uint8_t brightness)
{
    for (int i = 0; i < s_network.count; i++) set_colour(&s_network.tiles[i], r, g, b, w, brightness);
    return ESP_OK;
}

esp_err_t nanoleaf_set_tile(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    if (short_id == 0 || short_id > s_network.count) return ESP_ERR_NOT_FOUND;
    set_colour(&s_network.tiles[short_id - 1], r, g, b, 0, brightness);
    return ESP_OK;
}

esp_err_t nanoleaf_update_tile(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    return nanoleaf_set_tile(short_id, r, g, b, brightness);
}

bool nanoleaf_tile_lock(void)
{
    return s_tile_mutex == NULL || xSemaphoreTake(s_tile_mutex, pdMS_TO_TICKS(50)) == pdTRUE;
}

void nanoleaf_tile_unlock(void)
{
    if (s_tile_mutex == NULL) return;
    push_colours_locked();
    xSemaphoreGive(s_tile_mutex);
}

// --------------------------------------------------------------------------
// Monitor
//
// Panels never speak first. Polled, each answers with two bytes (touch and
// status), and the reply ends in CC once a panel has come or gone. Panels
// also ignore new colours unless they are polled, so this never stops.
// --------------------------------------------------------------------------

typedef enum { POLL_OK, POLL_CHANGED, POLL_BAD } poll_result_t;

static poll_result_t poll_locked(void)
{
    const uint8_t cmd = SHAPES_CMD_POLL;
    size_t want = s_panel_count * 2;
    size_t n = shapes_bus_request(&cmd, 1, s_work->poll, want + 1, want, -1, REPLY_GAP_MS, 0);
    if (n == want) return POLL_OK;
    // After a change there can be fewer pairs than before.
    if (n % 2 == 1 && s_work->poll[n - 1] == SHAPES_POLL_CHANGED) return POLL_CHANGED;
    return POLL_BAD;
}

static void monitor_task(void *arg)
{
    (void)arg;
    int misses = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(s_panel_count > 0 ? POLL_INTERVAL_MS : SEARCH_INTERVAL_MS));
        xSemaphoreTake(s_tile_mutex, portMAX_DELAY);

        bool discovered = false;
        if (s_panel_count == 0) {
            if (discover_locked() == ESP_OK) ESP_LOGI(TAG, "Panels connected");
            misses = 0;
        } else {
            poll_result_t r = poll_locked();
            misses = r == POLL_BAD ? misses + 1 : 0;
            if (r == POLL_CHANGED || misses >= POLL_MISSES) {
                ESP_LOGI(TAG, "%s; looking again",
                         r == POLL_CHANGED ? "A panel came or went" : "Panels stopped answering");
                misses = 0;
                discovered = true;
                if (discover_locked() != ESP_OK) ESP_LOGW(TAG, "Panels disconnected, searching");
            }
        }
        nanoleaf_tile_unlock(); // repeats the colours when they're due
        if (discovered) vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    }
}

esp_err_t nanoleaf_init(void)
{
    s_tile_mutex = xSemaphoreCreateMutex();
    s_work = heap_caps_calloc(1, sizeof(*s_work), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_tile_mutex == NULL || s_work == NULL) return ESP_ERR_NO_MEM;

    esp_err_t err = shapes_bus_init();
    if (err != ESP_OK) return err;

    // No panels yet isn't an error: the monitor finds them when they appear.
    if (nanoleaf_discover_tiles() != ESP_OK)
        ESP_LOGW(TAG, "No panels connected; will keep looking");

    if (xTaskCreatePinnedToCore(monitor_task, "nl_monitor", BOARD_STACK(3072), NULL, 5, NULL, 1) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}
