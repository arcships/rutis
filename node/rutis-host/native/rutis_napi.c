#include "rutis_napi_internal.h"
#include <stdlib.h>
#include <string.h>

pthread_t g_js_thread;

typedef struct StreamBox {
    RutisStream *ptr;
} StreamBox;

napi_value rutis_napi_null(napi_env env) {
    napi_value out;
    napi_get_null(env, &out);
    return out;
}

napi_value rutis_napi_throw_error(napi_env env, RutisError *err, int has_needed, size_t needed) {
    uint32_t code = err ? rutis_error_code(err) : RUTIS_ERR_INTERNAL_ERROR;
    const char *msg = err ? rutis_error_message(err) : "rutis FFI error";
    const char *json = err ? rutis_error_json(err) : NULL;

    napi_value js_msg, js_err, js_code;
    napi_create_string_utf8(env, msg, NAPI_AUTO_LENGTH, &js_msg);
    napi_create_error(env, NULL, js_msg, &js_err);
    napi_create_uint32(env, code, &js_code);
    napi_set_named_property(env, js_err, "code", js_code);
    if (json && json[0] != '\0') {
        napi_value js_json;
        napi_create_string_utf8(env, json, NAPI_AUTO_LENGTH, &js_json);
        napi_set_named_property(env, js_err, "rutisErrorJson", js_json);
    }
    if (has_needed) {
        napi_value js_needed;
        napi_create_double(env, (double)needed, &js_needed);
        napi_set_named_property(env, js_err, "needed", js_needed);
    }
    if (err) rutis_error_free(err);
    napi_throw(env, js_err);
    return NULL;
}

int rutis_napi_get_u64(napi_env env, napi_value val, uint64_t *out) {
    napi_valuetype t;
    if (napi_typeof(env, val, &t) != napi_ok) return 0;
    if (t == napi_bigint) {
        bool lossless = false;
        return napi_get_value_bigint_uint64(env, val, out, &lossless) == napi_ok;
    }
    if (t == napi_number) {
        double d = 0;
        if (napi_get_value_double(env, val, &d) != napi_ok || d < 0) return 0;
        *out = (uint64_t)d;
        return 1;
    }
    return 0;
}

char *rutis_napi_get_utf8(napi_env env, napi_value val) {
    size_t len = 0;
    if (napi_get_value_string_utf8(env, val, NULL, 0, &len) != napi_ok) return NULL;
    char *buf = (char *)malloc(len + 1);
    if (!buf) return NULL;
    size_t copied = 0;
    if (napi_get_value_string_utf8(env, val, buf, len + 1, &copied) != napi_ok) {
        free(buf);
        return NULL;
    }
    buf[copied] = '\0';
    return buf;
}

int rutis_napi_get_bytes(napi_env env, napi_value val, uint8_t **ptr, size_t *len) {
    bool is_ta = false;
    if (napi_is_typedarray(env, val, &is_ta) != napi_ok || !is_ta) return 0;
    napi_typedarray_type type;
    void *data = NULL;
    napi_value ab;
    size_t offset = 0;
    if (napi_get_typedarray_info(env, val, &type, len, &data, &ab, &offset) != napi_ok) return 0;
    if (type != napi_uint8_array && type != napi_uint8_clamped_array) return 0;
    *ptr = (uint8_t *)data;
    return 1;
}

napi_value rutis_napi_make_u8_copy(napi_env env, const uint8_t *src, size_t len) {
    void *dst = NULL;
    napi_value ab, ta;
    if (napi_create_arraybuffer(env, len, &dst, &ab) != napi_ok) return NULL;
    if (len > 0 && src != NULL && dst != NULL) memcpy(dst, src, len);
    if (napi_create_typedarray(env, napi_uint8_array, len, ab, 0, &ta) != napi_ok) return NULL;
    return ta;
}

static napi_value take_cstring(napi_env env, char *raw) {
    napi_value out;
    napi_create_string_utf8(env, raw, NAPI_AUTO_LENGTH, &out);
    rutis_free_string(raw);
    return out;
}

static void stream_box_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    StreamBox *box = (StreamBox *)data;
    if (!box) return;
    if (box->ptr) rutis_stream_free(box->ptr);
    free(box);
}

static napi_value fn_abi_version(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    napi_create_uint32(env, rutis_abi_version(), &out);
    return out;
}

static napi_value fn_manifest_json(napi_env env, napi_callback_info info) {
    (void)info;
    return take_cstring(env, rutis_manifest_json());
}

static napi_value fn_call_json(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t handle = 0;
    char *op = NULL, *params = NULL;
    if (argc < 3 || !rutis_napi_get_u64(env, argv[0], &handle) ||
        !(op = rutis_napi_get_utf8(env, argv[1])) ||
        !(params = rutis_napi_get_utf8(env, argv[2]))) {
        free(op);
        free(params);
        napi_throw_type_error(env, NULL, "callJson(handle, op, paramsJson) invalid args");
        return NULL;
    }
    RutisError *err = NULL;
    char *raw = rutis_call(handle, op, params, &err);
    free(op);
    free(params);
    if (!raw || err) {
        if (raw) rutis_free_string(raw);
        return rutis_napi_throw_error(env, err, 0, 0);
    }
    return take_cstring(env, raw);
}

static napi_value fn_stream_open(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t handle = 0;
    char *op = NULL, *params = NULL;
    if (argc < 3 || !rutis_napi_get_u64(env, argv[0], &handle) ||
        !(op = rutis_napi_get_utf8(env, argv[1])) ||
        !(params = rutis_napi_get_utf8(env, argv[2]))) {
        free(op);
        free(params);
        napi_throw_type_error(env, NULL, "streamOpen(handle, op, paramsJson) invalid args");
        return NULL;
    }
    RutisError *err = NULL;
    RutisStream *st = rutis_stream_open(handle, op, params, &err);
    free(op);
    free(params);
    if (!st || err) {
        if (st) rutis_stream_free(st);
        return rutis_napi_throw_error(env, err, 0, 0);
    }
    StreamBox *box = (StreamBox *)malloc(sizeof(StreamBox));
    box->ptr = st;
    napi_value ext;
    napi_create_external(env, box, stream_box_finalize, NULL, &ext);
    return ext;
}

static napi_value fn_stream_next(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    StreamBox *box = NULL;
    uint64_t timeout_ms = UINT64_MAX;
    if (argc < 2 || napi_get_value_external(env, argv[0], (void **)&box) != napi_ok ||
        !rutis_napi_get_u64(env, argv[1], &timeout_ms)) {
        napi_throw_type_error(env, NULL, "streamNext(stream, timeoutMs) invalid args");
        return NULL;
    }
    if (!box || !box->ptr) return rutis_napi_null(env);
    RutisError *err = NULL;
    char *raw = rutis_stream_next(box->ptr, timeout_ms, &err);
    if (err) {
        if (raw) rutis_free_string(raw);
        return rutis_napi_throw_error(env, err, 0, 0);
    }
    return raw ? take_cstring(env, raw) : rutis_napi_null(env);
}

static napi_value fn_stream_free(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    StreamBox *box = NULL;
    if (argc >= 1 && napi_get_value_external(env, argv[0], (void **)&box) == napi_ok && box && box->ptr) {
        rutis_stream_free(box->ptr);
        box->ptr = NULL;
    }
    return NULL;
}

static napi_value fn_channel_send(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t ch = 0;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (argc < 2 || !rutis_napi_get_u64(env, argv[0], &ch) || !rutis_napi_get_bytes(env, argv[1], &buf, &len)) {
        napi_throw_type_error(env, NULL, "channelSend(channel, uint8Array) invalid args");
        return NULL;
    }
    RutisError *err = NULL;
    if (rutis_channel_send(ch, buf, len, &err) != 0) return rutis_napi_throw_error(env, err, 0, 0);
    return NULL;
}

static napi_value fn_channel_send_batch(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t ch = 0;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (argc < 2 || !rutis_napi_get_u64(env, argv[0], &ch) || !rutis_napi_get_bytes(env, argv[1], &buf, &len)) {
        napi_throw_type_error(env, NULL, "channelSendBatch(channel, packed) invalid args");
        return NULL;
    }
    size_t count = 0;
    RutisError *err = NULL;
    if (rutis_channel_send_batch(ch, buf, len, &count, &err) != 0) return rutis_napi_throw_error(env, err, 0, 0);
    napi_value out;
    napi_create_double(env, (double)count, &out);
    return out;
}

static napi_value fn_channel_recv(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t ch = 0, timeout_ms = UINT64_MAX;
    if (argc < 2 || !rutis_napi_get_u64(env, argv[0], &ch) || !rutis_napi_get_u64(env, argv[1], &timeout_ms)) {
        napi_throw_type_error(env, NULL, "channelRecv(channel, timeoutMs) invalid args");
        return NULL;
    }
    RutisBytes frame = {NULL, 0, 0};
    RutisError *err = NULL;
    int32_t rc = rutis_channel_recv(ch, timeout_ms, &frame, &err);
    if (rc == 1) return rutis_napi_null(env);
    if (rc != 0) return rutis_napi_throw_error(env, err, 0, 0);
    napi_value out = rutis_napi_make_u8_copy(env, frame.ptr, frame.len);
    rutis_bytes_free(frame);
    return out;
}

static napi_value fn_channel_recv_into(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t ch = 0, timeout_ms = UINT64_MAX;
    uint8_t *buf = NULL;
    size_t cap = 0;
    if (argc < 3 || !rutis_napi_get_u64(env, argv[0], &ch) ||
        !rutis_napi_get_bytes(env, argv[1], &buf, &cap) ||
        !rutis_napi_get_u64(env, argv[2], &timeout_ms)) {
        napi_throw_type_error(env, NULL, "channelRecvInto(channel, buf, timeoutMs) invalid args");
        return NULL;
    }
    size_t out_len = 0;
    RutisError *err = NULL;
    int32_t rc = rutis_channel_recv_into(ch, timeout_ms, buf, cap, &out_len, &err);
    if (rc == 1) return rutis_napi_null(env);
    if (rc != 0) return rutis_napi_throw_error(env, err, 1, out_len);
    napi_value out;
    napi_create_double(env, (double)out_len, &out);
    return out;
}

static napi_value fn_channel_recv_batch(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value argv[4];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t ch = 0, timeout_ms = UINT64_MAX, max_frames = 64, max_bytes = 8 << 20;
    if (argc < 4 || !rutis_napi_get_u64(env, argv[0], &ch) || !rutis_napi_get_u64(env, argv[1], &timeout_ms) ||
        !rutis_napi_get_u64(env, argv[2], &max_frames) || !rutis_napi_get_u64(env, argv[3], &max_bytes)) {
        napi_throw_type_error(env, NULL, "channelRecvBatch invalid args");
        return NULL;
    }
    RutisBytes packed = {NULL, 0, 0};
    RutisError *err = NULL;
    int32_t rc = rutis_channel_recv_batch(ch, timeout_ms, (size_t)max_frames, (size_t)max_bytes, &packed, &err);
    if (rc == 1) return rutis_napi_null(env);
    if (rc != 0) return rutis_napi_throw_error(env, err, 0, 0);
    napi_value out = rutis_napi_make_u8_copy(env, packed.ptr, packed.len);
    rutis_bytes_free(packed);
    return out;
}

static napi_value fn_channel_try_recv_batch(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t ch = 0, max_frames = 64, max_bytes = 8 << 20;
    if (argc < 3 || !rutis_napi_get_u64(env, argv[0], &ch) ||
        !rutis_napi_get_u64(env, argv[1], &max_frames) || !rutis_napi_get_u64(env, argv[2], &max_bytes)) {
        napi_throw_type_error(env, NULL, "channelTryRecvBatch invalid args");
        return NULL;
    }
    RutisBytes packed = {NULL, 0, 0};
    RutisError *err = NULL;
    int32_t rc = rutis_channel_try_recv_batch(ch, (size_t)max_frames, (size_t)max_bytes, &packed, &err);
    if (rc == 1) return rutis_napi_null(env);
    if (rc != 0) return rutis_napi_throw_error(env, err, 0, 0);
    napi_value out = rutis_napi_make_u8_copy(env, packed.ptr, packed.len);
    rutis_bytes_free(packed);
    return out;
}

static napi_value fn_abort(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t handle = 0;
    if (argc >= 1 && rutis_napi_get_u64(env, argv[0], &handle)) rutis_abort(handle);
    return NULL;
}

static napi_value fn_drop(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t handle = 0;
    if (argc >= 1 && rutis_napi_get_u64(env, argv[0], &handle) && handle != 0) {
        rutis_drop(handle);
        rutis_napi_release_host_callbacks(env, handle);
    }
    return NULL;
}

napi_value napi_register_module_v1(napi_env env, napi_value exports) {
    g_js_thread = pthread_self();
    const napi_property_descriptor props[] = {
        {"abiVersion", NULL, fn_abi_version, NULL, NULL, NULL, napi_default, NULL},
        {"manifestJson", NULL, fn_manifest_json, NULL, NULL, NULL, napi_default, NULL},
        {"callJson", NULL, fn_call_json, NULL, NULL, NULL, napi_default, NULL},
        {"streamOpen", NULL, fn_stream_open, NULL, NULL, NULL, napi_default, NULL},
        {"streamNext", NULL, fn_stream_next, NULL, NULL, NULL, napi_default, NULL},
        {"streamFree", NULL, fn_stream_free, NULL, NULL, NULL, napi_default, NULL},
        {"channelSend", NULL, fn_channel_send, NULL, NULL, NULL, napi_default, NULL},
        {"channelSendBatch", NULL, fn_channel_send_batch, NULL, NULL, NULL, napi_default, NULL},
        {"channelRecv", NULL, fn_channel_recv, NULL, NULL, NULL, napi_default, NULL},
        {"channelRecvInto", NULL, fn_channel_recv_into, NULL, NULL, NULL, napi_default, NULL},
        {"channelRecvBatch", NULL, fn_channel_recv_batch, NULL, NULL, NULL, napi_default, NULL},
        {"channelTryRecvBatch", NULL, fn_channel_try_recv_batch, NULL, NULL, NULL, napi_default, NULL},
        {"fastOnSync", NULL, fn_fast_on_sync, NULL, NULL, NULL, napi_default, NULL},
        {"fastOff", NULL, fn_fast_off, NULL, NULL, NULL, napi_default, NULL},
        {"fastBailInto", NULL, fn_fast_bail_into, NULL, NULL, NULL, napi_default, NULL},
        {"fastEmit", NULL, fn_fast_emit, NULL, NULL, NULL, napi_default, NULL},
        {"fastServiceRegister", NULL, fn_fast_service_register, NULL, NULL, NULL, napi_default, NULL},
        {"fastServiceUnregister", NULL, fn_fast_service_unregister, NULL, NULL, NULL, napi_default, NULL},
        {"fastServiceCallInto", NULL, fn_fast_service_call_into, NULL, NULL, NULL, napi_default, NULL},
        {"abort", NULL, fn_abort, NULL, NULL, NULL, napi_default, NULL},
        {"drop", NULL, fn_drop, NULL, NULL, NULL, napi_default, NULL},
    };
    napi_define_properties(env, exports, sizeof(props) / sizeof(props[0]), props);
    return exports;
}
