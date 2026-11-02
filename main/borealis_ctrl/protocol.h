#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <cbor.h>  // tinycbor

#ifdef __cplusplus
extern "C" {
#endif

#define BOREALIS_METHOD_MAX_LEN 32

typedef struct {
    uint64_t    id;
    char        method[BOREALIS_METHOD_MAX_LEN];
    CborValue   params;  // points into the parser's buffer — valid for packet lifetime
} borealis_request_t;

/**
 * @brief Parse a raw CBOR packet into a borealis_request_t.
 *
 * @param buf     Raw bytes received over UDP.
 * @param len     Number of bytes.
 * @param parser  Caller-allocated CborParser (must outlive the request).
 * @param req     Output request struct.
 * @return CborNoError on success, any other CborError on malformed input.
 */
CborError borealis_cbor_parse_request(const uint8_t *buf, size_t len,
                                      CborParser *parser, borealis_request_t *req);

/**
 * @brief Write a success response into tx_buf.
 *
 * Opens the outer map and writes "id" and "success":true. The caller must then
 * encode the "result" value via result_enc, then call borealis_cbor_end_response.
 *
 * @param tx_buf      Output buffer.
 * @param tx_len      Buffer capacity.
 * @param id          Request ID to echo back.
 * @param root_enc    Populated root encoder.
 * @param result_enc  Populated encoder for the result value — caller writes into this.
 * @return CborNoError on success.
 */
CborError borealis_cbor_begin_success(uint8_t *tx_buf, size_t tx_len, uint64_t id,
                                      CborEncoder *root_enc, CborEncoder *result_enc);

/**
 * @brief Close the outer map and return the encoded byte count.
 *
 * Must be called after the caller has finished writing the result value.
 */
CborError borealis_cbor_end_response(CborEncoder *root_enc, const CborEncoder *result_enc,
                                     const uint8_t *tx_buf, size_t *out_len);

/**
 * @brief Write a complete error response into tx_buf.
 *
 * @param tx_buf   Output buffer.
 * @param tx_len   Buffer capacity.
 * @param id       Request ID to echo back.
 * @param msg      Null-terminated error message.
 * @param out_len  Populated with the number of bytes written.
 * @return CborNoError on success.
 */
CborError borealis_cbor_error_response(uint8_t *tx_buf, size_t tx_len, uint64_t id,
                                       const char *msg, size_t *out_len);

#ifdef __cplusplus
}
#endif
