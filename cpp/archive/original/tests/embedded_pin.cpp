// A real N-API root that cannot be found by enumerating JS properties.
// Each fixture is loaded into a single isolate on its owner lane.
#define BUILDING_NODE_EXTENSION
#include <node_api.h>

namespace {
thread_local napi_ref pin{};
napi_value hold(napi_env env,napi_callback_info info) {
    napi_value value;
    size_t argc=1;
    if (napi_get_cb_info(env,info,&argc,&value,nullptr,nullptr)!=napi_ok) return nullptr;
    if (!argc) {
        if (pin && napi_get_reference_value(env,pin,&value)==napi_ok) return value;
        return nullptr;
    }
    if (pin) {
        napi_delete_reference(env,pin);
        pin=nullptr;
    }
    napi_valuetype type;
    if (napi_typeof(env,value,&type)!=napi_ok) return nullptr;
    if (type==napi_object && napi_create_reference(env,value,1,&pin)!=napi_ok)
        napi_throw_error(env,nullptr,"could not pin fixture");
    return value;
}
}
NAPI_MODULE_INIT() {
    napi_value fn;
    if (napi_create_function(env,"hold",4,hold,nullptr,&fn)!=napi_ok) return nullptr;
    return fn;
}
