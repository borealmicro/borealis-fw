#include "protocol.h"
#include <string.h>

// ---------------------------------------------------------------------------
// Request parsing
// ---------------------------------------------------------------------------

CborError borealis_cbor_parse_request(const uint8_t *buf, size_t len,
                                      CborParser *parser, borealis_request_t *req)
{
    CborValue root, map_it;
    CborError err;

    err = cbor_parser_init(buf, len, 0, parser, &root);
    if (err != CborNoError) return err;

    if (!cbor_value_is_map(&root)) return CborErrorIllegalType;

    err = cbor_value_enter_container(&root, &map_it);
    if (err != CborNoError) return err;

    bool got_id = false, got_method = false, got_params = false;

    while (!cbor_value_at_end(&map_it)) {
        if (!cbor_value_is_text_string(&map_it)) return CborErrorIllegalType;

        char key[16];
        size_t key_len = sizeof(key);
        err = cbor_value_copy_text_string(&map_it, key, &key_len, &map_it);
        if (err != CborNoError) return err;

        if (strcmp(key, "id") == 0) {
            if (!cbor_value_is_unsigned_integer(&map_it)) return CborErrorIllegalType;
            err = cbor_value_get_uint64(&map_it, &req->id);
            if (err != CborNoError) return err;
            err = cbor_value_advance(&map_it);
            if (err != CborNoError) return err;
            got_id = true;

        } else if (strcmp(key, "method") == 0) {
            if (!cbor_value_is_text_string(&map_it)) return CborErrorIllegalType;
            size_t method_len = sizeof(req->method);
            err = cbor_value_copy_text_string(&map_it, req->method, &method_len, &map_it);
            if (err != CborNoError) return err;
            got_method = true;

        } else if (strcmp(key, "params") == 0) {
            if (!cbor_value_is_map(&map_it)) return CborErrorIllegalType;
            req->params = map_it;  // save iterator position over params map
            err = cbor_value_advance(&map_it);
            if (err != CborNoError) return err;
            got_params = true;

        } else {
            // Unknown key — skip value
            err = cbor_value_advance(&map_it);
            if (err != CborNoError) return err;
        }
    }

    if (!got_id || !got_method || !got_params) return CborErrorUnknownLength;
    return CborNoError;
}

// ---------------------------------------------------------------------------
// Response encoding
// ---------------------------------------------------------------------------

CborError borealis_cbor_begin_success(uint8_t *tx_buf, size_t tx_len, uint64_t id,
                                      CborEncoder *root_enc, CborEncoder *result_enc)
{
    CborError err;
    cbor_encoder_init(root_enc, tx_buf, tx_len, 0);

    CborEncoder map;
    err = cbor_encoder_create_map(root_enc, &map, 4);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "id");
    if (err != CborNoError) return err;
    err = cbor_encode_uint(&map, id);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "success");
    if (err != CborNoError) return err;
    err = cbor_encode_boolean(&map, true);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "result");
    if (err != CborNoError) return err;

    // Pass the map encoder back — caller writes the result value into it,
    // then calls borealis_cbor_end_response to close and add "error":null.
    *result_enc = map;
    return CborNoError;
}

CborError borealis_cbor_end_response(CborEncoder *root_enc, const CborEncoder *result_enc,
                                     const uint8_t *tx_buf, size_t *out_len)
{
    // result_enc is a copy of the map encoder; we need to re-enter from root_enc.
    // tinycbor tracks state in root_enc already — we just write "error":null and close.
    CborEncoder map = *result_enc;
    CborError err;

    err = cbor_encode_text_stringz(&map, "error");
    if (err != CborNoError) return err;
    err = cbor_encode_null(&map);
    if (err != CborNoError) return err;

    err = cbor_encoder_close_container(root_enc, &map);
    if (err != CborNoError) return err;

    *out_len = cbor_encoder_get_buffer_size(root_enc, tx_buf);
    return CborNoError;
}

CborError borealis_cbor_error_response(uint8_t *tx_buf, size_t tx_len, uint64_t id,
                                       const char *msg, size_t *out_len)
{
    CborEncoder root, map;
    CborError err;

    cbor_encoder_init(&root, tx_buf, tx_len, 0);

    err = cbor_encoder_create_map(&root, &map, 4);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "id");
    if (err != CborNoError) return err;
    err = cbor_encode_uint(&map, id);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "success");
    if (err != CborNoError) return err;
    err = cbor_encode_boolean(&map, false);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "result");
    if (err != CborNoError) return err;
    err = cbor_encode_null(&map);
    if (err != CborNoError) return err;

    err = cbor_encode_text_stringz(&map, "error");
    if (err != CborNoError) return err;
    err = cbor_encode_text_stringz(&map, msg);
    if (err != CborNoError) return err;

    err = cbor_encoder_close_container(&root, &map);
    if (err != CborNoError) return err;

    *out_len = cbor_encoder_get_buffer_size(&root, tx_buf);
    return CborNoError;
}
