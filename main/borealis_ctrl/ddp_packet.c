#include "ddp_packet.h"
#include <string.h>

// Data type (byte 2): C R TTT SSS — custom flag, reserved, type, bits per
// element. Senders vary: xLights sends 0x00 (and 0x80 on its sync packet),
// others 0x01 or 0x0B for RGB, 0x1B for RGBW.
#define DDP_TYPE_CUSTOM   0x80
#define DDP_TYPE_T(x)     (((x) >> 3) & 0x07)
#define DDP_TYPE_S(x)     ((x) & 0x07)
#define DDP_T_UNDEFINED   0
#define DDP_T_RGB         1
#define DDP_T_RGBW        3
#define DDP_S_UNDEFINED   0
#define DDP_S_8BIT        3

ddp_packet_kind_t ddp_parse(const uint8_t *buf, size_t n, ddp_packet_t *out)
{
    memset(out, 0, sizeof(*out));
    out->kind = DDP_PACKET_IGNORE;
    if (buf == NULL || n < DDP_HEADER_LEN) return out->kind;

    uint8_t flags = buf[0];
    if ((flags & DDP_FLAG_VER_MASK) != DDP_FLAG_VER1) return out->kind;
    // Replies are other displays answering someone's query; storage
    // packets read or write a display's saved data, which we don't have.
    if (flags & (DDP_FLAG_REPLY | DDP_FLAG_STORAGE)) return out->kind;

    size_t hdr = DDP_HEADER_LEN + ((flags & DDP_FLAG_TIMECODE) ? DDP_TIMECODE_LEN : 0);
    if (n < hdr) return out->kind;

    uint8_t  type   = buf[2];
    uint8_t  id     = buf[3];
    uint32_t offset = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                      ((uint32_t)buf[6] << 8)  |  (uint32_t)buf[7];
    uint16_t len    = (uint16_t)(((uint16_t)buf[8] << 8) | buf[9]);

    out->id = id;

    if (flags & DDP_FLAG_QUERY) {
        if (id == DDP_ID_STATUS || id == DDP_ID_CONFIG) out->kind = DDP_PACKET_QUERY;
        return out->kind;
    }

    if (id != DDP_ID_DISPLAY && id != DDP_ID_ALL) return out->kind;
    if (len > n - hdr || len > DDP_MAX_DATA_LEN) return out->kind; // truncated

    // A custom type is only accepted without data (xLights' sync packet).
    bool rgbw = false;
    if (type & DDP_TYPE_CUSTOM) {
        if (len != 0) return out->kind;
    } else if (type != 0x01) { // legacy value for RGB 8-bit (its S field reads as 1-bit)
        uint8_t t = DDP_TYPE_T(type), s = DDP_TYPE_S(type);
        if (s != DDP_S_UNDEFINED && s != DDP_S_8BIT) return out->kind;
        if (t == DDP_T_RGBW) {
            rgbw = true;
        } else if (t != DDP_T_UNDEFINED && t != DDP_T_RGB) {
            return out->kind; // HSL, greyscale and the like
        }
    }

    out->kind   = DDP_PACKET_DATA;
    out->push   = (flags & DDP_FLAG_PUSH) != 0;
    out->rgbw   = rgbw;
    out->offset = offset;
    out->data   = buf + hdr;
    out->len    = len;
    return out->kind;
}

static uint8_t add_sat(uint8_t a, uint8_t b)
{
    unsigned s = (unsigned)a + b;
    return s > 255 ? 255 : (uint8_t)s;
}

void ddp_apply(const ddp_packet_t *p, uint8_t *frame, size_t pixels)
{
    if (p->kind != DDP_PACKET_DATA || p->len == 0) return;

    if (!p->rgbw) {
        size_t frame_len = pixels * 3;
        if (p->offset >= frame_len) return;
        size_t n = p->len;
        if (n > frame_len - p->offset) n = frame_len - p->offset;
        memcpy(frame + p->offset, p->data, n);
        return;
    }

    for (size_t i = 0; i < p->len; i++) {
        uint32_t k     = p->offset + (uint32_t)i;
        uint32_t pixel = k / 4;
        uint32_t ch    = k % 4;
        if (pixel >= pixels) break;
        uint8_t *px = frame + pixel * 3;
        if (ch < 3) {
            px[ch] = p->data[i];
        } else {
            px[0] = add_sat(px[0], p->data[i]);
            px[1] = add_sat(px[1], p->data[i]);
            px[2] = add_sat(px[2], p->data[i]);
        }
    }
}

size_t ddp_build_reply(uint8_t id, const char *json, uint8_t *out, size_t cap)
{
    size_t len = strlen(json);
    if (len > DDP_MAX_DATA_LEN || DDP_HEADER_LEN + len > cap) return 0;
    memset(out, 0, DDP_HEADER_LEN);
    out[0] = DDP_FLAG_VER1 | DDP_FLAG_REPLY;
    out[3] = id;
    out[8] = (uint8_t)(len >> 8);
    out[9] = (uint8_t)len;
    memcpy(out + DDP_HEADER_LEN, json, len);
    return DDP_HEADER_LEN + len;
}
