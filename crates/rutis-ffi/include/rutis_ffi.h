#ifndef RUTIS_FFI_H
#define RUTIS_FFI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RUTIS_OK 0
#define RUTIS_NO_RESULT 1
#define RUTIS_ERR_NULL -1
#define RUTIS_ERR_UTF8 -2
#define RUTIS_ERR_RUNTIME -3
#define RUTIS_ERR_CLOSED -4
#define RUTIS_ERR_INVALID -5
#define RUTIS_ERR_BUFFER_TOO_SMALL -6
#define RUTIS_ERR_REENTRANT -7

typedef struct RutisRuntime RutisRuntime;
typedef struct RutisShmChannel RutisShmChannel;

typedef struct RutisBuf {
    uint8_t *ptr;
    size_t len;
    size_t cap;
} RutisBuf;

/* Callback invoked on synchronous event dispatch.
 * Return RUTIS_OK with *out_result populated for a result,
 * RUTIS_NO_RESULT when returning no result, or a negative status on error.
 * Buffer written to *out_result must be allocated via rutis_buf_alloc. */
typedef int32_t (*RutisEventCb)(
    const uint8_t *payload,
    size_t payload_len,
    void *user_data,
    RutisBuf *out_result
);

/* Callback invoked on direct in-process binary service calls. */
typedef int32_t (*RutisServiceCb)(
    const uint8_t *method,
    size_t method_len,
    const uint8_t *args,
    size_t args_len,
    void *user_data,
    RutisBuf *out_result
);

/* Allocates a Rust-owned RutisBuf of `len` bytes for callback return values. */
RutisBuf rutis_buf_alloc(size_t len);
void rutis_buf_free(RutisBuf buf);
const char *rutis_last_error(void);

/* Lifecycle */
RutisRuntime *rutis_runtime_new(void);
void rutis_runtime_free(RutisRuntime *rt);

/* In-process EventBus (routed directly through rutis::EventBus) */
uint64_t rutis_on_sync(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len,
    RutisEventCb cb,
    void *user_data
);
int32_t rutis_off(RutisRuntime *rt, uint64_t listener_id);

int32_t rutis_emit_raw(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *payload,
    size_t payload_len
);
int32_t rutis_bail_raw(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *payload,
    size_t payload_len,
    RutisBuf *out_result
);
int32_t rutis_bail_raw_into(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *payload,
    size_t payload_len,
    uint8_t *out_ptr,
    size_t out_cap,
    size_t *out_len
);
int32_t rutis_serial_raw(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *payload,
    size_t payload_len,
    RutisBuf *out_result
);
int32_t rutis_parallel_raw(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *payload,
    size_t payload_len
);

/* Direct in-process binary services */
int32_t rutis_service_register_raw(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len,
    RutisServiceCb cb,
    void *user_data
);
int32_t rutis_service_unregister(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len
);
int32_t rutis_service_call_raw(
    RutisRuntime *rt,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *method,
    size_t method_len,
    const uint8_t *args,
    size_t args_len,
    RutisBuf *out_result
);

/* Cross-process shared-memory ring channel bindings (Unix) */
int32_t rutis_shm_pair(RutisShmChannel **out_a, RutisShmChannel **out_b);
/* Create host endpoint + peer fds (pass ring_cap == 0 for default 8 MiB).
 * On RUTIS_OK: caller owns *out_host (free via rutis_shm_free) and the three
 * peer fds. Pass peer_send_wake_fd and peer_recv_wake_fd to rutis_shm_attach
 * (which takes ownership); peer_shm_fd is borrowed during mmap and should be
 * closed by the caller after rutis_shm_attach returns. */
int32_t rutis_shm_create(
    size_t ring_cap,
    RutisShmChannel **out_host,
    int32_t *out_peer_shm_fd,
    int32_t *out_peer_send_wake_fd,
    int32_t *out_peer_recv_wake_fd
);
RutisShmChannel *rutis_shm_attach(int32_t shm_fd, int32_t send_wake_fd, int32_t recv_wake_fd);
int32_t rutis_shm_send(RutisShmChannel *ch, const uint8_t *data, size_t len);
int32_t rutis_shm_recv(RutisShmChannel *ch, RutisBuf *out_msg);
void rutis_shm_close(RutisShmChannel *ch);
void rutis_shm_free(RutisShmChannel *ch);

#ifdef __cplusplus
}
#endif

#endif /* RUTIS_FFI_H */
