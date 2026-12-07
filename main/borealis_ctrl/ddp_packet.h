#pragma once

// DDP (Distributed Display Protocol) packet parsing and building. See
// docs/ddp.md.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DDP_PORT              4048
#define DDP_HEADER_LEN        10
#define DDP_TIMECODE_LEN      4
#define DDP_MAX_DATA_LEN      1440

// Flags (byte 0)
#define DDP_FLAG_VER_MASK     0xC0
#define DDP_FLAG_VER1         0x40
#define DDP_FLAG_TIMECODE     0x10
#define DDP_FLAG_STORAGE      0x08
#define DDP_FLAG_REPLY        0x04
#define DDP_FLAG_QUERY        0x02
#define DDP_FLAG_PUSH         0x01

// IDs (byte 3)
#define DDP_ID_DISPLAY        1
#define DDP_ID_CONFIG         250
#define DDP_ID_STATUS         251
#define DDP_ID_ALL            255

typedef enum {
    DDP_PACKET_IGNORE = 0,  // not for us, malformed, or unsupported
    DDP_PACKET_DATA,        // pixel data (possibly empty, e.g. a push-only sync)
    DDP_PACKET_QUERY,       // a request for status or config
} ddp_packet_kind_t;

typedef struct {
    ddp_packet_kind_t kind;
    bool              push;
    bool              rgbw;    // 4 bytes per pixel, else 3
    uint8_t           id;
    uint32_t          offset;  // byte offset into the frame, in the sender's format
    const uint8_t    *data;    // points into the received buffer
    uint16_t          len;
} ddp_packet_t;

/**
 * @brief Parse a received datagram. Returns the packet's kind (also in
 * out->kind).
 */
ddp_packet_kind_t ddp_parse(const uint8_t *buf, size_t n, ddp_packet_t *out);

/**
 * @brief Copy a data packet's pixels into an RGB frame of `pixels` pixels
 * (3 bytes each). Data beyond the frame is ignored. RGBW data has its white
 * channel added to red, green and blue.
 */
void ddp_apply(const ddp_packet_t *p, uint8_t *frame, size_t pixels);

/**
 * @brief Build a reply to a query: header plus `json`. Returns its length,
 * or 0 if it doesn't fit in `cap`.
 */
size_t ddp_build_reply(uint8_t id, const char *json, uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif
