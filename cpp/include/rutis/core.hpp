#pragma once

#include <rutis/value.hpp>
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace rutis {
using Cleanup = std::function<void()>;
// submit must enqueue exactly once, never run inline on the graph owner.
struct Executor {
    virtual ~Executor() = default;
    virtual void submit(Cleanup) = 0;
};
using EventNext = std::function<Json()>;
using EventRoute = std::function<Json(const Json&,const EventNext&)>;
using EventHandler = std::function<Json(const Json&)>;
#ifdef RUTIS_FTLC_EXTENDED
// For opaque, thread-independent synchronous library calls. Arguments stay
// live until completion. A call outside a managed job runs on its caller.
void blocking(Cleanup work);
#endif
using Invoke = std::function<Json(const std::string&, const Json&)>;

// Owner-thread completion used by in-process protocol adapters.
struct AsyncSink {
    std::function<bool()> cancelled;
    std::function<void(Json,std::exception_ptr)> finish;
};
struct Service {
    Json methods;
    Invoke invoke;
    std::function<void(const std::string&,const Json&,AsyncSink)> start = {};
};

enum class State { waiting, starting, running, stopping, failed, disposed };
struct Diagnostic {
    State state = State::waiting;
    Names missing;
    std::string error;
    uint64_t generation = 0;
};

// Copies share one result. A released record holds no callback or plugin.
class Disposer {
    struct Record;
    std::shared_ptr<Record> record_;
    friend class Context;
    explicit Disposer(Cleanup cleanup);
public:
    Disposer() = default;
    void dispose() const;
};
class Cancellation {
    std::shared_ptr<std::atomic_bool> flag_;
    friend class Context;
    explicit Cancellation(std::shared_ptr<std::atomic_bool> flag) : flag_(flag) {}
public:
    bool cancelled() const { return flag_->load(); }
};
class Core;
class Context {
public:
    std::string id() const;
    Disposer effect(Cleanup cleanup) const;
    Disposer timeout(std::chrono::milliseconds delay, Cleanup callback) const;
    Disposer interval(std::chrono::milliseconds period, Cleanup callback) const;
    Cancellation cancellation() const;
    bool cancelled() const;
    void on(const std::string& name, EventHandler handler) const;
    void on_route(const std::string& name, EventRoute handler) const;
    Json dispatch(const std::string& name, const std::string& mode, const Json& args) const;
    Json snapshot() const;
    void save(Json state) const;
    uint64_t previous_version() const;
    void provide(std::string name, Service service) const;
    void withdraw(const std::string& name) const;
    bool active() const;
    bool has(const std::string& name) const;
    Json methods(const std::string& name) const;
    Json call(const std::string& name, const std::string& method,
              const Json& args = Json::array()) const;

private:
    friend class Core;
    struct Lifetime;
    Disposer timer(std::chrono::milliseconds delay, Cleanup callback, bool repeat) const;
    explicit Context(const std::shared_ptr<Lifetime>& life);
    std::weak_ptr<Lifetime> life_;
    std::shared_ptr<Lifetime> lock() const;
};

// revision identifies the implementation. Changing it replaces the row even
// when the desired configuration is the same. Context is safe to keep by value.
struct Plugin {
    std::string id;
    std::string revision;
    Names inject;
    std::function<void(Context, const Json&)> apply;
    Json config = Json::object();
    Names optional;
    std::map<std::string, std::string> isolate;
    // null is a legacy, dynamically announcing native plugin. An object
    // declares service names and their method shapes before apply runs.
    Json provides = nullptr;
    bool announces = false;
    std::function<void(const Json&)> validate_config = {};
    // Notifications are serialized with this generation.
    std::function<void(const Diagnostic&)> observe = {};
    // Reserved for Host adapters that own the wire dispatcher on the loop.
    bool host_adapter = false;
    // Only transactional replacements of the same module family inherit state.
    std::string state_family = {};
    uint64_t state_version = 0;
#ifdef RUTIS_FTLC_FIBERS
    // Approximate duty cycle of CPU-bound slices on one lane. Zero is unlimited.
    unsigned native_cpu_percent = 0;
#ifndef RUTIS_FTLC_AUTO
    // Opt in only for continuations independent of arbitrary thread-local state.
    bool native_migratable = false;
#endif
#endif
};

// One owner drives the graph. Each native generation has a serial work
// queue. Only the request methods below may be called from producer threads.
class Core {
public:
    explicit Core(std::shared_ptr<Executor> executor = {});
    ~Core();
    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;

    // Short compatibility barriers can return with native work pending.
    // Use reconcile_async and poll for an event loop that never waits for it.
    void reconcile(std::vector<Plugin> desired);
    void reconcile_async(std::vector<Plugin> desired);
    // One nonblocking owner turn, including completions, timers and requests.
    void poll();
    bool pending() const;
    // Keep old instances alive until the candidate and the commit hook succeed.
    void reconcile_transactional(std::vector<Plugin> desired, Cleanup before_commit = {});
    struct Completion {
        std::atomic_bool done{false};
        std::string error;
    };
    // Only inspect value/error or call get() after done.load().
    struct Call {
        std::atomic_bool done{false};
        Json value;
        std::string error;
        std::exception_ptr exception;
        Json get() const;
    };
    std::shared_ptr<const Call> call_async(const std::string& service, const std::string& method,
                                           const Json& args = Json::array()) const;
    // These requests are safe from another thread. Read results after done.load().
    // Dispose callers join one operation, including its cleanup failures.
    std::shared_ptr<const Completion> dispose(std::string id);
    void request_stop();
    // The loop owns the operation independently of the observer.
    std::shared_ptr<const Completion> restart(std::string id);
    std::shared_ptr<const Completion> update(std::string id, Json config);
    void settle();
    // Cumulative number of rows dequeued, for monitoring scheduling work.
    uint64_t rows_checked() const;
    void retry(const std::string& id);
    void fail(const std::string& id, std::string message);
#ifdef RUTIS_RESIDENT
    void set_unavailable_suffix(std::function<std::string(const char*)> format);
#endif
    void shutdown();
    Json call(const std::string& service, const std::string& method,
              const Json& args = Json::array()) const;
    Json call_scoped(const std::string& name, const std::string& label,
                     const std::string& method, const Json& args) const;
    Json inspect() const;
    std::map<std::string, Diagnostic> diagnostics() const;
    std::map<std::string, std::string> providers() const;
    // A remote method grant is bound to one provider generation.
    struct Publication { std::string owner; uint64_t generation; Json methods; };
    std::map<std::string,Publication> publications() const;
    Json call_generation(const std::string&,uint64_t,const std::string&,const Json&) const;
    std::vector<std::string> take_errors();

private:
    friend class Context;
    friend class Host;
    void load_initial(std::vector<Plugin> desired, Cleanup before_commit);
    void wait_for_work(std::chrono::milliseconds timeout);
    using Subscribe = std::function<Cleanup(Context,const std::string&,EventRoute)>;
    using Dispatch = std::function<Json(const std::string&,const std::string&,const Json&)>;
    void set_events(Subscribe, Dispatch);
    void set_native_pump(Cleanup fn);
    void set_native_timeout(std::chrono::milliseconds timeout);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace rutis
