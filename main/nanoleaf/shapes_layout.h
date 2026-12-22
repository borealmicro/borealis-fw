#pragma once

// Reads the layout string Nanoleaf Shapes panels send, and works out where
// each panel is. No hardware access, so it also builds on a computer: see
// test_apps/shapes_layout.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SHAPES_UNKNOWN = 0,
    SHAPES_HEXAGON,
    SHAPES_TRIANGLE,
    SHAPES_MINI_TRIANGLE,
    SHAPES_ELEMENTS_HEXAGON,
    SHAPES_SQUARE,        // Blocks
    SHAPES_SMALL_SQUARE,  // Blocks
    SHAPES_KIND_COUNT,
} shapes_kind_t;

typedef struct {
    shapes_kind_t kind;
    uint8_t  connectors;   // 6 on a Triangle, 8 on a Square: two per side
    uint8_t  root_conn;    // the connector facing the controller
    int16_t  parent;       // index of the panel on that connector, -1 = controller
    uint8_t  parent_conn;  // the parent's connector this panel is on

    uint8_t  n_edges;      // sides, 0 if the kind is unknown
    bool     positioned;   // the fields below are valid
    float    side_m;
    float    x, y;         // centre in metres: x right, y up, seen from the front
    uint16_t rotation;     // degrees clockwise; at 0, side 0 is at the bottom

    uint8_t  step;         // parser state
} shapes_panel_t;

/**
 * @brief Parse a layout string, up to and including its final 0x40.
 *
 * Panels come out in the string's order, which is also the order of poll
 * replies; a parent always comes before its children. Any inconsistency
 * fails the whole string, since the bus can corrupt it: read it again.
 *
 * @param max       Size of `panels`; a string with more panels fails.
 * @param supplies  Number of power supplies. May be NULL.
 * @return Number of panels, or 0 if the string isn't valid.
 */
size_t shapes_layout_parse(const uint8_t *str, size_t len, shapes_panel_t *panels,
                           size_t max, size_t *supplies);

/**
 * @brief Place the panels. The first is at (0, 0) with the side that holds
 *        the controller at the bottom. Panels of an unknown kind, and those
 *        reached through one, stay unpositioned.
 */
void shapes_layout_place(shapes_panel_t *panels, size_t count);

#ifdef __cplusplus
}
#endif
