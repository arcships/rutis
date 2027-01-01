#ifdef _WIN32
#include <windows.h>
typedef unsigned long RutisThread;
#define RUTIS_CURRENT_THREAD() GetCurrentThreadId()
#define RUTIS_SAME_THREAD(a,b) ((a) == (b))
#else
#include <pthread.h>
typedef pthread_t RutisThread;
#define RUTIS_CURRENT_THREAD() pthread_self()
#define RUTIS_SAME_THREAD(a,b) pthread_equal((a),(b))
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct RutisBytes {
    uint8_t *ptr;
    size_t len;
    size_t cap;
} RutisBytes;

typedef void (*RutisBytesAllocIntoFn)(size_t len, RutisBytes *out);
typedef void (*RutisBytesFreePtrFn)(RutisBytes *buf);

typedef int32_t (*RutisSyncEventFn)(
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
);

typedef void (*RutisAsyncEventFn)(
    uint8_t *copied_payload,
    size_t payload_len,
    void *userdata
);

typedef int32_t (*RutisSyncServiceFn)(
    const char *method,
    size_t method_len,
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
);

static RutisThread g_js_thread;
static int g_initialized = 0;
static RutisSyncEventFn g_sync_event = NULL;
static RutisAsyncEventFn g_async_event = NULL;
static RutisSyncServiceFn g_sync_service = NULL;

void rutis_bun_shim_init(
    void *sync_event,
    void *async_event,
    void *sync_service
) {
    g_js_thread = RUTIS_CURRENT_THREAD();
    g_sync_event = (RutisSyncEventFn)sync_event;
    g_async_event = (RutisAsyncEventFn)async_event;
    g_sync_service = (RutisSyncServiceFn)sync_service;
    g_initialized = 1;
}

void rutis_bun_bytes_alloc_copy(
    void *alloc_into_fn,
    const uint8_t *src,
    size_t len,
    RutisBytes *out
) {
    out->ptr = NULL;
    out->len = 0;
    out->cap = 0;
    ((RutisBytesAllocIntoFn)alloc_into_fn)(len, out);
    if (len > 0 && out->ptr != NULL && src != NULL) {
        memcpy(out->ptr, src, len);
    }
}

void rutis_bun_bytes_free(void *free_ptr_fn, RutisBytes *buf) {
    if (buf != NULL && buf->ptr != NULL) {
        ((RutisBytesFreePtrFn)free_ptr_fn)(buf);
    }
}

void rutis_bun_free_mem(void *p) {
    free(p);
}

static int32_t rutis_bun_event_trampoline(
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
) {
    if (!g_initialized) return -1;
    if (RUTIS_SAME_THREAD(RUTIS_CURRENT_THREAD(), g_js_thread)) {
        return g_sync_event(payload, payload_len, userdata, out_result);
    }
    uint8_t *copy = NULL;
    if (payload_len > 0 && payload != NULL) {
        copy = (uint8_t *)malloc(payload_len);
        if (copy == NULL) return -1;
        memcpy(copy, payload, payload_len);
    }
    g_async_event(copy, payload_len, userdata);
    return 1;
}

static int32_t rutis_bun_service_trampoline(
    const char *method,
    size_t method_len,
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
) {
    if (!g_initialized) return -1;
    if (RUTIS_SAME_THREAD(RUTIS_CURRENT_THREAD(), g_js_thread)) {
        return g_sync_service(method, method_len, payload, payload_len, userdata, out_result);
    }
    return -1;
}

void *rutis_bun_event_trampoline_ptr(void) {
    return (void *)rutis_bun_event_trampoline;
}

void *rutis_bun_service_trampoline_ptr(void) {
    return (void *)rutis_bun_service_trampoline;
}
