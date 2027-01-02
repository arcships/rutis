//go:build cgo && (darwin || linux || (windows && rutis_cpp))

#include <stddef.h>
#include <stdint.h>
#include "rutis_ffi.h"
#include "_cgo_export.h"

static int32_t rutis_cgo_event_trampoline(
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
) {
    return rutisGoEventCallback((uint8_t *)payload, payload_len, (uintptr_t)userdata, out_result);
}

static int32_t rutis_cgo_service_trampoline(
    const char *method,
    size_t method_len,
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
) {
    return rutisGoServiceCallback(
        (char *)method,
        method_len,
        (uint8_t *)payload,
        payload_len,
        (uintptr_t)userdata,
        out_result
    );
}

uint64_t rutis_cgo_fast_on_sync(
    uint64_t host,
    const char *event,
    uintptr_t handle,
    RutisError **out_err
) {
    return rutis_fast_on_sync(host, event, rutis_cgo_event_trampoline, (void *)handle, out_err);
}

int32_t rutis_cgo_fast_service_register(
    uint64_t host,
    const char *service,
    uintptr_t handle,
    RutisError **out_err
) {
    return rutis_fast_service_register(host, service, rutis_cgo_service_trampoline, (void *)handle, out_err);
}

int32_t rutis_cgo_fast_service_register_methods(
    uint64_t host,
    const char *service,
    const char *methods_json,
    uintptr_t handle,
    RutisError **out_err
) {
    return rutis_fast_service_register_methods(
        host,
        service,
        methods_json,
        rutis_cgo_service_trampoline,
        (void *)handle,
        out_err
    );
}
