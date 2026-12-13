#ifndef CRUTIS_FFI_TYPES_H
#define CRUTIS_FFI_TYPES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RutisError RutisError;
typedef struct RutisStream RutisStream;

typedef struct RutisBytes {
    uint8_t *ptr;
    size_t len;
    size_t cap;
} RutisBytes;

typedef void (*RutisStreamCallback)(const char *frame_json, void *userdata);

typedef int32_t (*RutisFastEventCb)(
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
);

typedef int32_t (*RutisFastServiceCb)(
    const char *method,
    size_t method_len,
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
);

#ifdef __cplusplus
}
#endif

#endif /* CRUTIS_FFI_TYPES_H */
