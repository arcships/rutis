#ifndef RUTIS_NAPI_INTERNAL_H
#define RUTIS_NAPI_INTERNAL_H

#define NAPI_VERSION 8
#include <node_api.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "rutis_ffi.h"

extern pthread_t g_js_thread;

napi_value rutis_napi_throw_error(napi_env env, RutisError *err, int has_needed, size_t needed);
int rutis_napi_get_u64(napi_env env, napi_value val, uint64_t *out);
char *rutis_napi_get_utf8(napi_env env, napi_value val);
int rutis_napi_get_bytes(napi_env env, napi_value val, uint8_t **ptr, size_t *len);
napi_value rutis_napi_make_u8_copy(napi_env env, const uint8_t *src, size_t len);
napi_value rutis_napi_null(napi_env env);

napi_value fn_fast_on_sync(napi_env env, napi_callback_info info);
napi_value fn_fast_off(napi_env env, napi_callback_info info);
napi_value fn_fast_bail_into(napi_env env, napi_callback_info info);
napi_value fn_fast_emit(napi_env env, napi_callback_info info);
napi_value fn_fast_service_register(napi_env env, napi_callback_info info);
napi_value fn_fast_service_unregister(napi_env env, napi_callback_info info);
napi_value fn_fast_service_call_into(napi_env env, napi_callback_info info);
void rutis_napi_release_host_callbacks(napi_env env, uint64_t host);

#endif
