#include "rutis_napi_internal.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct EventListener {
    uint64_t host;
    uint64_t listener_id;
    napi_env env;
    napi_ref fn_ref;
    napi_threadsafe_function tsfn;
    atomic_int active;
    struct EventListener *next;
} EventListener;

typedef struct AsyncEventMsg {
    size_t len;
    uint8_t data[];
} AsyncEventMsg;

typedef struct ServiceEntry {
    uint64_t host;
    char *name;
    napi_env env;
    napi_ref fn_ref;
    struct ServiceEntry *next;
} ServiceEntry;

static EventListener *g_listeners = NULL;
static ServiceEntry *g_services = NULL;

static int is_function(napi_env env, napi_value val) {
    napi_valuetype t;
    return napi_typeof(env, val, &t) == napi_ok && t == napi_function;
}

static void tsfn_finalize(napi_env env, void *finalize_data, void *finalize_hint) {
    (void)env;
    (void)finalize_hint;
    free(finalize_data);
}

static void tsfn_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    EventListener *ctx = (EventListener *)context;
    AsyncEventMsg *msg = (AsyncEventMsg *)data;
    if (env != NULL && js_cb != NULL && ctx != NULL && atomic_load(&ctx->active)) {
        napi_value undef, arg, ret;
        napi_get_undefined(env, &undef);
        arg = rutis_napi_make_u8_copy(env, msg ? msg->data : NULL, msg ? msg->len : 0);
        if (arg != NULL && napi_call_function(env, undef, js_cb, 1, &arg, &ret) != napi_ok) {
            napi_value ignored;
            napi_get_and_clear_last_exception(env, &ignored);
        }
    }
    free(msg);
}

static int32_t napi_event_trampoline(
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
) {
    EventListener *ctx = (EventListener *)userdata;
    if (!ctx || !atomic_load(&ctx->active)) return RUTIS_FAST_NO_RESULT;
    if (rutis_same_thread(rutis_current_thread(), g_js_thread)) {
        napi_env env = ctx->env;
        napi_handle_scope scope;
        if (napi_open_handle_scope(env, &scope) != napi_ok) return -1;
        napi_value fn, undef, arg, ret;
        if (napi_get_reference_value(env, ctx->fn_ref, &fn) != napi_ok) {
            napi_close_handle_scope(env, scope);
            return RUTIS_FAST_NO_RESULT;
        }
        napi_get_undefined(env, &undef);
        arg = rutis_napi_make_u8_copy(env, payload, payload_len);
        napi_status st = arg ? napi_call_function(env, undef, fn, 1, &arg, &ret) : napi_generic_failure;
        if (st != napi_ok) {
            napi_value ignored;
            napi_get_and_clear_last_exception(env, &ignored);
            napi_close_handle_scope(env, scope);
            return -1;
        }
        napi_valuetype rt;
        if (napi_typeof(env, ret, &rt) != napi_ok || rt == napi_null || rt == napi_undefined) {
            napi_close_handle_scope(env, scope);
            return RUTIS_FAST_NO_RESULT;
        }
        uint8_t *out_ptr = NULL;
        size_t out_len = 0;
        if (!rutis_napi_get_bytes(env, ret, &out_ptr, &out_len)) {
            napi_close_handle_scope(env, scope);
            return -1;
        }
        RutisBytes b = rutis_bytes_alloc(out_len);
        if (out_len > 0 && b.ptr && out_ptr) memcpy(b.ptr, out_ptr, out_len);
        *out_result = b;
        napi_close_handle_scope(env, scope);
        return RUTIS_FAST_OK;
    }
    AsyncEventMsg *msg = (AsyncEventMsg *)malloc(sizeof(AsyncEventMsg) + payload_len);
    if (!msg) return -1;
    msg->len = payload_len;
    if (payload_len > 0 && payload) memcpy(msg->data, payload, payload_len);
    if (napi_call_threadsafe_function(ctx->tsfn, msg, napi_tsfn_nonblocking) != napi_ok) free(msg);
    return RUTIS_FAST_NO_RESULT;
}

static int32_t napi_service_trampoline(
    const char *method,
    size_t method_len,
    const uint8_t *payload,
    size_t payload_len,
    void *userdata,
    RutisBytes *out_result
) {
    ServiceEntry *entry = (ServiceEntry *)userdata;
    if (!entry || !rutis_same_thread(rutis_current_thread(), g_js_thread)) return -1;
    napi_env env = entry->env;
    napi_handle_scope scope;
    if (napi_open_handle_scope(env, &scope) != napi_ok) return -1;
    napi_value fn, undef, argv[2], ret;
    if (napi_get_reference_value(env, entry->fn_ref, &fn) != napi_ok) {
        napi_close_handle_scope(env, scope);
        return -1;
    }
    napi_get_undefined(env, &undef);
    napi_create_string_utf8(env, method ? method : "", method_len, &argv[0]);
    argv[1] = rutis_napi_make_u8_copy(env, payload, payload_len);
    if (!argv[1] || napi_call_function(env, undef, fn, 2, argv, &ret) != napi_ok) {
        napi_value ignored;
        napi_get_and_clear_last_exception(env, &ignored);
        napi_close_handle_scope(env, scope);
        return -1;
    }
    uint8_t *out_ptr = NULL;
    size_t out_len = 0;
    if (!rutis_napi_get_bytes(env, ret, &out_ptr, &out_len)) {
        napi_close_handle_scope(env, scope);
        return -1;
    }
    RutisBytes b = rutis_bytes_alloc(out_len);
    if (out_len > 0 && b.ptr && out_ptr) memcpy(b.ptr, out_ptr, out_len);
    *out_result = b;
    napi_close_handle_scope(env, scope);
    return RUTIS_FAST_OK;
}

void rutis_napi_release_host_callbacks(napi_env env, uint64_t host) {
    EventListener **lp = &g_listeners;
    while (*lp) {
        EventListener *cur = *lp;
        if (cur->host == host) {
            *lp = cur->next;
            atomic_store(&cur->active, 0);
            napi_delete_reference(env, cur->fn_ref);
            napi_release_threadsafe_function(cur->tsfn, napi_tsfn_release);
        } else {
            lp = &cur->next;
        }
    }
    ServiceEntry **sp = &g_services;
    while (*sp) {
        ServiceEntry *cur = *sp;
        if (cur->host == host) {
            *sp = cur->next;
            napi_delete_reference(env, cur->fn_ref);
            free(cur->name);
            free(cur);
        } else {
            sp = &cur->next;
        }
    }
}

napi_value fn_fast_on_sync(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t host = 0;
    char *event = NULL;
    if (argc < 3 || !rutis_napi_get_u64(env, argv[0], &host) ||
        !(event = rutis_napi_get_utf8(env, argv[1])) || !is_function(env, argv[2])) {
        free(event);
        napi_throw_type_error(env, NULL, "fastOnSync(host, event, fn) invalid args");
        return NULL;
    }
    EventListener *ctx = (EventListener *)calloc(1, sizeof(EventListener));
    ctx->host = host;
    ctx->env = env;
    atomic_store(&ctx->active, 1);
    napi_create_reference(env, argv[2], 1, &ctx->fn_ref);
    napi_value res_name;
    napi_create_string_utf8(env, "rutis_fast_event", NAPI_AUTO_LENGTH, &res_name);
    napi_create_threadsafe_function(env, argv[2], NULL, res_name, 0, 1, ctx, tsfn_finalize, ctx, tsfn_call_js, &ctx->tsfn);
    napi_unref_threadsafe_function(env, ctx->tsfn);

    RutisError *err = NULL;
    uint64_t lid = rutis_fast_on_sync(host, event, napi_event_trampoline, ctx, &err);
    free(event);
    if (lid == 0) {
        atomic_store(&ctx->active, 0);
        napi_delete_reference(env, ctx->fn_ref);
        napi_release_threadsafe_function(ctx->tsfn, napi_tsfn_abort);
        return rutis_napi_throw_error(env, err, 0, 0);
    }
    ctx->listener_id = lid;
    ctx->next = g_listeners;
    g_listeners = ctx;
    napi_value out;
    napi_create_bigint_uint64(env, lid, &out);
    return out;
}

napi_value fn_fast_off(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t host = 0, lid = 0;
    if (argc < 2 || !rutis_napi_get_u64(env, argv[0], &host) || !rutis_napi_get_u64(env, argv[1], &lid)) {
        napi_throw_type_error(env, NULL, "fastOff(host, listenerId) invalid args");
        return NULL;
    }
    RutisError *err = NULL;
    if (rutis_fast_off(host, lid, &err) != 0) return rutis_napi_throw_error(env, err, 0, 0);
    EventListener **lp = &g_listeners;
    while (*lp) {
        EventListener *cur = *lp;
        if (cur->host == host && cur->listener_id == lid) {
            *lp = cur->next;
            atomic_store(&cur->active, 0);
            napi_delete_reference(env, cur->fn_ref);
            napi_release_threadsafe_function(cur->tsfn, napi_tsfn_release);
            break;
        }
        lp = &cur->next;
    }
    return NULL;
}

napi_value fn_fast_bail_into(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value argv[4];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t host = 0;
    uint8_t *payload = NULL, *out_buf = NULL;
    size_t payload_len = 0, out_cap = 0;
    char *event = NULL;
    if (argc < 4 || !rutis_napi_get_u64(env, argv[0], &host) ||
        !(event = rutis_napi_get_utf8(env, argv[1])) ||
        !rutis_napi_get_bytes(env, argv[2], &payload, &payload_len) ||
        !rutis_napi_get_bytes(env, argv[3], &out_buf, &out_cap)) {
        free(event);
        napi_throw_type_error(env, NULL, "fastBailInto invalid args");
        return NULL;
    }
    size_t out_len = 0;
    RutisError *err = NULL;
    int32_t rc = rutis_fast_bail_into(host, event, payload, payload_len, out_buf, out_cap, &out_len, &err);
    free(event);
    if (rc == 1) return rutis_napi_null(env);
    if (rc != 0) return rutis_napi_throw_error(env, err, 1, out_len);
    napi_value out;
    napi_create_double(env, (double)out_len, &out);
    return out;
}

napi_value fn_fast_emit(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t host = 0;
    uint8_t *payload = NULL;
    size_t payload_len = 0;
    char *event = NULL;
    if (argc < 3 || !rutis_napi_get_u64(env, argv[0], &host) ||
        !(event = rutis_napi_get_utf8(env, argv[1])) ||
        !rutis_napi_get_bytes(env, argv[2], &payload, &payload_len)) {
        free(event);
        napi_throw_type_error(env, NULL, "fastEmit invalid args");
        return NULL;
    }
    RutisError *err = NULL;
    int32_t rc = rutis_fast_emit(host, event, payload, payload_len, &err);
    free(event);
    if (rc != 0) return rutis_napi_throw_error(env, err, 0, 0);
    return NULL;
}

napi_value fn_fast_service_register(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value argv[4];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t host = 0;
    char *name = NULL;
    if (argc < 3 || !rutis_napi_get_u64(env, argv[0], &host) ||
        !(name = rutis_napi_get_utf8(env, argv[1])) || !is_function(env, argv[2])) {
        free(name);
        napi_throw_type_error(env, NULL, "fastServiceRegister invalid args");
        return NULL;
    }
    ServiceEntry *entry = (ServiceEntry *)calloc(1, sizeof(ServiceEntry));
    entry->host = host;
    entry->name = name;
    entry->env = env;
    napi_create_reference(env, argv[2], 1, &entry->fn_ref);

    RutisError *err = NULL;
    char *methods = argc > 3 ? rutis_napi_get_utf8(env, argv[3]) : NULL;
    int32_t rc = methods
        ? rutis_fast_service_register_methods(host, name, methods, napi_service_trampoline, entry, &err)
        : rutis_fast_service_register(host, name, napi_service_trampoline, entry, &err);
    free(methods);
    if (rc != 0) {
        napi_delete_reference(env, entry->fn_ref);
        free(entry->name);
        free(entry);
        return rutis_napi_throw_error(env, err, 0, 0);
    }
    ServiceEntry **sp = &g_services;
    while (*sp) {
        ServiceEntry *cur = *sp;
        if (cur->host == host && strcmp(cur->name, name) == 0) {
            *sp = cur->next;
            napi_delete_reference(env, cur->fn_ref);
            free(cur->name);
            free(cur);
            break;
        }
        sp = &cur->next;
    }
    entry->next = g_services;
    g_services = entry;
    return NULL;
}

napi_value fn_fast_service_unregister(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value argv[2];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t host = 0;
    char *name = NULL;
    if (argc < 2 || !rutis_napi_get_u64(env, argv[0], &host) || !(name = rutis_napi_get_utf8(env, argv[1]))) {
        free(name);
        napi_throw_type_error(env, NULL, "fastServiceUnregister invalid args");
        return NULL;
    }
    RutisError *err = NULL;
    int32_t rc = rutis_fast_service_unregister(host, name, &err);
    if (rc != 0) {
        free(name);
        return rutis_napi_throw_error(env, err, 0, 0);
    }
    ServiceEntry **sp = &g_services;
    while (*sp) {
        ServiceEntry *cur = *sp;
        if (cur->host == host && strcmp(cur->name, name) == 0) {
            *sp = cur->next;
            napi_delete_reference(env, cur->fn_ref);
            free(cur->name);
            free(cur);
            break;
        }
        sp = &cur->next;
    }
    free(name);
    return NULL;
}

napi_value fn_fast_service_call_into(napi_env env, napi_callback_info info) {
    size_t argc = 5;
    napi_value argv[5];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    uint64_t host = 0;
    uint8_t *payload = NULL, *out_buf = NULL;
    size_t payload_len = 0, out_cap = 0;
    char *svc = NULL, *mth = NULL;
    if (argc < 5 || !rutis_napi_get_u64(env, argv[0], &host) ||
        !(svc = rutis_napi_get_utf8(env, argv[1])) ||
        !(mth = rutis_napi_get_utf8(env, argv[2])) ||
        !rutis_napi_get_bytes(env, argv[3], &payload, &payload_len) ||
        !rutis_napi_get_bytes(env, argv[4], &out_buf, &out_cap)) {
        free(svc);
        free(mth);
        napi_throw_type_error(env, NULL, "fastServiceCallInto invalid args");
        return NULL;
    }
    size_t out_len = 0;
    RutisError *err = NULL;
    int32_t rc = rutis_fast_service_call_into(host, svc, mth, payload, payload_len, out_buf, out_cap, &out_len, &err);
    free(svc);
    free(mth);
    if (rc != 0) return rutis_napi_throw_error(env, err, 1, out_len);
    napi_value out;
    napi_create_double(env, (double)out_len, &out);
    return out;
}
