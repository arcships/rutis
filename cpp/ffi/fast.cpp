#include "application.hpp"
#include "session.hpp"

namespace rutis::ffi {
namespace {
struct Result {
    RutisBytes data{};
    ~Result(){rutis_bytes_free(data);}
    std::string take() const {
        if (data.len>data.cap || (data.len && !data.ptr)) throw Fault(3004,"invalid callback result buffer");
        return bytes(data.ptr,data.len);
    }
};
std::string payload(const Json& args) {
    if (args.empty()) return {};
    if (args.size()!=1) return args.dump();
    auto& arg=args.at(0);
    if (arg.type_tag()=="bytes") return message_bytes(arg.payload().text(),256ull*1024*1024);
    return arg.dump();
}
Json binary(const std::string& data) {return Json::typed("bytes",message_base64(data));}
const uint8_t* ptr(const std::string& data) {return reinterpret_cast<const uint8_t*>(data.data());}
Json method_value(const std::string& data,const Json& args) {
    if (args.size()==1 && args.at(0).type_tag()=="bytes") return binary(data);
    try { (void)Json(data).dump(); return data; }
    catch (...) {return binary(data);}
}
void listen(Application& app,const std::string& name,RutisFastEventCb cb,void* user,uint64_t& id) {
    if (!cb) invalid("null event callback");
    id=app.host->on(name,[&app,cb,user](const Json& args,auto&) -> Json {
        auto input=payload(args);
        Result out;
        int32_t rc=-1;
        app.callback([&]{rc=cb(ptr(input),input.size(),user,&out.data);});
        if (rc==RUTIS_FAST_NO_RESULT) return nullptr;
        if (rc!=RUTIS_FAST_OK) throw Fault(3004,"fast event callback failed");
        return binary(out.take());
    });
    app.events.emplace(id,name);
}
std::string service_call(Application& app,const std::string& name,const std::string& method,const std::string& data) {
    auto it=app.services.find(name);
    if (it!=app.services.end()) {
        auto binding=*it->second;
        return app.fast_service(binding,method,data);
    }
    if (!app.host->status().at("services").contains(name)) throw Fault(3001,"service "+name+" is not available");
    Json args=Json::array();
    if (!data.empty()) {
        try {args=Json::parse(data);} catch (const std::exception& e) {invalid(e.what());}
        if (!args.is_array()) invalid("expected a JSON array for a plugin call");
    }
    return app.call(name,method,args,{}).dump();
}
}
std::string Application::fast_service(const FastMethod& entry,const std::string& method,const std::string& data) {
    if (!entry.methods.empty() && !entry.methods.contains(method)) throw Fault(3002,"no method "+method);
    Result result;
    int32_t rc=-1;
    callback([&]{rc=entry.callback(method.data(),method.size(),ptr(data),data.size(),entry.data,&result.data);});
    if (rc!=RUTIS_FAST_OK) throw Fault(3004,"fast service returned error status "+std::to_string(rc));
    return result.take();
}
} // namespace rutis::ffi

using namespace rutis;
using namespace rutis::ffi;
extern "C" {
uint64_t rutis_fast_on_sync(uint64_t host,const char* event,RutisFastEventCb cb,void* user,RutisError** err) {
    return protect(err,uint64_t(0),[&]{
        uint64_t listener=0;
        find<Application>(host)->run([&](Application& app)->Json {
            listen(app,required(event),cb,user,listener);return nullptr;
        },true);
        return listener;
    });
}
int32_t rutis_fast_off(uint64_t host,uint64_t id,RutisError** err) {
    return protect(err,-1,[&]{
        find<Application>(host)->run([&](Application& app)->Json {
            if (!app.events.erase(id)) invalid("unknown listener");
            app.host->off(id);
            return nullptr;
        },true);
        return 0;
    });
}
int32_t rutis_fast_bail_into(uint64_t host,const char* event,const uint8_t* data,size_t size,uint8_t* out,
                              size_t cap,size_t* n,RutisError** err) {
    return protect(err,-1,[&]{
        if (!n || (!out && cap)) invalid("invalid output buffer");
        *n=0;
        auto value=find<Application>(host)->run([&](Application& app){
            return app.host->dispatch(required(event),"bail",Json::array({binary(bytes(data,size))}));
        },true);
        if (value.is_null()) return RUTIS_FAST_NO_RESULT;
        auto buffer=payload(Json::array({value}));
        copy_result(buffer,out,cap,n);
        return 0;
    });
}
int32_t rutis_fast_emit(uint64_t host,const char* event,const uint8_t* data,size_t size,RutisError** err) {
    return protect(err,-1,[&]{
        find<Application>(host)->run([&](Application& app){
            return app.host->dispatch(required(event),"emit",Json::array({binary(bytes(data,size))}));
        },true);
        return 0;
    });
}
int32_t rutis_fast_service_register(uint64_t host,const char* name,RutisFastServiceCb cb,void* user,RutisError** err) {
    return rutis_fast_service_register_methods(host,name,nullptr,cb,user,err);
}
int32_t rutis_fast_service_register_methods(uint64_t host,const char* service,const char* methods,
                                           RutisFastServiceCb cb,void* user,RutisError** err) {
    return protect(err,-1,[&]{
        if (!cb) invalid("null service callback");
        auto name=required(service);
        FastMethod entry{cb,user,{}};
        if (methods && *methods) {
            try {entry.methods=Json::parse(methods).get<Names>();}
            catch(const std::exception& e) {invalid(e.what());}
        }
        find<Application>(host)->run([&](Application& app)->Json {
            auto& slot=app.services[name];
            if (slot && slot->methods==entry.methods) {
                *slot=std::move(entry);
                return nullptr;
            }
            auto install=[&](std::shared_ptr<FastMethod> target) {
                Json methods=Json::object();
                for (auto& method : target->methods) methods[method]="sync";
                std::weak_ptr<FastMethod> binding=target;
                app.host->register_service(name,{methods,[&app,binding](auto& method,auto& args){
                    auto current=binding.lock();
                    if (!current) throw Fault(3001,"host service expired");
                    auto copy=*current;
                    return method_value(app.fast_service(copy,method,payload(args)),args);
                },{},{},target->methods.empty()});
            };
            auto previous=slot;
            auto next=std::make_shared<FastMethod>(std::move(entry));
            if (previous) app.host->unregister_service(name);
            slot=next;
            try {install(next);}
            catch (...) {
                if (previous) {slot=previous; install(previous);}
                else app.services.erase(name);
                throw;
            }
            return nullptr;
        });
        return 0;
    });
}
int32_t rutis_fast_service_unregister(uint64_t host,const char* service,RutisError** err) {
    return protect(err,-1,[&]{
        auto name=required(service);
        find<Application>(host)->run([&](Application& app)->Json {
            if (!app.services.contains(name)) throw Fault(3001,"unknown host service");
            app.host->unregister_service(name);
            app.services.erase(name);
            return nullptr;
        });
        return 0;
    });
}
int32_t rutis_fast_service_call_into(uint64_t host,const char* service,const char* method,const uint8_t* data,
                                      size_t size,uint8_t* out,size_t cap,size_t* n,RutisError** err) {
    return protect(err,-1,[&]{
        if (!n || (!out && cap)) invalid("invalid output buffer");
        *n=0;
        auto name=required(service);
        std::string value;
        find<Application>(host)->run([&](Application& app)->Json {
            value=service_call(app,name,required(method),bytes(data,size));
            return nullptr;
        },false);
        copy_result(value,out,cap,n);
        return 0;
    });
}
}
