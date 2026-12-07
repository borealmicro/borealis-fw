#include "nanoleaf_fw.h"
#include "nanoleaf_hw.h"
#include "nanoleaf_protocol.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <math.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

static const char *TAG = "nanoleaf_fw";

static nanoleaf_network_t s_network;
static SemaphoreHandle_t  s_tile_mutex;

// Set while discovery holds the tile bus, so others can skip it quietly.
static volatile bool      s_discovering = false;
// Bumped whenever the tile network changes (see nanoleaf_get_generation()).
static volatile uint32_t  s_generation  = 0;

// Physical tile properties for this installation.
// n_edges and side_m are copied into each tile struct so future mixed networks
// (e.g. a hexagon hub with triangle satellites) can use per-tile values.
#define NANOLEAF_TILE_N_EDGES  3
#define NANOLEAF_TILE_SIDE_M   0.25f

#define F_PI  3.14159265f

// Compute the centroid-to-neighbour-centroid offset for edge `e` of a tile.
//
// Coordinate system: x+ right, y+ up. Positions are in metres.
// Edge numbering is CCW on the back face (CW from the viewer).
// At rotation=0 edge 0 points at 270° (bottom); each degree of rotation turns
// the tile CW (from the viewer), retreating all edge directions by that amount.
//
// CC distance = side_m / tan(π/n_edges) = 2 × apothem.
static void edge_offset(uint8_t n_edges, float side_m, uint16_t rotation, int e,
                        float *dx, float *dy)
{
    float cc    = side_m / tanf(F_PI / n_edges);
    float angle = fmodf(270.0f - (float)rotation - e * (360.0f / n_edges), 360.0f);
    if (angle < 0.0f) angle += 360.0f;
    float rad = angle * (F_PI / 180.0f);
    *dx = cc * cosf(rad);
    *dy = cc * sinf(rad);
}

// Stable per-tile animation phase in [0, 2π], derived from the tile's long ID.
static float phase_from_long_id(const uint8_t *long_id)
{
    uint32_t seed = 0;
    for (int b = 0; b < 8; b++) seed ^= ((uint32_t)long_id[b] << (b & 3) * 8);
    return (float)(seed & 0xFFFF) / 65535.0f * 6.2832f;
}

// --------------------------------------------------------------------------
// Internal helpers
// --------------------------------------------------------------------------

static nanoleaf_tile_t *find_tile_by_long_id(nanoleaf_network_t *net, const uint8_t *long_id)
{
    for (int i = 0; i < net->count; i++) {
        if (memcmp(net->tiles[i].long_id, long_id, 8) == 0)
            return &net->tiles[i];
    }
    return NULL;
}

static nanoleaf_tile_t *find_tile_by_short_id(nanoleaf_network_t *net, uint8_t short_id)
{
    for (int i = 0; i < net->count; i++) {
        if (net->tiles[i].short_id == short_id)
            return &net->tiles[i];
    }
    return NULL;
}

static nanoleaf_tile_t *add_tile(nanoleaf_network_t *net, const uint8_t *long_id, uint8_t short_id)
{
    if (net->count >= NANOLEAF_MAX_TILES) {
        ESP_LOGE(TAG, "Max tile count reached");
        return NULL;
    }
    nanoleaf_tile_t *t = &net->tiles[net->count++];
    memset(t, 0, sizeof(*t));
    memcpy(t->long_id, long_id, 8);
    t->short_id = short_id;
    memset(t->neighbor_short_id, NANOLEAF_NO_NEIGHBOR, sizeof(t->neighbor_short_id));
    memset(t->neighbor_edge,     NANOLEAF_NO_EDGE,     sizeof(t->neighbor_edge));
    t->n_edges    = NANOLEAF_TILE_N_EDGES;
    t->side_m     = NANOLEAF_TILE_SIDE_M;
    t->positioned = false;
    return t;
}

// --------------------------------------------------------------------------
// Discovery
// --------------------------------------------------------------------------

// The discovery walk itself. The caller holds the tile mutex. `quiet` keeps
// "no root tile" out of the log, for the monitor's repeated probes.
static esp_err_t discover_tiles_locked(bool quiet)
{
    nanoleaf_network_t *network = &s_network;
    memset(network, 0, sizeof(*network));

    uint8_t queue[NANOLEAF_MAX_TILES];
    int q_head = 0, q_tail = 0;
    uint8_t next_short_id = 1;

    uint8_t long_id[8];
    esp_err_t err = nanoleaf_edge_pin_select();
    if (err != ESP_OK) return err;

    vTaskDelay(pdMS_TO_TICKS(10));

    uint8_t dummy = 0x00;
    nanoleaf_uart_send(&dummy, sizeof(dummy));
    nanoleaf_uart_flush();
    vTaskDelay(pdMS_TO_TICKS(5));
    nanoleaf_uart_flush();

    err = nanoleaf_cmd_read_long_id(long_id);
    nanoleaf_edge_pin_release();

    if (err != ESP_OK) {
        if (!quiet) ESP_LOGW(TAG, "No root tile found");
        return err;
    }

    err = nanoleaf_cmd_assign_short_id(long_id, next_short_id);
    if (err != ESP_OK) return err;

    uint8_t root_short_id = next_short_id;
    add_tile(network, long_id, next_short_id);
    queue[q_tail++] = next_short_id;
    ESP_LOGI(TAG, "Root tile assigned short ID %d", next_short_id);
    next_short_id++;

    while (q_head < q_tail) {
        uint8_t current_id = queue[q_head++];
        bool is_root = (current_id == root_short_id);
        nanoleaf_tile_t *tile = find_tile_by_short_id(network, current_id);

        ESP_LOGI(TAG, "Exploring tile %d", current_id);

        for (int edge = 0; edge < tile->n_edges; edge++) {
            if (is_root) nanoleaf_edge_pin_float();

            nanoleaf_cmd_set_edge_pin(current_id, 1 << edge);

            // Wait for the driven edge to propagate to the neighbour and for
            // the neighbour's firmware to arm itself. 20 ms guarantees at
            // least one full FreeRTOS tick even at 50 Hz tick rate, and gives
            // tiles that poll their edge input (rather than using an interrupt)
            // a full poll period of margin before we attempt a read.
            vTaskDelay(pdMS_TO_TICKS(20));

            bool is_controller_edge = is_root && nanoleaf_edge_pin_is_driven();

            if (is_root) nanoleaf_edge_pin_release();

            if (is_controller_edge) {
                nanoleaf_cmd_set_edge_pin(current_id, 0x00);
                tile->neighbor_short_id[edge] = NANOLEAF_SHORT_ID_CONTROLLER;
                ESP_LOGI(TAG, "Root tile edge %d faces the controller", edge);
                continue;
            }

            err = nanoleaf_cmd_read_long_id(long_id);

            nanoleaf_cmd_set_edge_pin(current_id, 0x00);

            if (err != ESP_OK) {
                continue; // genuinely no tile on this edge
            }

            nanoleaf_tile_t *neighbor = find_tile_by_long_id(network, long_id);
            if (neighbor == NULL) {
                err = nanoleaf_cmd_assign_short_id(long_id, next_short_id);
                if (err != ESP_OK) continue;

                neighbor = add_tile(network, long_id, next_short_id);
                if (neighbor == NULL) continue;

                queue[q_tail++] = next_short_id;
                ESP_LOGI(TAG, "Tile %d edge %d → new tile %d", current_id, edge, next_short_id);
                next_short_id++;
            } else {
                ESP_LOGI(TAG, "Tile %d edge %d → known tile %d", current_id, edge, neighbor->short_id);
            }

            tile->neighbor_short_id[edge] = neighbor->short_id;
        }
    }

    // Resolve back-edges
    for (int i = 0; i < network->count; i++) {
        nanoleaf_tile_t *a = &network->tiles[i];
        for (int xe = 0; xe < a->n_edges; xe++) {
            if (a->neighbor_short_id[xe] == NANOLEAF_NO_NEIGHBOR)         continue;
            if (a->neighbor_short_id[xe] == NANOLEAF_SHORT_ID_CONTROLLER) continue;

            nanoleaf_tile_t *b = find_tile_by_short_id(network, a->neighbor_short_id[xe]);
            if (b == NULL) continue;

            for (int ye = 0; ye < b->n_edges; ye++) {
                if (b->neighbor_short_id[ye] == a->short_id) {
                    a->neighbor_edge[xe] = (uint8_t)ye;
                    b->neighbor_edge[ye] = (uint8_t)xe;
                    break;
                }
            }
        }
    }

    ESP_LOGI(TAG, "Discovery complete: %d tile(s) found", network->count);
    return ESP_OK;
}

// Discover and position the tiles, then tell everyone the network changed.
// The caller holds the tile mutex.
static esp_err_t discover_and_position_locked(bool quiet)
{
    s_discovering = true;
    esp_err_t err = discover_tiles_locked(quiet);
    // Positioning is best-effort; effects degrade gracefully if it fails.
    if (err == ESP_OK && nanoleaf_compute_positions() != ESP_OK)
        ESP_LOGW(TAG, "Position computation failed; spatial effects will use fallback");
    s_discovering = false;
    s_generation++;
    return err;
}

esp_err_t nanoleaf_discover_tiles(void)
{
    if (s_tile_mutex != NULL) xSemaphoreTake(s_tile_mutex, portMAX_DELAY);
    esp_err_t err = discover_and_position_locked(false);
    if (s_tile_mutex != NULL) xSemaphoreGive(s_tile_mutex);
    return err;
}

bool nanoleaf_is_discovering(void)
{
    return s_discovering;
}

uint32_t nanoleaf_get_generation(void)
{
    return s_generation;
}

// --------------------------------------------------------------------------
// Spatial position computation
// --------------------------------------------------------------------------

esp_err_t nanoleaf_compute_positions(void)
{
    nanoleaf_network_t *net = &s_network;
    if (net->count == 0) return ESP_ERR_INVALID_STATE;

    uint8_t queue[NANOLEAF_MAX_TILES];
    int q_head = 0, q_tail = 0;

    nanoleaf_tile_t *root = &net->tiles[0];
    root->x = 0.0f;
    root->y = 0.0f;

    // The controller connects to the physical bottom edge (270°). Find which
    // numbered edge that is — it determines the root tile's rotation.
    int controller_edge = -1;
    for (int e = 0; e < root->n_edges; e++) {
        if (root->neighbor_short_id[e] == NANOLEAF_SHORT_ID_CONTROLLER) {
            controller_edge = e;
            break;
        }
    }
    if (controller_edge < 0) {
        ESP_LOGW(TAG, "Root tile: controller edge not detected; defaulting rotation=0");
        root->rotation = 0;
    } else {
        // For edge e to point at 270° (bottom): 270 - rotation - e*(360/n) = 270
        // → rotation = (360 - e*(360/n)) % 360
        int step = 360 / root->n_edges;
        root->rotation = (uint16_t)((360 - controller_edge * step) % 360);
        ESP_LOGI(TAG, "Root tile controller on edge %d → rotation=%d°",
                 controller_edge, root->rotation);
    }
    root->positioned = true;
    root->phase_offset = phase_from_long_id(root->long_id);

    queue[q_tail++] = 0;

    bool visited[NANOLEAF_MAX_TILES] = {false};
    visited[0] = true;

    while (q_head < q_tail) {
        uint8_t tidx = queue[q_head++];
        nanoleaf_tile_t *t = &net->tiles[tidx];

        for (int e = 0; e < t->n_edges; e++) {
            uint8_t nbr_id = t->neighbor_short_id[e];
            if (nbr_id == NANOLEAF_NO_NEIGHBOR || nbr_id == NANOLEAF_SHORT_ID_CONTROLLER)
                continue;

            nanoleaf_tile_t *nbr = find_tile_by_short_id(net, nbr_id);
            if (nbr == NULL) continue;

            int nbr_idx = (int)(nbr - net->tiles);
            if (visited[nbr_idx]) continue;

            visited[nbr_idx] = true;

            // Place neighbour centroid along the direction of parent's edge e.
            float dx, dy;
            edge_offset(t->n_edges, t->side_m, t->rotation, e, &dx, &dy);
            nbr->x = t->x + dx;
            nbr->y = t->y + dy;

            // Neighbour shape is the same as the parent's.
            nbr->n_edges = t->n_edges;
            nbr->side_m  = t->side_m;

            // Neighbour rotation: edge f of the neighbour points back toward the parent
            // (opposite direction to edge e). Derived from the edge direction equation:
            //   rotation_nbr = (rotation_parent + (e - f) * step + 540) % 360
            // +540 = +180 (reverse) + 360 (ensure positive) for all valid e, f, n.
            int step = 360 / t->n_edges;
            int f    = t->neighbor_edge[e];
            nbr->rotation = (uint16_t)(((int)t->rotation + (e - f) * step + 540) % 360);

            nbr->positioned = true;
            nbr->phase_offset = phase_from_long_id(nbr->long_id);

            queue[q_tail++] = (uint8_t)nbr_idx;
        }
    }

    int unpositioned = 0;
    for (int i = 0; i < net->count; i++) {
        if (!net->tiles[i].positioned) {
            ESP_LOGW(TAG, "Tile %d could not be positioned (disconnected?)", net->tiles[i].short_id);
            unpositioned++;
        }
    }

    ESP_LOGI(TAG, "Positions computed for %d/%d tiles", net->count - unpositioned, net->count);
    return ESP_OK;
}

// --------------------------------------------------------------------------
// Tile bus mutex
// --------------------------------------------------------------------------

bool nanoleaf_tile_lock(void)
{
    if (s_tile_mutex == NULL) return true; // not yet initialised — allow (init path)
    return xSemaphoreTake(s_tile_mutex, pdMS_TO_TICKS(50)) == pdTRUE;
}

void nanoleaf_tile_unlock(void)
{
    if (s_tile_mutex != NULL)
        xSemaphoreGive(s_tile_mutex);
}

// --------------------------------------------------------------------------
// Broadcast control
// --------------------------------------------------------------------------

esp_err_t nanoleaf_set_all(uint8_t r, uint8_t g, uint8_t b, uint8_t w, uint8_t brightness)
{
    esp_err_t err = nanoleaf_cmd_fade_color(NANOLEAF_SHORT_ID_ALL, r, g, b, w, 0);
    if (err != ESP_OK) return err;
    err = nanoleaf_cmd_set_brightness(NANOLEAF_SHORT_ID_ALL, brightness);
    if (err != ESP_OK) return err;

    for (int i = 0; i < s_network.count; i++) {
        nanoleaf_tile_t *t = &s_network.tiles[i];
        t->r = r; t->g = g; t->b = b; t->w = w;
        t->brightness = brightness;
    }
    return ESP_OK;
}

esp_err_t nanoleaf_set_tile(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    esp_err_t err = nanoleaf_cmd_fade_color(short_id, r, g, b, 0, 0);
    if (err != ESP_OK) return err;
    err = nanoleaf_cmd_set_brightness(short_id, brightness);
    if (err != ESP_OK) return err;

    nanoleaf_tile_t *t = find_tile_by_short_id(&s_network, short_id);
    if (t) {
        t->r = r; t->g = g; t->b = b; t->w = 0;
        t->brightness = brightness;
    }
    return ESP_OK;
}

esp_err_t nanoleaf_update_tile(uint8_t short_id, uint8_t r, uint8_t g, uint8_t b, uint8_t brightness)
{
    nanoleaf_tile_t *t = find_tile_by_short_id(&s_network, short_id);
    if (t == NULL) return ESP_ERR_NOT_FOUND;

    if (t->r != r || t->g != g || t->b != b || t->w != 0) {
        esp_err_t err = nanoleaf_cmd_fade_color(short_id, r, g, b, 0, 0);
        if (err != ESP_OK) return err;
        t->r = r; t->g = g; t->b = b; t->w = 0;
    }
    if (t->brightness != brightness) {
        esp_err_t err = nanoleaf_cmd_set_brightness(short_id, brightness);
        if (err != ESP_OK) return err;
        t->brightness = brightness;
    }
    return ESP_OK;
}

const nanoleaf_network_t *nanoleaf_get_network(void)
{
    return &s_network;
}

// --------------------------------------------------------------------------
// Tile monitor
//
// Tiles take their power from the controller, so ones plugged in after boot
// start fresh, without short IDs, and boot-time discovery never saw them.
// Once a second the monitor checks the root tile, which always answers while
// connected:
//  - no tiles: run the root-tile probe (the start of discovery), and discover
//    the whole layout once a tile answers;
//  - tiles connected: check the root tile still answers. If it misses two
//    checks in a row, the tiles were unplugged (or lost power, and with it
//    their IDs), so forget them and go back to searching. One miss isn't
//    enough: in testing the root tile skipped a reply about 28 s after every
//    boot (and again ~30 s later) while still connected.
//  - every minute, ping every other tile too. This is the controller's
//    heartbeat: tiles that don't hear from it reset. The root tile already
//    gets one every second from the check above.
// --------------------------------------------------------------------------

#define MONITOR_INTERVAL_MS  1000
#define MONITOR_ROOT_MISSES  2
#define MONITOR_HEARTBEAT_MS 60000

static void nanoleaf_monitor_task(void *arg)
{
    (void)arg;
    nanoleaf_network_t *network = &s_network;
    int      root_misses    = 0;
    uint32_t since_heartbeat = 0;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(MONITOR_INTERVAL_MS));

        if (xSemaphoreTake(s_tile_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ESP_LOGW(TAG, "Tile monitor could not acquire tile mutex");
            continue;
        }

        if (network->count == 0) {
            if (discover_and_position_locked(true) == ESP_OK && network->count > 0) {
                ESP_LOGI(TAG, "Tiles connected: %d tile(s)", network->count);
                root_misses     = 0;
                since_heartbeat = 0;
            }
        } else {
            bool present = false;
            nanoleaf_cmd_check_presence(network->tiles[0].short_id, &present);
            if (present) {
                root_misses = 0;
            } else if (++root_misses >= MONITOR_ROOT_MISSES) {
                ESP_LOGW(TAG, "Root tile not responding; tiles disconnected, searching");
                memset(network, 0, sizeof(*network));
                s_generation++;
                root_misses = 0;
            } else {
                ESP_LOGD(TAG, "Root tile missed a check (%d of %d)", root_misses, MONITOR_ROOT_MISSES);
            }

            since_heartbeat += MONITOR_INTERVAL_MS;
            if (network->count > 0 && since_heartbeat >= MONITOR_HEARTBEAT_MS) {
                since_heartbeat = 0;
                for (int i = 1; i < network->count; i++) {
                    uint8_t id = network->tiles[i].short_id;
                    bool ok = false;
                    esp_err_t err = nanoleaf_cmd_check_presence(id, &ok);
                    if (err != ESP_OK || !ok) {
                        ESP_LOGW(TAG, "Tile %d not present (err: %s)", id, esp_err_to_name(err));
                    }
                }
            }
        }

        xSemaphoreGive(s_tile_mutex);
    }
}

// --------------------------------------------------------------------------
// Init
// --------------------------------------------------------------------------

esp_err_t nanoleaf_init(void)
{
    s_tile_mutex = xSemaphoreCreateMutex();
    if (s_tile_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create tile mutex");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = nanoleaf_uart_init();
    if (err != ESP_OK) return err;

    err = nanoleaf_edge_pin_release();
    if (err != ESP_OK) return err;

    // No tiles yet isn't an error: the monitor finds them when plugged in.
    if (nanoleaf_discover_tiles() != ESP_OK)
        ESP_LOGW(TAG, "No tiles connected; will keep looking");

    // Discovery runs on this task's stack too.
    if (xTaskCreate(nanoleaf_monitor_task, "nl_monitor", 3072, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the tile monitor");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
