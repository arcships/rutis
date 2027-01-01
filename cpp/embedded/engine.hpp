#pragma once
#include <rutis/embedded.hpp>
#include "paths.hpp"
#include "shared_bytes.hpp"
#include "native.hpp"
#include "live.hpp"
#include <thread>
#include <unordered_set>

namespace rutis::embedded {
struct Engine;
enum class Transfer { Automatic, Copy, View };
struct Spec {
    std::string alias, root, module;
    Transfer transfer=Transfer::Automatic;
};
struct Engine {
    const std::thread::id owner=std::this_thread::get_id();
    virtual ~Engine() = default;
    virtual Value open(const Spec&) = 0;
    virtual Value invoke(const std::string& alias, const std::string& method, const Value& args) = 0;
    // A foreign view can outlive a service generation. Reclaim VM resources
    // on this engine's thread, even if another VM runs the finalizer.
    std::function<std::shared_ptr<void>(Cleanup)> retain;
    std::weak_ptr<detail::BufferOrigin> origin;
    std::weak_ptr<detail::BufferConsumer> consumer;
    Cleanup flush;
    detail::WaitPort* port{};
    std::function<Value(std::function<Value()>)> access;
    virtual bool pythonHeap() const {return false;}
    virtual bool jsHeap() const {return false;}
    Transfer transfer=Transfer::Automatic;
    bool adaptiveReply=false;
    std::map<std::string,std::weak_ptr<Executor>> peers;
    Transfer policy(const std::string&,const std::string&,bool);
    mutable std::atomic_uint64_t waiting=0;
    uint64_t invocation=0;
    unsigned long long externalStrings=0, copiedStrings=0;
    virtual void retire() noexcept {}
    virtual void collect() {}
    bool shared=false;
    // Only set during a service invocation on the engine's own thread.
    const Context* current = nullptr;
    Value call(const std::string& service,const std::string& method,const Value& args) const;
};
using Factory = std::unique_ptr<Engine>(*)();
void initialize_python();
std::unique_ptr<Engine> python();
std::unique_ptr<Engine> node();
} // namespace rutis::embedded
