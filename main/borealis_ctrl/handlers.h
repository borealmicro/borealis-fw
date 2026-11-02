#pragma once

#include "protocol.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef CborError (*borealis_handler_fn)(const CborValue *params, CborEncoder *result_enc);

typedef struct {
    const char         *method;
    borealis_handler_fn handler;
} borealis_method_t;

/**
 * @brief Dispatch a parsed request to the appropriate handler.
 *
 * Writes the result value (only) into result_enc. Returns CborErrorUnknownType
 * if no matching method is found.
 */
CborError borealis_handlers_dispatch(const borealis_request_t *req, CborEncoder *result_enc);

#ifdef __cplusplus
}
#endif
