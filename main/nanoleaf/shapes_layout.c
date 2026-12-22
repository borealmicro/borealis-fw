// The layout string's grammar and the panels' dimensions come from LeafBus
// (https://github.com/MyrikLD/LeafBus, PROTOCOL.md section 7; MIT, copyright
// 2026 Siarhei) and Christian Panton's Nanoleaf Shapes posts
// (https://christian.panton.org/posts/nanoleaf-ctrl-pt1-5/). LeafBus's
// lengths are the units of Nanoleaf's own API, not millimetres; the real
// sizes are from Nanoleaf's spec sheets.

#include "shapes_layout.h"
#include <math.h>

#define END_OF_LAYOUT  0x40
#define NODE_FLAG      0x80

// --------------------------------------------------------------------------
// Parsing
//
// The string walks the tree of panels depth first. A byte with the top bit
// set is a device on the current panel's current connector. Any other byte
// steps the current panel to its next connector, clockwise, starting after
// the one facing the controller. A panel with N connectors has N - 2 steps;
// a step past those belongs to its parent, where the walk resumes.
// --------------------------------------------------------------------------

static uint8_t connector_count(uint8_t node)
{
    uint8_t code = (node >> 4) & 7;
    return code == 0 ? 8 : code == 7 ? 9 : code;
}

static bool is_supply(uint8_t node)
{
    return ((node >> 4) & 7) == 1;
}

// Two of a panel's step bytes say what kind it is. Not read from real panels
// yet: Elements (their code is from LeafBus) and the Blocks squares, which
// are told by their number of connectors, one or two per side.
static void note_kind(shapes_panel_t *p, uint8_t step_byte)
{
    if (p->connectors == 3 && p->step == 0) {
        if (((step_byte >> 2) & 7) < 2) p->kind = SHAPES_MINI_TRIANGLE;
    } else if (p->connectors == 6 && p->step == 1) {
        if ((step_byte & 7) == 1) p->kind = SHAPES_HEXAGON;
        if ((step_byte & 7) == 2) p->kind = SHAPES_TRIANGLE;
        if ((step_byte & 7) == 3) p->kind = SHAPES_ELEMENTS_HEXAGON;
    }
}

static bool walk_done(const shapes_panel_t *p)
{
    return p->step == p->connectors - 2;
}

size_t shapes_layout_parse(const uint8_t *str, size_t len, shapes_panel_t *panels,
                           size_t max, size_t *supplies)
{
    size_t count = 0, psus = 0;
    int    cur   = -1;

    for (size_t i = 0; i < len; i++) {
        uint8_t b = str[i];

        if (b == END_OF_LAYOUT) {
            for (int p = cur; p >= 0; p = panels[p].parent) {
                if (!walk_done(&panels[p])) return 0;
            }
            if (supplies) *supplies = psus;
            return count;
        }

        if (b & NODE_FLAG) {
            if (cur < 0 && count > 0) return 0;
            if (is_supply(b)) {
                if (cur < 0) return 0;
                psus++;
                continue;
            }
            uint8_t conns = connector_count(b), root = b & 7;
            if (root >= conns || count >= max) return 0;

            shapes_panel_t *p = &panels[count];
            *p = (shapes_panel_t){
                .kind       = conns == 4 ? SHAPES_SMALL_SQUARE : conns == 8 ? SHAPES_SQUARE : SHAPES_UNKNOWN,
                .connectors = conns,
                .root_conn  = root,
                .parent     = (int16_t)cur,
            };
            if (cur >= 0) {
                const shapes_panel_t *on = &panels[cur];
                p->parent_conn = (on->root_conn + 1 + on->step) % on->connectors;
            }
            cur = (int)count++;
            continue;
        }

        while (cur >= 0 && walk_done(&panels[cur])) cur = panels[cur].parent;
        if (cur < 0) return 0;
        note_kind(&panels[cur], b);
        panels[cur].step++;
    }
    return 0; // cut short
}

// --------------------------------------------------------------------------
// Placing
//
// Connectors count clockwise seen from the front. Angles in here are
// counter-clockwise.
// --------------------------------------------------------------------------

// The side of a Mini Triangle, a Hexagon and a Small Square. Triangles and
// Squares have sides twice as long.
#define SIDE_M       0.115f
#define DEG          (3.14159265f / 180.0f)

static void rotate(float *x, float *y, int deg)
{
    float c = cosf(deg * DEG), s = sinf(deg * DEG);
    float rx = *x * c - *y * s;
    *y = *x * s + *y * c;
    *x = rx;
}

static bool two_per_side(const shapes_panel_t *p)
{
    return p->connectors == 2 * p->n_edges;
}

// How far clockwise the side with connector `conn` is from side 0.
static int side_angle(const shapes_panel_t *p, int conn)
{
    int side = two_per_side(p) ? ((conn + 1) / 2) % p->n_edges : conn;
    return side * (360 / p->n_edges);
}

// From the panel's centre to connector `conn`, with the panel unrotated.
static void connector_offset(const shapes_panel_t *p, int conn, float *x, float *y)
{
    *x = 0.0f;
    if (two_per_side(p)) // a quarter side either way from the middle
        *x = (conn % 2 ? 0.25f : -0.25f) * p->side_m;
    *y = -0.5f * p->side_m / tanf(180.0f / p->n_edges * DEG);
    rotate(x, y, -side_angle(p, conn));
}

void shapes_layout_place(shapes_panel_t *panels, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        shapes_panel_t *p = &panels[i];
        switch (p->kind) {
            case SHAPES_HEXAGON:
            case SHAPES_ELEMENTS_HEXAGON: p->n_edges = 6; p->side_m = SIDE_M;     break;
            case SHAPES_TRIANGLE:         p->n_edges = 3; p->side_m = SIDE_M * 2; break;
            case SHAPES_MINI_TRIANGLE:    p->n_edges = 3; p->side_m = SIDE_M;     break;
            case SHAPES_SQUARE:           p->n_edges = 4; p->side_m = SIDE_M * 2; break;
            case SHAPES_SMALL_SQUARE:     p->n_edges = 4; p->side_m = SIDE_M;     break;
            default:                      p->n_edges = 0; p->positioned = false;  continue;
        }

        int facing = side_angle(p, p->root_conn);
        int turn; // counter-clockwise
        if (p->parent < 0) {
            turn = facing; // brings that side to the bottom
            p->x = p->y = 0.0f;
        } else {
            const shapes_panel_t *on = &panels[p->parent];
            p->positioned = on->positioned;
            if (!on->positioned) continue;

            // Face the parent's side, with the two connectors touching.
            int on_turn = 360 - on->rotation;
            turn = (on_turn + 180 + facing - side_angle(on, p->parent_conn) + 360) % 360;
            float ax, ay, bx, by;
            connector_offset(on, p->parent_conn, &ax, &ay);
            rotate(&ax, &ay, on_turn);
            connector_offset(p, p->root_conn, &bx, &by);
            rotate(&bx, &by, turn);
            p->x = on->x + ax - bx;
            p->y = on->y + ay - by;
        }
        p->rotation   = (uint16_t)((360 - turn) % 360);
        p->positioned = true;
    }
}
