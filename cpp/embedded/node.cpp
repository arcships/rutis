#define BUILDING_NODE_EXTENSION
#include <node_embedding_api.h>
#include "views.hpp"
#include "gc_timing.hpp"
#ifdef RUTIS_V8_STORE
extern "C" void rutis_store_monitor(void (*)(int) noexcept) noexcept;
extern "C" napi_ref rutis_store_init(napi_env) noexcept;
extern "C" void* rutis_store_hold(napi_env,napi_ref,napi_value,void*,size_t,size_t) noexcept;
extern "C" void* rutis_store_page(napi_env,napi_ref,const int32_t*,size_t,napi_value*) noexcept;
extern "C" void rutis_store_revoke(void*) noexcept;
extern "C" void rutis_store_drop(void*) noexcept;
extern "C" void rutis_store_collect() noexcept;
#endif
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <utility>

namespace rutis::embedded {
namespace {
using Status=node_embedding_status;
static void check(Status s) {
    if (s==Status::kOk) return;
    auto msg=node_embedding_last_error_message_get();
    throw std::runtime_error(msg && *msg ? msg : "libnode embedding failed");
}
static void ok(napi_env env,napi_status s) {
    if (s==napi_ok) return;
    napi_value error{},message{};
    char buf[2048]={};
    size_t size{};
    if (napi_get_and_clear_last_exception(env,&error)==napi_ok && error &&
        napi_coerce_to_string(env,error,&message)==napi_ok &&
        napi_get_value_string_utf8(env,message,buf,sizeof buf,&size)==napi_ok)
        throw std::runtime_error(std::string(buf,size));
    throw std::runtime_error("Node-API error "+std::to_string(int(s)));
}
static napi_value string(napi_env e,const std::string& x) {
    napi_value v;
    ok(e,napi_create_string_utf8(e,x.data(),x.size(),&v));
    return v;
}
static std::string text(napi_env e,napi_value v) {
    size_t len=0;
    ok(e,napi_get_value_string_utf8(e,v,nullptr,0,&len));
    std::string s(len,'\0');
    ok(e,napi_get_value_string_utf8(e,v,s.data(),len+1,&len));
    return s;
}
// Tag the underlying ArrayBuffer, so Buffer.subarray() and Uint8Array
// views recover the same C++ owner even when the original wrapper is gone.
constexpr napi_type_tag viewTag{0x7469736275666665ULL,0x7275746973763101ULL};
void releaseBuffer(napi_env,void*,void* hint) { delete static_cast<Value*>(hint); }
struct JsState {
    node_embedding_runtime rt{};
    napi_env suspended{};
    napi_ref bridge{};
    Nodes nodes;
    std::unordered_map<Proxy*,napi_ref> tokens;
    std::atomic_size_t proxyCount=0;
};
struct JsValues {
    napi_env e;
    bool& needsTurn;
    napi_ref store{};
    Engine* engine{};
    JsState* state{};
    napi_value helper(const char* name,std::initializer_list<napi_value> args) const {
        napi_value receiver,fn,out;
        ok(e,napi_get_reference_value(e,state->bridge,&receiver));
        ok(e,napi_get_named_property(e,receiver,name,&fn));
        ok(e,napi_call_function(e,receiver,fn,args.size(),args.begin(),&out));
        return out;
    }
    static void dropProxy(napi_env env,void* p,void* hint) {
        auto* state=static_cast<JsState*>(hint);
        auto* proxy=static_cast<Proxy*>(p);
        auto it=state->tokens.find(proxy);
        if (it!=state->tokens.end()) {
            if (env) napi_delete_reference(env,it->second);
            state->tokens.erase(it);
        }
        delete proxy;
        --state->proxyCount;
    }
    static void dropText(napi_env,void*,void* p) { delete static_cast<Value*>(p); }
    napi_value viewTo(const Value& v) const {
        auto n=nodeOf(v);
        napi_value out;
        if (n->owner==engine) {
            ok(e,napi_get_reference_value(e,static_cast<napi_ref>(n->native),&out));
            if (n->kind==PortValue::JsText) ok(e,napi_get_element(e,out,0,&out));
            return out;
        }
        if (n->kind==PortValue::JsText) return string(e,view_text(v));
        if (n->string()) {
            if (n->owner)
                if (auto origin=n->owner->origin.lock()) origin->watch(engine->consumer);
            auto* pin=new Value(v);
            bool copied=false;
            auto status=n->kind==PortValue::Latin1 ?
                node_api_create_external_string_latin1(e,static_cast<char*>(n->chars),n->length,
                    dropText,pin,&out,&copied) :
                node_api_create_external_string_utf16(e,static_cast<char16_t*>(n->chars),n->length,
                    dropText,pin,&out,&copied);
            if (status!=napi_ok) {delete pin; ok(e,status);}
            if (copied) ++engine->copiedStrings;
            else ++engine->externalStrings;
            needsTurn=true;
            return out;
        }
        auto id=to(n->id);
        napi_value page=nullptr;
#ifdef RUTIS_V8_STORE
        if (engine->adaptiveReply && n->kind==PortValue::Array && n->owner) {
            auto w=n->window.load();
            if (w && w->ticket==n->owner->waiting.load() && w->integers.size()>=32) {
                napi_value data;
                auto* handle=rutis_store_page(e,store,w->integers.data(),w->integers.size(),&data);
                if (handle) {
                    std::shared_ptr<void> flag(handle,rutis_store_revoke);
                    std::lock_guard lock(w->mutex);
                    if (!w->revoked && !w->flag) {
                        w->flag=std::move(flag);
                        page=data;
                    }
                }
            }
        }
#endif
        auto existing=page ? helper("find",{id,page}) : helper("find",{id});
        napi_valuetype t;
        ok(e,napi_typeof(e,existing,&t));
        if (t!=napi_undefined) return existing;
        auto holder=std::make_unique<Proxy>(v,engine);
        napi_value cap;
        ok(e,napi_create_external(e,holder.get(),dropProxy,state,&cap));
        ++state->proxyCount;
        auto* proxy=holder.release();
        needsTurn=true;
        napi_value token;
        ok(e,napi_create_object(e,&token));
        ok(e,napi_set_named_property(e,token,"handle",cap));
        if (page) ok(e,napi_set_named_property(e,token,"page",page));
        napi_ref weak;
        // Watch the actual external, including any retained native alias
        // of it. A JS wrapper may disappear before its handle does.
        ok(e,napi_create_reference(e,cap,0,&weak));
        state->tokens.emplace(proxy,weak);
        return helper("wrap",{id,to(n->kind==PortValue::Array),token});
    }
    Value borrow(napi_value obj,bool array,size_t textLength=0) const;
    bool prefer(napi_value v) const {
        napi_valuetype kind;
        ok(e,napi_typeof(e,v,&kind));
        if (kind==napi_string) {
            size_t len=0;
            ok(e,napi_get_value_string_utf16(e,v,nullptr,0,&len));
            return len>=4096;
        }
        return kind==napi_object;
    }
    void seed(napi_value obj,const Value& arg,ReadScope& scope) const {
        if (!arg.is_live()) return;
        auto n=nodeOf(arg);
        if (n->owner!=engine || (n->kind!=PortValue::Array && n->kind!=PortValue::Record)) return;
        auto result=helper("seed",{obj});
        napi_valuetype kind;
        ok(e,napi_typeof(e,result,&kind));
        if (kind!=napi_object) return;
        auto w=std::make_shared<ReadWindow>();
        if (n->kind==PortValue::Array) {
            napi_typedarray_type type;
            size_t len;
            void* p;
            ok(e,napi_get_typedarray_info(e,result,&type,&len,&p,nullptr,nullptr));
            if (type!=napi_int32_array || len>1024) return;
            w->integers.resize(len);
            if (len) std::memcpy(w->integers.data(),p,len*sizeof(int32_t));
        } else {
            // seed validates own data descriptors. Consume the flat pairs
            // without classifying a second object or enumerating keys twice.
            uint32_t count;
            ok(e,napi_get_array_length(e,result,&count));
            if (count>32 || count%2) return;
            w->fields=Value::object();
            for (uint32_t i=0;i<count;i+=2) {
                napi_value key,value;
                ok(e,napi_get_element(e,result,i,&key));
                ok(e,napi_get_element(e,result,i+1,&value));
                w->fields[text(e,key)]=from(value);
            }
        }
        scope.publish(n,std::move(w));
    }
    Value arguments(napi_value list,Transfer mode,ReadScope* scope=nullptr) const {
        if (mode==Transfer::Copy) return from(list);
        uint32_t count;
        ok(e,napi_get_array_length(e,list,&count));
        auto result=Value::array();
        if (mode==Transfer::Automatic) detail::LiveAccess::requestAdaptiveReply(result);
        for (uint32_t i=0;i<count;i++) {
            napi_value item;
            ok(e,napi_get_element(e,list,i,&item));
            result.push_back(from(item,0,mode==Transfer::View || prefer(item)));
        }
        if (scope && mode==Transfer::Automatic) for (uint32_t i=0;i<count;i++) {
            if (!result.at(i).is_live()) continue;
            napi_value item;
            ok(e,napi_get_element(e,list,i,&item));
            seed(item,result.at(i),*scope);
        }
        return result;
    }
    napi_value buffer(const Value& v) const {
        napi_value out,ab;
        if (!v.size()) {
            ok(e,napi_create_buffer(e,0,nullptr,&out));
            return out;
        }
        if (engine) detail::BufferAccess::watch(v,engine->consumer);
        auto hold=std::make_unique<Value>(v);
        ok(e,napi_create_external_buffer(e,v.size(),v.buffer_data(),releaseBuffer,hold.get(),&out));
        needsTurn=true;
        auto* owner=hold.release(); // backing store finalizer now owns the reference
        ok(e,napi_get_typedarray_info(e,out,nullptr,nullptr,nullptr,&ab,nullptr));
        ok(e,napi_type_tag_object(e,ab,&viewTag));
        ok(e,napi_wrap(e,ab,owner,nullptr,nullptr,nullptr));
        return out;
    }
    Value bytes(napi_value ab,void* data,size_t n,size_t offset) const {
        bool detached=false,owned=false;
        ok(e,napi_is_detached_arraybuffer(e,ab,&detached));
        if (detached) throw std::runtime_error("detached byte buffer");
        ok(e,napi_check_object_type_tag(e,ab,&viewTag,&owned));
        if (owned) {
            void* p{};
            ok(e,napi_unwrap(e,ab,&p));
            auto view=static_cast<Value*>(p)->slice(offset,n);
            if (n && view.buffer_data()!=data) throw std::runtime_error("invalid shared view");
            return view;
        }
#ifdef RUTIS_V8_STORE
        // Retain the fixed backing store across detachment. Node's allocator
        // must also outlive the last store, including after a source reload.
        if (store && n && engine) {
            if (auto* owner=rutis_store_hold(e,store,ab,data,offset,n)) {
                std::shared_ptr<void> backing(owner,rutis_store_drop);
                auto lease=engine->retain([backing=std::move(backing)]{});
                return detail::BufferAccess::wrap(std::move(lease),
                    static_cast<uint8_t*>(data),n,engine->origin.lock());
            }
            bool pending=false;
            ok(e,napi_is_exception_pending(e,&pending));
            if (pending) ok(e,napi_pending_exception);
        }
#endif
        auto result=Value::buffer(n);
        if (n) std::memcpy(result.buffer_data(),data,n);
        return result;
    }
    napi_value to(const Value& x,unsigned depth=0) const {
        if (depth>64) throw std::runtime_error("package value nested too deep");
        napi_value v;
        if (x.is_live()) return viewTo(x);
        if (x.is_null()) ok(e,napi_get_null(e,&v));
        else if (x.is_bool()) ok(e,napi_get_boolean(e,x.get<bool>(),&v));
        else if (x.is_unsigned() && x.get<uint64_t>()>9007199254740991ULL)
            ok(e,napi_create_bigint_uint64(e,x.get<uint64_t>(),&v));
        else if (x.is_number_integer() && !x.is_unsigned() &&
                 (x.get<int64_t>() < -9007199254740991LL || x.get<int64_t>()>9007199254740991LL))
            ok(e,napi_create_bigint_int64(e,x.get<int64_t>(),&v));
        else if (x.is_number()) ok(e,napi_create_double(e,x.get<double>(),&v));
        else if (x.is_string()) return string(e,x.text());
        else if (x.is_buffer()) return buffer(x);
        else if (x.is_array()) {
            ok(e,napi_create_array_with_length(e,x.size(),&v));
            uint32_t i=0;
            for (const auto& item:x) ok(e,napi_set_element(e,v,i++,to(item,depth+1)));
        } else if (x.is_object()) {
            ok(e,napi_create_object(e,&v));
            for (const auto& [key,item]:x.items()) {
                napi_property_descriptor prop{};
                prop.name=string(e,key);
                prop.value=to(item,depth+1);
                prop.attributes=napi_default_jsproperty;
                ok(e,napi_define_properties(e,v,1,&prop));
            }
        } else throw std::runtime_error("unsupported package value");
        return v;
    }
    Value from(napi_value v,unsigned depth=0,bool live=false) const {
        if (depth>64) throw std::runtime_error("package value nested too deep");
        napi_valuetype kind;
        ok(e,napi_typeof(e,v,&kind));
        if (kind==napi_null) return nullptr;
        if (kind==napi_boolean) {
            bool b;
            ok(e,napi_get_value_bool(e,v,&b));
            return b;
        }
        if (kind==napi_number) {
            double d;
            ok(e,napi_get_value_double(e,v,&d));
            if (std::abs(d)<=9007199254740991. && std::trunc(d)==d && !(d==0 && std::signbit(d)))
                return static_cast<int64_t>(d);
            return d;
        }
        if (kind==napi_bigint) {
            int64_t i;
            uint64_t u;
            bool exact;
            ok(e,napi_get_value_bigint_int64(e,v,&i,&exact));
            if (exact) return i;
            ok(e,napi_get_value_bigint_uint64(e,v,&u,&exact));
            if (exact) return u;
            throw std::runtime_error("integer outside 64-bit range");
        }
        if (kind==napi_string) {
            if (live) {
                size_t len=0;
                ok(e,napi_get_value_string_utf16(e,v,nullptr,0,&len));
                if (len>=256) {
                    auto box=helper("textBox",{v});
                    ok(e,napi_typeof(e,box,&kind));
                    if (kind==napi_object) return borrow(box,false,len);
                }
            }
            return text(e,v);
        }
        if (kind!=napi_object) throw std::runtime_error("unsupported package value");
        if (state && state->bridge) {
            auto box=helper("unwrap",{v});
            ok(e,napi_typeof(e,box,&kind));
            if (kind==napi_external) {
                void* p;
                ok(e,napi_get_value_external(e,box,&p));
                return static_cast<Proxy*>(p)->handle();
            }
            if (kind==napi_object) {
                napi_value raw;
                ok(e,napi_get_element(e,box,0,&raw));
                return from(raw,depth+1,true);
            }
        }
        bool yes;
        ok(e,napi_is_array(e,v,&yes));
        if (yes) {
            if (live) return borrow(v,true);
            uint32_t n;
            ok(e,napi_get_array_length(e,v,&n));
            auto result=Value::array();
            for (uint32_t i=0;i<n;++i) {
                napi_value item;
                ok(e,napi_get_element(e,v,i,&item));
                result.push_back(from(item,depth+1));
            }
            return result;
        }
        ok(e,napi_is_typedarray(e,v,&yes));
        if (yes) {
            napi_value ab;
            size_t offset,n;
            void* data;
            napi_typedarray_type type;
            ok(e,napi_get_typedarray_info(e,v,&type,&n,&data,&ab,&offset));
            if (type!=napi_uint8_array && type!=napi_uint8_clamped_array)
                throw std::runtime_error("expected byte view");
            return bytes(ab,data,n,offset);
        }
        ok(e,napi_is_arraybuffer(e,v,&yes));
        if (yes) {
            void* data;
            size_t n;
            ok(e,napi_get_arraybuffer_info(e,v,&data,&n));
            return bytes(v,data,n,0);
        }
        if (live) return borrow(v,false);
        napi_value proto,plain,expected,keys;
        ok(e,napi_get_prototype(e,v,&proto));
        ok(e,napi_typeof(e,proto,&kind));
        if (kind!=napi_null) {
            ok(e,napi_create_object(e,&plain));
            ok(e,napi_get_prototype(e,plain,&expected));
            ok(e,napi_strict_equals(e,proto,expected,&yes));
            if (!yes) throw std::runtime_error("unsupported package value");
        }
        ok(e,napi_get_all_property_names(e,v,napi_key_own_only,napi_key_enumerable,
                                         napi_key_numbers_to_strings,&keys));
        uint32_t n;
        ok(e,napi_get_array_length(e,keys,&n));
        auto result=Value::object();
        for (uint32_t i=0;i<n;++i) {
            napi_value k,item;
            ok(e,napi_get_element(e,keys,i,&k));
            auto key=text(e,k);
            ok(e,napi_get_property(e,v,k,&item));
            result[key]=from(item,depth+1);
        }
        return result;
    }
};
std::atomic_uint environments{};
struct Platform {
    node_embedding_platform ptr{};
    Platform() {
        const char* args[]={"rutis-embedded-host"
        };
        check(node_embedding_platform_create(NODE_EMBEDDING_VERSION,std::size(args),args,
            [](void*,node_embedding_platform_config config){
                using F=node_embedding_platform_flags;
                return node_embedding_platform_config_set_flags(config,
                    F::kDisableNodeOptionsEnv | F::kNoStdioInitialization |
                    F::kNoDefaultSignalHandling | F::kNoParseGlobalDebugVariables);
            },nullptr,&ptr));
    }
    ~Platform(){
        for (unsigned i=0;i<500 && environments.load();++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (!environments.load()) node_embedding_platform_delete(ptr);
    }
};
struct Scope {
    node_embedding_runtime rt;
    node_embedding_node_api_scope scope{};
    napi_env env{};
    explicit Scope(node_embedding_runtime r):rt(r) {
        check(node_embedding_runtime_node_api_scope_open(rt,&scope,&env));
    }
    ~Scope(){node_embedding_runtime_node_api_scope_close(rt,scope);}
    napi_value eval(const std::string& source) {
        napi_value result;
        ok(env,napi_run_script(env,string(env,source),&result));
        return result;
    }
};
// Node is either idle or within a suspended native call. In the latter case
// reuse its current environment, with a nested scope per property operation.
template<class F> Value inOwner(JsState* state,F fn) {
    if (!state->suspended) {
        Scope s(state->rt);
        return fn(s.env);
    }
    auto env=state->suspended;
    napi_handle_scope scope;
    ok(env,napi_open_handle_scope(env,&scope));
    struct End { napi_env e; napi_handle_scope scope; ~End(){napi_close_handle_scope(e,scope);} } end{env,scope};
    return fn(env);
}
Value JsValues::borrow(napi_value obj,bool array,size_t textLength) const {
    double number;
    ok(e,napi_get_value_double(e,helper("identity",{obj}),&number));
    auto id=static_cast<uint64_t>(number);
    auto& entry=state->nodes[id];
    if (auto found=entry.lock()) return detail::LiveAccess::wrap(found);
    auto n=std::make_shared<PortValue>(textLength ? PortValue::JsText :
                                       array ? PortValue::Array : PortValue::Record);
    n->length=textLength;
    n->owner=engine;
    napi_ref ref;
    ok(e,napi_create_reference(e,obj,1,&ref));
    n->native=ref;
    try {
        n->lifetime=engine->retain([s=state,id,ref] {
            auto it=s->nodes.find(id);
            if (it!=s->nodes.end() && it->second.expired()) s->nodes.erase(it);
            try {inOwner(s,[ref](napi_env env)->Value {napi_delete_reference(env,ref);return {};});}
            catch (...) {} // Environment shutdown also releases its reference table.
        });
    } catch (...) {napi_delete_reference(e,ref);throw;}
    n->operation=[s=state,home=engine,ref,backing=store,turn=&needsTurn](
        const std::string& op,const Value& k,const Value& v) {
        return inOwner(s,[&](napi_env env) {
            JsValues converter{env,*turn,backing,home,s};
            napi_value receiver;
            ok(env,napi_get_reference_value(env,ref,&receiver));
            auto result=converter.helper("operate",{receiver,string(env,op),converter.to(k),converter.to(v)});
            return converter.from(result,0,op=="get" || op=="pop" || op=="shift");
        });
    };
    entry=n;
    return detail::LiveAccess::wrap(n);
}
class Node final : public Engine {
    JsState state;
    node_embedding_runtime rt{};
    bool needsTurn=false;
    unsigned turns=0;
    napi_ref invokeRef{};
    napi_ref turnRef{};
    napi_ref storeRef{};
    std::exception_ptr loadingError;
    static napi_value allocate(napi_env env,napi_callback_info info) {
        try {
            size_t count=1;
            napi_value arg;
            void* data{};
            ok(env,napi_get_cb_info(env,info,&count,&arg,nullptr,&data));
            double n;
            if (count!=1 || napi_get_value_double(env,arg,&n)!=napi_ok ||
                n<0 || n>0x7fffffff || std::trunc(n)!=n)
                throw std::runtime_error("invalid buffer length");
            return JsValues{env,static_cast<Node*>(data)->needsTurn}.buffer(Value::buffer(static_cast<size_t>(n)));
        } catch (const std::exception& e) {
            napi_throw_error(env,nullptr,e.what());
            return nullptr;
        }
    }
    static napi_value viewStats(napi_env env,napi_callback_info info) {
        try {
            void* data{};
            ok(env,napi_get_cb_info(env,info,nullptr,nullptr,nullptr,&data));
            auto* me=static_cast<Node*>(data);
            return JsValues{env,me->needsTurn}.to(Value::array({me->externalStrings,me->copiedStrings}));
        } catch (const std::exception& e) {napi_throw_error(env,nullptr,e.what());return nullptr;}
    }
    static napi_value fastItem(napi_env env,napi_callback_info info) {
        size_t count=2;
        napi_value a[2],out;
        void* ptr{};
        int32_t index;
        if (napi_get_cb_info(env,info,&count,a,nullptr,nullptr)!=napi_ok || count!=2 ||
            napi_get_value_external(env,a[0],&ptr)!=napi_ok ||
            napi_get_value_int32(env,a[1],&index)!=napi_ok) return nullptr;
        auto* p=static_cast<Proxy*>(ptr);
        auto* w=p->window();
        if (w && p->native->kind==PortValue::Array &&
            (index==-1 || static_cast<size_t>(index)<w->integers.size()))
            napi_create_int32(env,index==-1 ? static_cast<int32_t>(w->integers.size()) :
                             w->integers[index],&out);
        else napi_get_undefined(env,&out);
        return out;
    }
    static napi_value accessHost(napi_env env,napi_callback_info info) {
        try {
            size_t count=4;
            napi_value a[4];
            void *data{},*ptr{};
            ok(env,napi_get_cb_info(env,info,&count,a,nullptr,&data));
            if (count!=4) throw std::runtime_error("invalid view access");
            auto* me=static_cast<Node*>(data);
            ok(env,napi_get_value_external(env,a[0],&ptr));
            auto* proxy=static_cast<Proxy*>(ptr);
            JsValues values{env,me->needsTurn,me->storeRef,me,&me->state};
            auto op=text(env,a[1]);
            auto key=values.from(a[2]);
            if (op=="get" && key.is_number_integer())
                if (auto* hit=proxy->cached(key.get<uint64_t>())) return values.to(*hit);
            auto value=(op=="push" || op=="unshift") ? values.arguments(a[3],Transfer::View)
                                                        : values.from(a[3],0,op=="set");
            auto& active=me->state.suspended;
            if (active) throw std::runtime_error("recursive live view access");
            active=env;
            struct Reset { napi_env& active; ~Reset(){active=nullptr;} } reset{active};
            auto result=proxy->invoke(op,key,value);
            return values.to(result);
        } catch (const std::exception& e) {napi_throw_error(env,nullptr,e.what());return nullptr;}
    }
    static napi_value callHost(napi_env env,napi_callback_info info) {
        try {
            void* data{};
            size_t count=4;
            napi_value argv[4];
            ok(env,napi_get_cb_info(env,info,&count,argv,nullptr,&data));
            if (count!=4) throw std::runtime_error("missing call arguments");
            auto* me=static_cast<Node*>(data);
            auto& active=me->state.suspended;
            if (active) throw std::runtime_error("recursive view service call");
            active=env;
            struct Reset { napi_env& active; ~Reset(){active=nullptr;} } reset{active};
            me->flush();
            JsValues values{env,me->needsTurn,me->storeRef,me,&me->state};
            auto service=text(env,argv[0]), method=text(env,argv[1]);
            bool live;
            ok(env,napi_get_value_bool(env,argv[3],&live));
            Value result;
            {
                ReadScope scope;
                result=me->call(service,method,values.arguments(argv[2],me->policy(service,method,live),&scope));
            }
            return values.to(result);
        } catch (const std::exception& e) {
            napi_throw_error(env,nullptr,e.what());
            return nullptr;
        }
    }
    static napi_value loading(void* data,node_embedding_runtime,napi_env env,napi_value,
                              napi_value require,napi_value) {
        napi_value global{},bridge{},result{};
        try {
            ok(env,napi_get_undefined(env,&result));
            ok(env,napi_get_global(env,&global));
            ok(env,napi_set_named_property(env,global,"__nativeRequire",require));
            ok(env,napi_create_function(env,"call",NAPI_AUTO_LENGTH,callHost,data,&bridge));
            ok(env,napi_set_named_property(env,global,"__hostCall",bridge));
            ok(env,napi_create_function(env,"fastItem",NAPI_AUTO_LENGTH,fastItem,data,&bridge));
            ok(env,napi_set_named_property(env,global,"__fastItem",bridge));
            ok(env,napi_create_function(env,"access",NAPI_AUTO_LENGTH,accessHost,data,&bridge));
            ok(env,napi_set_named_property(env,global,"__viewAccess",bridge));
            ok(env,napi_create_function(env,"stats",NAPI_AUTO_LENGTH,viewStats,data,&bridge));
            ok(env,napi_set_named_property(env,global,"__viewStats",bridge));
            ok(env,napi_create_function(env,"buffer",NAPI_AUTO_LENGTH,allocate,data,&bridge));
            ok(env,napi_set_named_property(env,global,"__buffer",bridge));
        } catch (...) {static_cast<Node*>(data)->loadingError=std::current_exception();}
        return result;
    }
    static Status configure(void* data,node_embedding_platform,node_embedding_runtime_config c) {
        using F=node_embedding_runtime_flags;
        auto status=node_embedding_runtime_config_set_flags(c,F::kNoGlobalSearchPaths |
            F::kNoCreateInspector | F::kNoStartDebugSignalHandler | F::kTrackUnmanagedFds);
        if(status!=Status::kOk) return status;
        return node_embedding_runtime_config_on_loading(c,loading,data,nullptr);
    }
public:
    ~Node() override {
        // Environment destruction releases its references, including invokeRef.
        if (rt) {
            node_embedding_runtime_delete(rt);
            --environments;
        }
    }
    Value load(Scope& s,const Spec& spec) {
        napi_value receiver,result;
        ok(s.env,napi_get_undefined(s.env,&receiver));
        napi_value argv[]={string(s.env,spec.alias),string(s.env,spec.module)};
        ok(s.env,napi_call_function(s.env,receiver,s.eval("__load"),2,argv,&result));
        return JsValues{s.env,needsTurn,storeRef,this,&state}.from(result);
    }
    Value open(const Spec& spec) override {
        if (rt) {
            Scope s(rt);
            return load(s,spec);
        }
        static Platform platform;
        check(node_embedding_runtime_create(platform.ptr,configure,this,&rt));
        ++environments;
        if (loadingError) std::rethrow_exception(loadingError);
        Scope s(rt);
#ifdef RUTIS_V8_STORE
        if (Pause::log()) rutis_store_monitor([](int kind) noexcept {
            if (kind) Pause::metric("@v8-kind",kind);
            Pause::native("v8-gc",kind!=0);
        });
        storeRef=rutis_store_init(s.env);
        if (!storeRef) throw std::runtime_error("cannot initialize Node backing stores");
        napi_value global,pack;
        ok(s.env,napi_get_global(s.env,&global));
        ok(s.env,napi_get_reference_value(s.env,storeRef,&pack));
        ok(s.env,napi_set_named_property(s.env,global,"__packInts",pack));
#endif
        auto init=s.eval(R"JS(
(root=>{
    const path=__nativeRequire("path");
    const Module=__nativeRequire("module");
    const {fileURLToPath}=__nativeRequire("url");
    let require=Module.createRequire(path.join(root,"__rutis__.cjs"));
    const inside=filename=>{
        const rel=path.relative(root,filename);
        return rel && rel!==".." && !rel.startsWith(".."+path.sep) && !path.isAbsolute(rel);
    };
    // Normal Node resolution walks up to ancestor node_modules. Reject a
    // transitive dependency resolved there instead of sharing a host copy.
    Module.registerHooks({resolve(specifier,context,next){
        const result=next(specifier,context);
        if(result.url.startsWith("file:") && !inside(fileURLToPath(result.url)))
            throw new Error("dependency outside package root: "+specifier);
        return result;
    }});
    // Keep only weak lookup entries. Native GC traces the external held
    // by each live proxy, including private fields and closure roots.
    const tokenKey=Symbol(), wrappers=new WeakSet(), exportsByValue=new WeakMap(), nativeIds=new WeakMap()
    const views=new Map()
    const gc=new FinalizationRegistry(id=>{
        if(!views.get(id)?.deref()) views.delete(id)
    })
    let sequence=0
    const {isProxy}=__nativeRequire("util").types
    function identity(obj) {
        if(isProxy(obj)) throw TypeError("unsupported proxy owner")
        if(!Array.isArray(obj)) {
            const proto=Object.getPrototypeOf(obj)
            if(proto!==null && proto!==Object.prototype) throw TypeError("unsupported package value")
        }
        if(!nativeIds.has(obj)) nativeIds.set(obj,++sequence)
        return nativeIds.get(obj)
    }
    function expose(value) {
        const box={}
        exportsByValue.set(box,value)
        return box
    }
    function keyOf(k,array) {
        if(typeof k!=="string") return null
        if(!array) return k
        const n=Number(k)
        return Number.isInteger(n) && n>=0 && n<0xffffffff && String(n)===k ? n : null
    }
    const valid=Atomics.load, indices=Array.from({length:1024},(_,i)=>String(i))
    function wrap(id,array,cap) {
        const invoke=(op,k=null,v=null)=>__viewAccess(cap.handle,op,k,v)
        const has=k=>{const key=keyOf(k,array);return key!==null && invoke('has',key)}
        const get=(t,k,r)=>{
            const page=cap.page
            if(page && typeof k==='string') {
                const i=k>>>0
                if(i<page.length-1 && indices[i]===k && valid(page,0)) return page[i+1]
                if(k==='length' && valid(page,0)) return page.length-1
            }
            return slow(t,k,r)
        }
        function slow(t,k,r) {
                if(k===tokenKey) return cap
                if(array && k==='length') return __fastItem(cap.handle,-1) ?? invoke('len')
                if(array && (k==='push' || k==='unshift')) return (...values)=>invoke(k,null,values)
                if(array && (k==='pop' || k==='shift')) return ()=>invoke('len')?invoke(k):undefined
                if(array && k==='splice') return ()=>{throw TypeError("unsupported live splice")}
                const key=keyOf(k,array)
                if(key!==null) {
                    if(array && key<1024) {
                        const hit=__fastItem(cap.handle,key)
                        if(hit!==undefined) return hit
                    }
                    try {return invoke('get',key)}
                    catch(e){if(e.message!=='missing graph key') throw e}
                }
                return Reflect.get(t,k,r)
        }
        const proxy=new Proxy(array?[]:{},{
            get:array ? get : slow,
            set(t,k,v) {
                if(array && k==='length') {
                    if(v!==invoke('len')) throw RangeError("cannot resize a live view using length")
                    return true
                }
                const key=keyOf(k,array)
                if(key===null) throw TypeError("invalid graph key")
                invoke('set',key,v)
                return true
            },
            has(t,k){return has(k) || Reflect.has(t,k)},
            ownKeys() {
                if(!array) return invoke('keys')
                return [...Array.from({length:invoke('len')},(_,i)=>String(i)),'length']
            },
            getOwnPropertyDescriptor(t,k) {
                if(array && k==='length') return {...Reflect.getOwnPropertyDescriptor(t,k),value:invoke('len')}
                if(has(k)) return {value:proxy[k],enumerable:true,configurable:true,writable:true}
            },
            deleteProperty(t,k) {
                if(array) throw TypeError("cannot create holes in a live array")
                if(has(k)) invoke('del',k)
                return true
            },
            defineProperty(){throw TypeError("cannot define a view descriptor")},
            preventExtensions(){return false},
            setPrototypeOf(){return false}
        })
        wrappers.add(proxy)
        views.set(id,new WeakRef(proxy))
        gc.register(proxy,id)
        return proxy
    }
    function operate(obj,op,k,v) {
        const array=Array.isArray(obj)
        if(array && op==="page") {
            const out=[]
            for(let i=k;i<Math.min(obj.length,k+1024);i++) {
                const d=Object.getOwnPropertyDescriptor(obj,i)
                if(!d || !d.enumerable || !('value' in d)) break
                const x=d.value
                if(x!==null && typeof x!=='boolean' && !Number.isFinite(x)) break
                out.push(x)
            }
            return out
        }
        if(op==="slice") {
            if(!array || typeof obj[0]!=="string") throw TypeError("expected string view")
            return obj[0].slice(k,v)
        }
        if(array && (op==='pop' || op==='shift')) return Array.prototype[op].call(obj)
        if(array && (op==='push' || op==='unshift')) return Array.prototype[op].apply(obj,v)
        if(op==="keys") return Object.keys(obj)
        if(op==="len") return array?obj.length:Object.keys(obj).length
        if(array ? !Number.isInteger(k) || k<0 || k>=0xffffffff : typeof k!=="string")
            throw TypeError('invalid graph key')
        const d=Object.getOwnPropertyDescriptor(obj,k)
        if(op==="has") return !!d && d.enumerable
        if(d && (!('value' in d) || !d.enumerable)) throw TypeError('expected enumerable data property')
        if(op==="set") {
            if(array && k>obj.length) throw RangeError('sparse array write')
            Object.defineProperty(obj,k,d?{value:v}:{value:v,writable:true,enumerable:true,configurable:true})
            return null
        }
        if(op==="insert" && array) {Array.prototype.splice.call(obj,k,0,v);return null}
        if(!d) throw 'missing graph key'
        if(op==="add") {
            if(!Number.isSafeInteger(d.value) || !Number.isSafeInteger(v) ||
                !Number.isSafeInteger(d.value+v)) throw TypeError('expected safe integers')
            const next=d.value+v
            Object.defineProperty(obj,k,{value:next})
            return next
        }
        if(op==="get") return d.value
        if(op==="del") {
            if(array) Array.prototype.splice.call(obj,k,1)
            else if(!Reflect.deleteProperty(obj,k)) throw TypeError("read-only graph key")
            return null
        }
        throw TypeError("unknown graph operation")
    }
    // Keep Python code-point indexing exact. For surrogate pairs use the
    // ordinary Unicode conversion, never expose half a character.
    const textBox=s=>/[\ud800-\udfff]/.test(s)?null:[s]
    function atomicAdd(obj,k,delta=1) {
        const cap=wrappers.has(obj) && obj[tokenKey]
        if(cap) return __viewAccess(cap.handle,'add',k,delta)
        identity(obj)
        return operate(obj,'add',k,delta)
    }
    function seed(x) {
        if(Array.isArray(x)) {
            if(x.length>1024) return
            if(globalThis.__packInts) {
                const keys=Object.keys(x)
                if(keys.length<x.length || (x.length && keys[x.length-1]!==String(x.length-1))) return
                return __packInts(x)
            }
            const out=new Int32Array(x.length)
            for(let i=0;i<x.length;i++) {
                const d=Object.getOwnPropertyDescriptor(x,i)
                if(!d || !d.enumerable || !('value' in d) ||
                    !Number.isInteger(d.value) || (d.value|0)!==d.value || Object.is(d.value,-0)) return
                out[i]=d.value
            }
            return out
        }
        const keys=Object.keys(x)
        if(keys.length>16) return
        const out=[]
        for(const k of keys) {
            const d=Object.getOwnPropertyDescriptor(x,k)
            if(k.length>96 || !d || !('value' in d)) return
            const v=d.value
            if(v!==null && typeof v!=='boolean' && !Number.isFinite(v) &&
                 !(typeof v==='string' && v.length<=96)) return
            out.push(k,v)
        }
        return out
    }
    globalThis.__views={identity,seed,operate,wrap,textBox,
        find:(id,page)=>{
            const obj=views.get(id)?.deref()
            if(obj && page) obj[tokenKey].page=page
            return obj
        },
        unwrap:obj=>wrappers.has(obj)?obj[tokenKey].handle:(exportsByValue.has(obj)?[exportsByValue.get(obj)]:undefined)}
    const call=(service,method,...args)=>__hostCall(service,method,args,false)
    const callView=(service,method,...args)=>__hostCall(service,method,args,true)
    globalThis.rutis=Object.freeze({call,atomicAdd,buffer:__buffer,callView,view:expose,viewStats:__viewStats,
        callMany:(service,method,rows)=>call(service,"__rutis_many",method,rows)});
    const modules=new Map();
    globalThis.__retire=()=>{
        modules.clear();
        for (const key of Object.keys(require.cache)) {
            if (inside(key)) delete require.cache[key];
        }
        // The synthetic parent used by createRequire also owns its children.
        require=null;
    };
    globalThis.__load=(alias,entry)=>{
        const filename=require.resolve(entry);
        if (!inside(filename))
            throw new Error("package entry outside root: "+entry);
        const mod=require(filename);
        const methods=Object.create(null);
        if(typeof mod==="function") methods.default=mod;
        for (const k of Object.keys(mod)) {
            if(!k.startsWith("_") && typeof mod[k]==="function") methods[k]=mod[k];
        }
        modules.set(alias,{mod,methods});
        return Object.fromEntries(Object.keys(methods).map(k=>[k,"sync"]));
    };
    const many=(mod,fn,rows)=>{
        const results=[];
        const next=()=>{
            while(results.length<rows.length) {
                const v=Reflect.apply(fn,mod,rows[results.length]);
                if(v && typeof v.then==="function")
                    return Promise.resolve(v).then(x=>{results.push(x);return next()});
                results.push(v);
            }
            return results;
        };
        return next();
    };
    let pending;
    globalThis.__invoke=(alias,key,args)=>{
        const {mod,methods}=modules.get(alias);
        const value=key==="__rutis_many" ? many(mod,methods[args[0]],args[1])
                                         : Reflect.apply(methods[key],mod,args);
        if(value===undefined) throw new TypeError("unsupported package value");
        if(!value || wrappers.has(value) || typeof value.then!=="function") return value;
        globalThis.__outcome=null;
        const token=pending={};
        // Even an already resolved Promise needs a libuv turn to drain the
        // microtask queue when this environment has no other active handles.
        setImmediate(()=>{});
        Promise.resolve(value).then(
            v=>{if(token===pending) globalThis.__outcome={v}},
            e=>{if(token===pending) globalThis.__outcome={error:String(e)}});
    };
})
)JS");
        napi_value receiver,root=string(s.env,spec.root),ignored;
        ok(s.env,napi_get_undefined(s.env,&receiver));
        ok(s.env,napi_call_function(s.env,receiver,init,1,&root,&ignored));
        state.rt=rt;
        ok(s.env,napi_create_reference(s.env,s.eval("__views"),1,&state.bridge));
        ok(s.env,napi_create_reference(s.env,s.eval("__invoke"),1,&invokeRef));
        ok(s.env,napi_create_reference(s.env,s.eval("()=>{setImmediate(()=>{})}"),1,&turnRef));
        return load(s,spec);
    }
    void retire() noexcept override {
        try {
            {Scope scope(rt); scope.eval("__retire()");}
            collect();
        } catch (...) {}
    }
    // Live object proxies use N-API in both builds. BackingStore only
    // changes buffer/page transport and explicit GC support.
    bool jsHeap() const override {return true;}
    void collect() override {
#if defined(RUTIS_V8_STORE)
        {Scope scope(rt); rutis_store_collect();}
        needsTurn=true;
        drain();
#endif
    }
    Value invoke(const std::string& alias,const std::string& name,const Value& args) override {
        try {
            auto result=dispatch(alias,name,args);
            drain();
            return result;
        } catch (...) {
            drain();
            throw;
        }
    }
private:
    void drain() {
        // The last reference can be dropped by a later invocation which
        // didn't receive a new view. Run its queued N-API finalizers too.
        if (!needsTurn && !state.proxyCount) return;
        // External Buffer finalizers run on libuv even for synchronous calls.
        // Drain after closing all Node-API scopes, without caller capabilities.
        current=nullptr;
        // A new external allocation or an explicit collection needs a full
        // turn. Reused live proxies still poll libuv, without allocating a
        // dummy Immediate on every field-only synchronous call.
        bool force=needsTurn || (++turns%16==0);
        needsTurn=false;
        if (force) {
            Scope s(rt);
            napi_value fn,receiver;
            ok(s.env,napi_get_reference_value(s.env,turnRef,&fn));
            ok(s.env,napi_get_undefined(s.env,&receiver));
            ok(s.env,napi_call_function(s.env,receiver,fn,0,nullptr,nullptr));
        }
        bool active=false;
        check(node_embedding_runtime_event_loop_run_no_wait(rt,&active));
    }
    Value dispatch(const std::string& alias,const std::string& name,const Value& args) {
        {
            Scope s(rt);
            napi_value fn,receiver,v;
            ok(s.env,napi_get_reference_value(s.env,invokeRef,&fn));
            ok(s.env,napi_get_undefined(s.env,&receiver));
            JsValues values{s.env,needsTurn,storeRef,this,&state};
            napi_value argv[]={string(s.env,alias),string(s.env,name),values.to(args)};
            ok(s.env,napi_call_function(s.env,receiver,fn,3,argv,&v));
            napi_valuetype type;
            ok(s.env,napi_typeof(s.env,v,&type));
            if (type!=napi_undefined) return values.from(v,0,adaptiveReply && values.prefer(v));
        }
        for (;;) {
            if (current->cancelled()) throw std::runtime_error("package cancelled");
            bool active=false;
            check(node_embedding_runtime_event_loop_run_no_wait(rt,&active));
            Scope s(rt);
            napi_value global,outcome;
            ok(s.env,napi_get_global(s.env,&global));
            ok(s.env,napi_get_named_property(s.env,global,"__outcome",&outcome));
            napi_valuetype type;
            ok(s.env,napi_typeof(s.env,outcome,&type));
            if (type!=napi_null) {
                napi_value empty,result;
                ok(s.env,napi_get_null(s.env,&empty));
                ok(s.env,napi_set_named_property(s.env,global,"__outcome",empty));
                bool failed;
                ok(s.env,napi_has_own_property(s.env,outcome,string(s.env,"error"),&failed));
                ok(s.env,napi_get_named_property(s.env,outcome,failed ? "error" : "v",&result));
                if (failed) throw std::runtime_error(text(s.env,result));
                JsValues values{s.env,needsTurn,storeRef,this,&state};
                return values.from(result,0,adaptiveReply && values.prefer(result));
            }
            if (!active) throw std::runtime_error("unsettled package promise");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};
}
std::unique_ptr<Engine> node(){return std::make_unique<Node>();}
}
