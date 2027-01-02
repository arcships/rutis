#pragma once

#include <rutis/value.hpp>
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <set>
#ifndef __ftl_windows__
#include <source_location>
#endif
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
struct ListenerOptions {
    bool prepend=false;
    bool global=false;
    // A listener that may suspend cannot participate in a synchronous bail.
    bool async_only=false;
    // A synchronous-only callback must not suspend to drive a waterfall.
    bool sync_only=false;
    // Match any event beginning with this name, in the same ordered snapshot.
    bool prefix=false;
};
using EventRoute = std::function<Json(const Json&,const EventNext&)>;
using EventHandler = std::function<Json(const Json&)>;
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
    // Optional thread-affine native call target. Core still owns admission,
    // serialization, wait-cycle checks, cancellation and completion.
    std::shared_ptr<Executor> executor = {};
    // Local FFI callbacks registered without a method list dispatch by name.
    bool dynamic=false;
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
// Metadata is created from the admitted generation, never from call arguments.
// A network peer authenticates a connection, not the plugin behind that peer.
struct Caller {
    std::string owner,row,plugin,endpoint;
    Json scope=Json::array();
    uint64_t generation=0;
    bool cleanup=false;
    std::function<bool()> active;
    std::function<Disposer(Cleanup)> effect;
};
class Cancellation {
    std::shared_ptr<std::atomic_bool> flag_, call_;
    friend class Context;
    Cancellation(std::shared_ptr<std::atomic_bool> flag,std::shared_ptr<std::atomic_bool> call) : flag_(flag),call_(call) {}
public:
    bool cancelled() const { return flag_->load() || (call_ && call_->load()); }
};
class Core;
namespace detail {struct ServiceProbe; class Recorder;}
// Captured at a native listener registration. The root retains locations
// only with explicit source_map opt-in. Zero means unavailable.
struct SourceSite {
    const char* file=nullptr;
    unsigned line=0,column=0;
#ifndef __ftl_windows__
    constexpr SourceSite() = default;
    constexpr SourceSite(const char* path,unsigned row,unsigned col) : file(path),line(row),column(col) {}
    constexpr SourceSite(std::source_location loc) : file(loc.file_name()),line(loc.line()),column(loc.column()) {}
#endif
};
#ifdef __ftl_windows__
#define RUTIS_HERE ::rutis::SourceSite{__builtin_FILE(),__builtin_LINE(),0}
#else
#define RUTIS_HERE ::std::source_location::current()
#endif
class Context {
public:
    std::string id() const;
    // Non-null only during an invocation originating at a plugin or peer.
    static std::shared_ptr<const Caller> caller();
    Disposer effect(Cleanup cleanup,SourceSite site=RUTIS_HERE) const;
    Disposer timeout(std::chrono::milliseconds delay, Cleanup callback) const;
    Disposer interval(std::chrono::milliseconds period, Cleanup callback) const;
    Cancellation cancellation() const;
    bool cancelled() const;
    void on(const std::string& name, EventHandler handler,SourceSite site=RUTIS_HERE) const;
    void on_route(const std::string& name, EventRoute handler,SourceSite site=RUTIS_HERE) const;
    void listen(const std::string& name, EventRoute handler,ListenerOptions options,
                SourceSite site=RUTIS_HERE) const;
    Json dispatch(const std::string& name, const std::string& mode, const Json& args) const;
    Json snapshot() const;
    void save(Json state) const;
    uint64_t previous_version() const;
    void provide(std::string name, Service service) const;
    void withdraw(const std::string& name) const;
    bool active() const;
    bool has(const std::string& name) const;
    Json methods(const std::string& name) const;
    // Strict dependency read. A rejected declaration waits for a new publication.
    Json require(const std::string& name, const std::function<bool(const Json&)>& check = {}) const;
    Json call(const std::string& name, const std::string& method,
              const Json& args = Json::array()) const;

private:
    friend class Core;
    friend struct detail::ServiceProbe;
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
    std::string definition={},plugin_name={};
    Json scope=Json::array();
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
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
        std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
        std::atomic_bool entered{false};
        Json value;
        std::shared_ptr<const Caller> caller;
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
    void shutdown(std::chrono::milliseconds budget = std::chrono::seconds(10));
    // Zero leaves application calls unlimited. It does not disable shutdown.
    void set_call_timeout(std::chrono::milliseconds limit);
    Json call(const std::string& service, const std::string& method,
              const Json& args = Json::array()) const;
    Json call_scoped(const std::string& name, const std::string& label,
                     const std::string& method, const Json& args) const;
    Json inspect() const;
    Json resources() const;
    std::map<std::string, Diagnostic> diagnostics() const;
    std::map<std::string, std::string> providers() const;
    // A remote method grant is bound to one provider generation.
    struct Publication { std::string owner; uint64_t generation; Json methods; };
    std::map<std::string,Publication> publications(bool scoped=false) const;
    uint64_t publication_epoch() const;
    Json call_generation(const std::string&,uint64_t,const std::string&,const Json&,
                         std::shared_ptr<const Caller> peer={}) const;
    std::vector<std::string> take_errors();

private:
    friend class Context;
    friend class Host;
    std::shared_ptr<const Call> start_bound(Context,const std::string& owner,const std::string& name,
                                            const std::string& method,const Json& args) const;
    bool has_scoped(const std::string&,const std::string&) const;
    void load_initial(std::vector<Plugin> desired, Cleanup before_commit);
    void wait_for_work(std::chrono::milliseconds timeout);
    void instrument(std::shared_ptr<detail::Recorder>);
    using Subscribe = std::function<Cleanup(Context,const std::string&,EventRoute,ListenerOptions,SourceSite)>;
    using Dispatch = std::function<Json(const std::string&,const std::string&,const Json&)>;
    using Observe = std::function<void(const std::string&,const Diagnostic&)>;
    void set_events(Subscribe, Dispatch, Observe);
    void set_native_pump(Cleanup fn);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace rutis
