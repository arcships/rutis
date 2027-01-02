// Compiled with the same C++ ABI as the Windows libnode distribution.
// No V8 handle or std::shared_ptr crosses the C boundary.
#include <v8-array-buffer.h>
#include <v8-context.h>
#include <v8-container.h>
#include <cmath>
#include <atomic>
#include <cstring>
#include <v8-exception.h>
#include <v8-typed-array.h>
#include <v8-function.h>
#include <v8-isolate.h>
#include <node_api.h>
#include <memory>

namespace {
using Store=std::shared_ptr<v8::BackingStore>;
thread_local Store* destination=nullptr;
struct Request {
    const int32_t* data;
    size_t count;
    Store store;
};
thread_local Request* page=nullptr;
struct Integers {
    int32_t data[1024];
    uint32_t count=0;
};
v8::Array::CallbackResult integer(uint32_t index,v8::Local<v8::Value> value,void* opaque) {
    using Result=v8::Array::CallbackResult;
    auto& block=*static_cast<Integers*>(opaque);
    if (index!=block.count || index>=1024 || !value->IsInt32()) return Result::kBreak;
    auto x=value.As<v8::Number>()->Value();
    if (x==0 && std::signbit(x)) return Result::kBreak;
    block.data[block.count++]=static_cast<int32_t>(x);
    return Result::kContinue;
}
void capture(const v8::FunctionCallbackInfo<v8::Value>& args) {
    if (!args.Length() && page) {
        const size_t n=page->count;
        auto buffer=v8::SharedArrayBuffer::New(args.GetIsolate(),(n+1)*sizeof(int32_t));
        auto* data=static_cast<int32_t*>(buffer->Data());
        data[0]=1;
        std::memcpy(data+1,page->data,n*sizeof(int32_t));
        page->store=buffer->GetBackingStore();
        args.GetReturnValue().Set(v8::Int32Array::New(buffer,0,n+1));
        return;
    }
    if (args.Length()!=1) return;
    if (!destination) {
        if (args[0]->IsProxy() || !args[0]->IsArray()) return;
        auto array=args[0].As<v8::Array>();
        auto length=array->Length();
        if (length>1024) return;
        auto* isolate=args.GetIsolate();
        Integers block;
        {
            // Shape inspection must never execute a getter. Accessors,
            // holes and unsupported scalars fall back to the normal bridge.
            v8::TryCatch caught(isolate);
            using Guard=v8::Isolate::DisallowJavascriptExecutionScope;
            Guard guard(isolate,Guard::THROW_ON_FAILURE);
            auto result=array->Iterate(isolate->GetCurrentContext(),integer,&block);
            if (result.IsNothing() || caught.HasCaught() || block.count!=length) return;
        }
        auto buffer=v8::ArrayBuffer::New(isolate,length*sizeof(int32_t));
        std::memcpy(buffer->Data(),block.data,length*sizeof(int32_t));
        args.GetReturnValue().Set(v8::Int32Array::New(buffer,0,length));
        return;
    }
    if (!args[0]->IsArrayBuffer()) return;
    auto ab=args[0].As<v8::ArrayBuffer>();
    if (ab->WasDetached() || ab->IsImmutable() || ab->IsResizableByUserJavaScript()) return;
    *destination=ab->GetBackingStore();
}
}

namespace {
thread_local void (*observe)(int) noexcept=nullptr;
}
extern "C" __declspec(dllexport) void rutis_store_monitor(void (*notify)(int) noexcept) noexcept {
    observe=notify;
    auto* isolate=v8::Isolate::GetCurrent();
    isolate->AddGCPrologueCallback([](v8::Isolate*,v8::GCType kind,v8::GCCallbackFlags) {
        if (observe) observe(static_cast<int>(kind));
    });
    isolate->AddGCEpilogueCallback([](v8::Isolate*,v8::GCType,v8::GCCallbackFlags) {
        if (observe) observe(0);
    });
}

extern "C" __declspec(dllexport) napi_ref rutis_store_init(napi_env env) noexcept {
    auto* isolate=v8::Isolate::GetCurrent();
    if (!isolate) return nullptr;
    auto ctx=isolate->GetCurrentContext();
    v8::Local<v8::Function> fn;
    if (ctx.IsEmpty() || !v8::Function::New(ctx,capture).ToLocal(&fn)) return nullptr;
    // Exchange the function through the actual context, without casting
    // opaque Node-API handles to V8 internals.
    auto global=ctx->Global();
    auto key=v8::String::NewFromUtf8Literal(isolate,"__rutisCaptureBacking");
    if (!global->Set(ctx,key,fn).FromMaybe(false)) return nullptr;
    napi_value obj,callback;
    napi_ref ref=nullptr;
    if (napi_get_global(env,&obj)==napi_ok &&
        napi_get_named_property(env,obj,"__rutisCaptureBacking",&callback)==napi_ok)
        napi_create_reference(env,callback,1,&ref);
    if (!global->Delete(ctx,key).FromMaybe(false)) return nullptr;
    return ref;
}

extern "C" __declspec(dllexport) void* rutis_store_hold(napi_env env,napi_ref ref,
        napi_value ab,void* data,size_t offset,size_t n) noexcept {
    if (destination || !n) return nullptr;
    napi_value fn,receiver;
    if (napi_get_reference_value(env,ref,&fn)!=napi_ok ||
        napi_get_undefined(env,&receiver)!=napi_ok) return nullptr;
    Store store;
    destination=&store;
    auto status=napi_call_function(env,receiver,fn,1,&ab,nullptr);
    destination=nullptr;
    if (status!=napi_ok || !store || !store->Data() ||
        offset>store->ByteLength() || n>store->ByteLength()-offset ||
        static_cast<unsigned char*>(store->Data())+offset!=data) return nullptr;
    return new(std::nothrow) Store(std::move(store));
}
// Only the producer can invalidate this page. The backing store remains
// alive until both the JS wrapper and the producer have finished with it.
extern "C" __declspec(dllexport) void* rutis_store_page(napi_env env,napi_ref ref,
        const int32_t* data,size_t count,napi_value* out) noexcept {
    napi_value fn,receiver;
    if (page || !count || count>1024 || napi_get_reference_value(env,ref,&fn)!=napi_ok ||
        napi_get_undefined(env,&receiver)!=napi_ok) return nullptr;
    Request request{data,count};
    page=&request;
    auto status=napi_call_function(env,receiver,fn,0,nullptr,out);
    page=nullptr;
    if (status!=napi_ok || !request.store) return nullptr;
    return new(std::nothrow) Store(std::move(request.store));
}
extern "C" __declspec(dllexport) void rutis_store_revoke(void* handle) noexcept {
    auto* store=static_cast<Store*>(handle);
    std::atomic_ref<int32_t>(*static_cast<int32_t*>((*store)->Data())).store(0);
    delete store;
}
extern "C" __declspec(dllexport) void rutis_store_drop(void* handle) noexcept {
    delete static_cast<Store*>(handle);
}
extern "C" __declspec(dllexport) void rutis_store_collect() noexcept {
    if (auto* isolate=v8::Isolate::GetCurrent()) {
        // Called only on an idle lane after the previous JS job completed.
        // An empty libuv turn may omit its microtask checkpoint. A WeakRef
        // probe in that job must not pin the target through the final GC.
        isolate->ClearKeptObjects();
        isolate->LowMemoryNotification();
    }
}
