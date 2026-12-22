// Panel layer for borealis-S1: finds Nanoleaf Shapes panels and where they
// are, sends them colours, and watches for panels that come and go.
// Implements nanoleaf_fw.h, so the scene engine and API work as on
// borealis-A1.
//
// One task owns the bus. With 500 panels a colour frame takes 30 ms and a
// poll 20 ms, so nobody waits for them: the mutex only guards the panel
// table, and the task sends the newest colours as often as the bus allows.

#include "nanoleaf_fw.h"
#include "shapes_bus.h"
#include "shapes_layout.h"
#include "board.h"
#include <esp_attr.h>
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
// NANOLEAF_MAX_TILES of them; the rest stay as they are.
#define MAX_PANELS        512
#define MAX_LAYOUT_BYTES  (MAX_PANELS * 8) // a hexagon or Triangle takes 5, a Square 7

#define POLL_INTERVAL_MS    50   // what the stock controller does
#define POLL_BUS_SHARE      5    // poll less often once polls would take over 1/5 of the time
#define SEARCH_INTERVAL_MS  1000
#define SETTLE_MS           200  // between rediscoveries while panels move
#define POLL_MISSES         3    // in a row before the panels count as changed
#define ROOT_DETECT_MS      20
#define LAYOUT_READS        6    // until two match
#define REPLY_WAIT_MS       100
#define REPLY_GAP_MS        40
#define LOG_PANELS          32   // up to this many, list each panel in the log
#define REPAINT_MS          1000 // panels don't confirm colours, so repeat them

#define COLOUR_CHUNK        6    // bytes per panel in a colour frame
#define MAX_FRAME_BYTES     (2 + MAX_PANELS * COLOUR_CHUNK)

static EXT_RAM_BSS_ATTR nanoleaf_network_t s_network; // written with the mutex held
static SemaphoreHandle_t  s_tile_mutex;
static TaskHandle_t       s_bus_task;
static SemaphoreHandle_t  s_ready;       // given once the first discovery is over
static esp_err_t          s_bus_err;
static volatile bool      s_discovering;
static volatile bool      s_rescan;      // discover again
static volatile uint32_t  s_generation;
static volatile bool      s_painted;     // someone has set colours since the panels were found
static nanoleaf_bus_stats_t s_stats;

// The rest belongs to the bus task.
static size_t  s_panel_count; // on the bus; can exceed s_network.count
static size_t  s_sent_len;    // of s_work->sent; 0 = send the next frame regardless
static int64_t s_sent_at_us;
static uint32_t s_frames;     // sent since s_frames_since_us
static int64_t s_frames_since_us;

// Its working memory, in PSRAM.
typedef struct {
    uint8_t            layout[LAYOUT_READS][MAX_LAYOUT_BYTES];
    size_t             layout_len[LAYOUT_READS];
    uint8_t            voted[MAX_LAYOUT_BYTES];
    shapes_panel_t     panels[MAX_PANELS];
    uint8_t            poll[MAX_PANELS * 4]; // twice what it takes, for panels added since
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

// Take each bit's majority over the reads of the commonest length. Long
// strings can arrive with stray bits, different ones each time, so it can
// be that no two match although most of each is right.
static size_t vote_on_layout(void)
{
    size_t len = 0;
    int    votes = 0;
    for (int i = 0; i < LAYOUT_READS; i++) {
        int same = 0;
        for (int j = 0; j < LAYOUT_READS; j++) same += s_work->layout_len[j] == s_work->layout_len[i];
        if (same > votes) {
            votes = same;
            len = s_work->layout_len[i];
        }
    }
    if (len == 0 || votes < 3) return 0;

    for (size_t at = 0; at < len; at++) {
        uint8_t out = 0;
        for (int bit = 0; bit < 8; bit++) {
            int ones = 0;
            for (int i = 0; i < LAYOUT_READS; i++)
                if (s_work->layout_len[i] == len) ones += s_work->layout[i][at] >> bit & 1;
            if (ones * 2 > votes) out |= 1 << bit;
        }
        s_work->voted[at] = out;
    }
    return len;
}

// Read the layout string until two reads match and make sense, since
// nothing on the bus protects it. Returns the number of panels, now in
// s_work->panels, or 0.
static size_t find_panels(size_t *supplies)
{
    memset(s_work->layout_len, 0, sizeof(s_work->layout_len));
    for (int i = 0; i < LAYOUT_READS; i++) {
        uint8_t *now = s_work->layout[i];
        size_t n = s_work->layout_len[i] = read_layout(now);
        if (n == 0 && i == 0) return 0; // nothing connected
        for (int j = 0; j < i && n > 0; j++) {
            if (s_work->layout_len[j] != n || memcmp(now, s_work->layout[j], n) != 0) continue;
            size_t count = shapes_layout_parse(now, n, s_work->panels, MAX_PANELS, supplies);
            if (count > 0) {
                ESP_LOG_BUFFER_HEX_LEVEL(TAG, now, n, ESP_LOG_DEBUG);
                return count;
            }
            break; // twice the same, but it makes no sense
        }
    }
    size_t n = vote_on_layout();
    size_t count = n == 0 ? 0 : shapes_layout_parse(s_work->voted, n, s_work->panels, MAX_PANELS, supplies);
    if (count > 0) ESP_LOGW(TAG, "Layout reads differ; went by the majority");
    else ESP_LOGW(TAG, "Panels answer, but their layout can't be read, or there are over %d", MAX_PANELS);
    return count;
}

// A phase in [0, 2 pi) for each place in the layout, unlike its neighbours'
// and the same after every restart.
static float phase_of(size_t index)
{
    uint32_t h = (uint32_t)(index + 1) * 2654435761u;
    return (h >> 16) / 65536.0f * 6.2832f;
}

static void build_network(nanoleaf_network_t *net, size_t count)
{
    // As in docs/http-api.md.
    static const char *const SHAPES[SHAPES_KIND_COUNT] = {
        [SHAPES_UNKNOWN]          = "unknown",
        [SHAPES_HEXAGON]          = "hexagon",
        [SHAPES_TRIANGLE]         = "triangle",
        [SHAPES_MINI_TRIANGLE]    = "mini_triangle",
        [SHAPES_ELEMENTS_HEXAGON] = "elements_hexagon",
        [SHAPES_SQUARE]           = "square",
        [SHAPES_SMALL_SQUARE]     = "small_square",
    };

    memset(net, 0, sizeof(*net));
    net->count = count < NANOLEAF_MAX_TILES ? count : NANOLEAF_MAX_TILES;
    for (size_t i = 0; i < net->count; i++) {
        const shapes_panel_t *p = &s_work->panels[i];
        nanoleaf_tile_t      *t = &net->tiles[i];

        t->short_id   = i + 1;
        t->shape      = SHAPES[p->kind];
        t->n_edges    = p->n_edges;
        t->side_m     = p->side_m;
        t->x          = p->x;
        t->y          = p->y;
        t->rotation   = p->rotation;
        t->positioned = p->positioned;
        t->phase_offset = phase_of(i);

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

        if (net->count > LOG_PANELS) continue;
        char where[40];
        if (p->parent < 0) snprintf(where, sizeof(where), "at the controller");
        else snprintf(where, sizeof(where), "on connector %d of panel %d", p->parent_conn, p->parent + 1);
        ESP_LOGI(TAG, "Panel %d: %s %s, (%.0f, %.0f) mm, %d°", t->short_id, t->shape, where,
                 t->x * 1000, t->y * 1000, t->rotation);
    }
}

// A panel swapped for another of its kind counts as the same: it gets the
// next repeat of the colours.
static bool same_panels(const nanoleaf_network_t *a, const nanoleaf_network_t *b)
{
    if (a->count != b->count) return false;
    for (int i = 0; i < a->count; i++) {
        const nanoleaf_tile_t *p = &a->tiles[i], *q = &b->tiles[i];
        if (p->shape != q->shape || p->n_edges != q->n_edges || p->side_m != q->side_m || p->x != q->x || p->y != q->y ||
            p->rotation != q->rotation || p->positioned != q->positioned) return false;
    }
    return true;
}

// Find the panels and publish them if anything changed. The mutex is only
// held to publish.
static bool discover(void)
{
    int64_t start = esp_timer_get_time();
    s_discovering = true;
    nanoleaf_network_t *net = &s_work->network;

    size_t supplies = 0;
    size_t count = find_panels(&supplies);
    if (count > 0) {
        ESP_LOGI(TAG, "%u panel(s), %u power supply(ies)", (unsigned)count, (unsigned)supplies);
        if (count > NANOLEAF_MAX_TILES)
            ESP_LOGW(TAG, "Only the first %d panels are used", NANOLEAF_MAX_TILES);
        shapes_layout_place(s_work->panels, count);
        build_network(net, count);
        // Colours carry the brightness, so each panel can have its own.
        const uint8_t full[] = {SHAPES_CMD_GLOBAL, SHAPES_SET_BRIGHTNESS, 255};
        shapes_bus_send(full, sizeof(full));
        s_stats.discoveries++;
        s_stats.discovery_ms = (uint32_t)((esp_timer_get_time() - start) / 1000);
    } else {
        memset(net, 0, sizeof(*net));
        supplies = 0;
    }

    s_panel_count    = count;
    s_sent_len       = 0;
    s_stats.supplies = supplies;

    xSemaphoreTake(s_tile_mutex, portMAX_DELAY);
    if (!same_panels(net, &s_network)) {
        // The scene engine repaints when the generation changes. Until then
        // panels keep what they show.
        s_network = *net;
        s_painted = false;
        s_generation++;
    }
    s_discovering = false;
    xSemaphoreGive(s_tile_mutex);
    return count > 0;
}

// The bus task does it, after this returns.
esp_err_t nanoleaf_discover_tiles(void)
{
    if (s_bus_task == NULL) return ESP_ERR_INVALID_STATE;
    s_rescan = true;
    xTaskNotifyGive(s_bus_task);
    return ESP_OK;
}

// Discovery places the panels, since their layout string says where they are.
esp_err_t nanoleaf_compute_positions(void)
{
    return s_network.count > 0 ? ESP_OK : ESP_ERR_INVALID_STATE;
}

bool     nanoleaf_is_discovering(void) { return s_discovering; }
uint32_t nanoleaf_get_generation(void) { return s_generation; }

const nanoleaf_network_t *nanoleaf_get_network(void) { return &s_network; }

bool nanoleaf_get_bus_stats(nanoleaf_bus_stats_t *out)
{
    *out = s_stats;
    return true;
}

// --------------------------------------------------------------------------
// Colours
//
// One frame colours every panel, so the setters only note what each panel
// should show, and nanoleaf_tile_unlock() has the bus task send it.
// --------------------------------------------------------------------------

static inline uint8_t scale(uint8_t v, uint8_t brightness)
{
    return (uint8_t)((v * brightness + 127) / 255);
}

// Count frames over a second at a time.
static void update_frame_rate(int64_t now)
{
    if (now - s_frames_since_us < 1000000) return;
    s_stats.frame_rate = s_frames * 1e6f / (float)(now - s_frames_since_us);
    s_frames = 0;
    s_frames_since_us = now;
}

// Send the panels' colours if they changed or are due a repeat.
static void push_colours(void)
{
    if (s_panel_count == 0 || !s_painted) return;

    uint8_t *f = s_work->frame;
    size_t   n = 0;
    f[n++] = SHAPES_CMD_COLOURS;
    f[n++] = 0x03;
    xSemaphoreTake(s_tile_mutex, portMAX_DELAY);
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
    xSemaphoreGive(s_tile_mutex);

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
    s_frames++;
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

esp_err_t nanoleaf_set_tile(uint16_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    if (short_id == 0 || short_id > s_network.count) return ESP_ERR_NOT_FOUND;
    set_colour(&s_network.tiles[short_id - 1], r, g, b, 0, brightness);
    return ESP_OK;
}

esp_err_t nanoleaf_update_tile(uint16_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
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
    xSemaphoreGive(s_tile_mutex);
    if (s_bus_task != NULL) xTaskNotifyGive(s_bus_task);
}

// --------------------------------------------------------------------------
// Bus task
//
// Panels never speak first. Polled, each answers with two bytes (touch and
// status), and the reply ends in CC once a panel has come or gone. Panels
// also ignore new colours unless they are polled, so polling never stops,
// however busy the bus is.
// --------------------------------------------------------------------------

typedef enum { POLL_OK, POLL_CHANGED, POLL_BAD } poll_result_t;

static poll_result_t poll(void)
{
    const uint8_t cmd = SHAPES_CMD_POLL;
    size_t want = s_panel_count * 2;
    int64_t start = esp_timer_get_time();
    size_t n = shapes_bus_request(&cmd, 1, s_work->poll, sizeof(s_work->poll), want, -1,
                                  REPLY_GAP_MS, REPLY_GAP_MS);
    if (n == want) {
        s_stats.poll_us = (uint32_t)(esp_timer_get_time() - start);
        return POLL_OK;
    }
    // After a change there can be fewer pairs than before.
    if (n > want || (n % 2 == 1 && s_work->poll[n - 1] == SHAPES_POLL_CHANGED)) return POLL_CHANGED;
    s_stats.polls_failed++;
    return POLL_BAD;
}

static void bus_task(void *arg)
{
    (void)arg;
    // Here rather than in nanoleaf_init(), so its interrupt is on this core,
    // away from Wi-Fi's.
    s_bus_err = shapes_bus_init();
    if (s_bus_err != ESP_OK) {
        xSemaphoreGive(s_ready);
        vTaskDelete(NULL);
    }
    // No panels yet isn't an error: they're found when they appear.
    if (!discover()) ESP_LOGW(TAG, "No panels connected; will keep looking");
    xSemaphoreGive(s_ready);

    int     misses = 0;
    int64_t next_poll_us = 0;
    while (true) {
        update_frame_rate(esp_timer_get_time());

        if (s_panel_count == 0) {
            vTaskDelay(pdMS_TO_TICKS(SEARCH_INTERVAL_MS));
            s_rescan = false;
            if (discover()) ESP_LOGI(TAG, "Panels connected");
            next_poll_us = 0;
            continue;
        }

        // Until the next poll is due or there are new colours.
        int64_t left_us = next_poll_us - esp_timer_get_time();
        if (left_us > 0) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(left_us / 1000) + 1);

        if (esp_timer_get_time() >= next_poll_us) {
            poll_result_t r = poll();
            misses = r == POLL_BAD ? misses + 1 : 0;
            if (r == POLL_CHANGED || misses >= POLL_MISSES) {
                ESP_LOGI(TAG, "%s; looking again",
                         r == POLL_CHANGED ? "A panel came or went" : "Panels stopped answering");
                s_rescan = true;
            }
            int64_t interval_us = (int64_t)s_stats.poll_us * POLL_BUS_SHARE;
            if (interval_us < POLL_INTERVAL_MS * 1000) interval_us = POLL_INTERVAL_MS * 1000;
            next_poll_us = esp_timer_get_time() + interval_us;
        }

        if (s_rescan) {
            s_rescan = false;
            misses = 0;
            if (!discover()) ESP_LOGW(TAG, "Panels disconnected, searching");
            else vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
            next_poll_us = 0;
            continue; // poll first, or the panels may ignore the colours
        }
        push_colours();
    }
}

esp_err_t nanoleaf_init(void)
{
    s_tile_mutex = xSemaphoreCreateMutex();
    s_ready      = xSemaphoreCreateBinary();
    s_work = heap_caps_calloc(1, sizeof(*s_work), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_tile_mutex == NULL || s_ready == NULL || s_work == NULL) return ESP_ERR_NO_MEM;

    if (xTaskCreatePinnedToCore(bus_task, "nl_bus", BOARD_STACK(3072), NULL, 5, &s_bus_task, 1) != pdPASS)
        return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_ready, portMAX_DELAY);
    if (s_bus_err != ESP_OK) s_bus_task = NULL;
    return s_bus_err;
}
