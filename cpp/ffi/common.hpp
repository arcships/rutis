#pragma once
#include <rutis_ffi.h>
#include <rutis/host.hpp>
#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

struct RutisError {
    uint32_t code;
    std::string message,json;
};

namespace rutis::ffi {
using namespace std::chrono_literals;
using Clock=std::chrono::steady_clock;
using Delay=std::chrono::milliseconds;
struct Fault : std::runtime_error {
    uint32_t code;
    Json details;
    Fault(uint32_t code,std::string message,Json details=nullptr)
        :std::runtime_error(std::move(message)),code(code),details(std::move(details)) {}
    Json envelope() const;
};
[[noreturn]] inline void invalid(const std::string& msg) {throw Fault(RUTIS_ERR_INVALID_PARAMS,msg);}
inline std::string required(const char* value) {
    if (!value || !*value) invalid("expected a non-empty string");
    return value;
}
inline std::string bytes(const uint8_t* data,size_t n) {
    if (!n) return {};
    if (!data) invalid("missing byte buffer");
    return {reinterpret_cast<const char*>(data),n};
}
inline uint64_t number(const Json& v) {
    if (!v.is_string()) {
        if (!v.is_number_integer() || v.get<double>()<0) invalid("expected unsigned integer");
        return v.get<uint64_t>();
    }
    auto& text=v.text();
    uint64_t out=0;
    auto end=text.data()+text.size();
    auto ok=std::from_chars(text.data(),end,out);
    if (ok.ptr!=end || ok.ec!=std::errc{}) invalid("expected decimal handle");
    return out;
}
inline uint64_t option(const Json& p,const std::string& field,uint64_t fallback) {
    return p.contains(field) && !p.at(field).is_null()?number(p.at(field)):fallback;
}
inline Clock::time_point until(uint64_t timeout) {
    auto now=Clock::now();
    auto max=std::chrono::duration_cast<Delay>(Clock::time_point::max()-now).count();
    return timeout>=uint64_t(max)?Clock::time_point::max():now+Delay(timeout);
}
void problem(RutisError** err) noexcept;
template<class Result,class F> Result protect(RutisError** err,Result failure,F work) noexcept {
    if (err) *err=nullptr;
    try {return work();}
    catch (...) {problem(err);return failure;}
}
char* owned(const std::string& text);
RutisBytes owned_bytes(const std::string& data);
void copy_result(const std::string& data,uint8_t* buffer,size_t cap,size_t* length);
struct Resource {
    virtual void close() {}
    virtual bool can_drop() const {return true;}
    virtual ~Resource()=default;
};
uint64_t add(std::shared_ptr<Resource>);
bool drop(uint64_t);
std::shared_ptr<Resource> get(uint64_t);
template<class T> std::shared_ptr<T> find(uint64_t id) {
    auto item=std::dynamic_pointer_cast<T>(get(id));
    if (!item) throw Fault(RUTIS_ERR_INVALID_HANDLE,"invalid or expired handle",{{"handle",std::to_string(id)}});
    return item;
}
struct Abort : Resource {
    std::atomic_bool cancelled{false};
    void close() override {cancelled.store(true);}
};
using Token=std::shared_ptr<Abort>;
Token token(Json& params);
Json params(const char* text);
Json request(uint64_t id,const std::string& op,Json params);
Json channels(uint64_t id,const std::string& op,const Json& params);
} // namespace rutis::ffi
