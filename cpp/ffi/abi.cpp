#include "common.hpp"
#include <cstdlib>

namespace rutis::ffi {
namespace {
constexpr const char* manifest=
#include "manifest.inc"
;
struct Registry {
    std::mutex mutex;
    std::map<uint64_t,std::shared_ptr<Resource>> entries;
    uint64_t sequence=0;
    ~Registry() {
        for (auto& [id,item] : entries) {try {item->close();} catch (...) {}}
    }
};
Registry& registry() {
#ifdef _WIN32
    // DLL_PROCESS_DETACH holds the loader lock and the OS may already have
    // terminated the other threads. Joining one here can deadlock ExitProcess.
    // Normal handle.drop joins the owner before the library can be unloaded.
    struct Table {
        std::unique_ptr<Registry> data=std::make_unique<Registry>();
        ~Table() {if (!data->entries.empty()) (void)data.release();}
    };
    static Table table;
    return *table.data;
#else
    static Registry r;
    return r;
#endif
}
}
uint64_t add(std::shared_ptr<Resource> value) {
    auto& r=registry();
    std::lock_guard lock(r.mutex);
    if (r.entries.size()>=65536 || r.sequence==UINT64_MAX)
        throw Fault(RUTIS_ERR_INTERNAL_ERROR,"handle limit reached");
    r.entries.emplace(++r.sequence,std::move(value));
    return r.sequence;
}
std::shared_ptr<Resource> get(uint64_t key) {
    auto& r=registry();
    std::lock_guard lock(r.mutex);
    auto it=r.entries.find(key);
    return it==r.entries.end()?nullptr:it->second;
}
bool drop(uint64_t key) {
    std::shared_ptr<Resource> resource;
    {
        auto& r=registry();
        std::lock_guard lock(r.mutex);
        auto it=r.entries.find(key);
        if (it==r.entries.end()) return false;
        if (!it->second->can_drop()) throw Fault(3005,"cannot drop host inside its callback");
        resource=std::move(it->second);
        r.entries.erase(it);
    }
    resource->close();
    return true;
}
Json Fault::envelope() const {
    const char* name="internal_error";
    switch (code) {
    case 1001:name="invalid_op";break;
    case 1002:name="invalid_params";break;
    case 1003:name="invalid_handle";break;
    case 1004:name="mode_mismatch";break;
    case 1005:name="aborted";break;
    case 2001:name="config_invalid";break;
    case 2002:name="host_start_failed";break;
    case 2003:name="reconcile_failed";break;
    case 2004:name="edit_failed";break;
    case 2005:name="reload_refused";break;
    case 2006:name="shutdown_timeout";break;
    case 2007:name="host_closed";break;
    case 3001:name="service_not_found";break;
    case 3002:name="no_method";break;
    case 3003:name="bad_argument";break;
    case 3004:name="remote_thrown";break;
    case 3005:name="reentrant_call";break;
    case 3006:name="buffer_too_small";break;
    case 4001:name="channel_closed";break;
    case 4002:name="channel_rejected";break;
    case 4003:name="handshake_failed";break;
    case 4004:name="shm_failed";break;
    case 4005:name="recv_timeout";break;
    }
    Json result={{"code",code},{"kind",name},{"message",what()},{"retryable",code==4005 || code==3006}};
    if (!details.is_null()) result["details"]=details;
    return result;
}
void problem(RutisError** err) noexcept {
    if (!err) return;
    try {
        auto set=[&](const Fault& f){*err=new RutisError{f.code,f.what(),f.envelope().dump()};};
        try {throw;}
        catch (const Fault& f) {set(f);}
        catch (const std::invalid_argument& e) {set({1002,e.what()});}
        catch (const std::out_of_range& e) {set({1002,e.what()});}
        catch (const std::exception& e) {set({5002,e.what()});}
        catch (...) {set({5002,"internal error"});}
    } catch (...) {}
}
char* owned(const std::string& text) {
    auto data=static_cast<char*>(std::malloc(text.size()+1));
    if (!data) throw std::bad_alloc();
    std::memcpy(data,text.c_str(),text.size()+1);
    return data;
}
RutisBytes owned_bytes(const std::string& data) {
    auto out=rutis_bytes_alloc(data.size());
    if (data.size() && !out.ptr) throw std::bad_alloc();
    if (data.size()) std::memcpy(out.ptr,data.data(),data.size());
    return out;
}
void copy_result(const std::string& data,uint8_t* buffer,size_t cap,size_t* length) {
    if (!length || (cap && !buffer)) invalid("invalid result buffer");
    *length=data.size();
    if (data.size()>cap) throw Fault(3006,"buffer too small",{{"needed",data.size()},{"capacity",cap}});
    if (data.size()) std::memcpy(buffer,data.data(),data.size());
}
Json params(const char* text) {
    try {
        auto p=Json::parse(!text || !*text?"{}":text);
        if (!p.is_object()) invalid("expected an object");
        return p;
    } catch(const std::exception& e) {invalid(e.what());}
}
Token token(Json& p) {
    if (!p.contains("__abort")) return {};
    auto id=number(p.at("__abort"));
    p.erase("__abort");
    if (!id) return {};
    auto abort=find<Abort>(id);
    if (abort->cancelled) throw Fault(1005,"operation cancelled");
    return abort;
}
} // namespace rutis::ffi

using namespace rutis::ffi;
extern "C" {
uint32_t rutis_abi_version(){return RUTIS_ABI_VERSION;}
char* rutis_manifest_json() {return protect(nullptr,(char*)nullptr,[]{return owned(manifest);});}
char* rutis_call(uint64_t handle,const char* op,const char* input,RutisError** err) {
    return protect(err,(char*)nullptr,[&]{return owned(request(handle,required(op),params(input)).dump());});
}
void rutis_abort(uint64_t id) {try {find<Abort>(id)->close();} catch (...) {}}
void rutis_drop(uint64_t id) {try {drop(id);} catch (...) {}}
static void release_handle(void* value) {rutis_drop(reinterpret_cast<uintptr_t>(value));}
void (*rutis_handle_finalizer())(void*) {return release_handle;}
RutisBytes rutis_bytes_alloc(size_t n) {
    if (!n) return {};
    auto ptr=static_cast<uint8_t*>(std::malloc(n));
    return ptr ? RutisBytes{ptr,n,n} : RutisBytes{};
}
void rutis_bytes_alloc_into(size_t n,RutisBytes* out) {if (out) *out=rutis_bytes_alloc(n);}
void rutis_bytes_free(RutisBytes buf) {std::free(buf.ptr);}
void rutis_bytes_free_ptr(RutisBytes* buf) {if (buf) {rutis_bytes_free(*buf); *buf={};}}
void rutis_free_string(char* p) {std::free(p);}
uint32_t rutis_error_code(const RutisError* err) {return err?err->code:0;}
const char* rutis_error_message(const RutisError* err) {return err?err->message.c_str():nullptr;}
const char* rutis_error_json(const RutisError* err) {return err?err->json.c_str():nullptr;}
void rutis_error_free(RutisError* err) {delete err;}
}
