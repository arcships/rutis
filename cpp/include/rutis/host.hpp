#pragma once

#include <rutis/core.hpp>
#include <rutis/channel.hpp>
#include <rutis/runtime.hpp>
#include <chrono>
#include <filesystem>

namespace rutis {
enum class Publication { publish, refuse, allow_list };
struct RuntimePolicy {
    bool per_row=false;
    // Embedding clients can request readiness of configured script runtimes
    // even before they add their first row.
    bool start_configured=false;
    // Covers process start, local authentication and hello. Zero pauses
    // indefinitely for a debugger. request_stop still interrupts that wait.
    std::chrono::milliseconds greeting=std::chrono::seconds(30);
    size_t max_message=16*1024*1024;
    Publication undeclared=Publication::publish;
    Names allow={};
    // Additional rows of the exact same module may use its running image.
    // Explicit refresh, per_row and a different adapter/base always win.
    bool share_loaded_sources=false;
    // Called once per new process after discovery. The original plan and
    // manifest probes stay untouched. Throw to reject the launch.
    std::function<void(RuntimeCommand&)> prepare_launch={};
    // Nonblocking progress for transports owned by the embedding application.
    // Also called inside nested protocol waits. Must not reenter the host.
    Cleanup poll_channels={};
};
struct RuntimeEnded : std::runtime_error { using std::runtime_error::runtime_error; };
// Embedding API for an application that adds local plugins to native services.
// All methods are called on the owner thread. poll() services runtime traffic.
namespace detail {struct TestDriver;}
class Host {
public:
    explicit Host(std::vector<Plugin> native = {}, RuntimeRegistry registry = {}, std::shared_ptr<Executor> executor = {});
    std::map<std::filesystem::path, Names> sources() const;
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;
    // No plugin resolution, network, file writes or child processes.
    static Json normalize(const std::filesystem::path& file,const RuntimeRegistry& registry = {});
    Json check(const std::filesystem::path& file,bool strict = false);
    // Memory-backed projects resolve relative paths under base. Loading and
    // editing them never writes a synthetic rutis.json to that directory.
    void load_document(Json document,const std::filesystem::path& base={});
    Json check_document(Json document,const std::filesystem::path& base={});
    Json document() const;
    // Current effective rows include lower read-only layers. document() is
    // the editable file. Neither query launches or imports plugin code.
    Json composed_rows() const;
    Json row_descriptions() const;
    void reconcile_rows(Json rows,bool persist=false);
    void reconcile_layers(Json layers,std::string editable={});
    void register_service(const std::string& name,Service service);
    void unregister_service(const std::string& name);
    // An npm default also receives unprefixed module names. Explicit prefixes still win.
    void local_runtime(std::string name, bool npm_default=false);
    // Load immutable row layers below an editable rutis.json. Relative
    // module paths resolve against the editable project's directory.
    void load_layers(const std::vector<std::filesystem::path>& layers,
                     const std::filesystem::path& editable);
    // Zero means no implicit deadline on application calls.
    void set_call_timeout(std::chrono::milliseconds limit);
    void local_service(std::string name);
    // Configure before loading. Applies to process adapters, not trusted
    // in-process code. Remote service imports have a separate policy.
    void set_runtime_policy(RuntimePolicy policy);
    void set_import_policy(Publication mode,Names names={});
    // Reserve a route before loading a project with <route>:<entry> rows.
    // The embedding application authenticates its peer before opening it.
    void channel_route(std::string route);
    // Owner thread only. Retain the listen/channel route, reject this peer
    // for the remainder of the current host session (including pending hellos).
    void revoke_peer(const std::string& route,const std::string& endpoint);
    std::shared_ptr<Channel> open_channel(const std::string& route,size_t max_message = 0);
    // Values are scoped to this copy. Inner groups can shadow inherited values.
    void create_instance(std::string group, std::string id, std::string parent = {},
                         Json with = Json::object());
    struct Evaluation { std::string row; Json scope, with; };
    using Evaluator = std::function<Json(const std::string&,const Evaluation&)>;
    void set_evaluator(Evaluator evaluator);
    void close_instance(const std::string& id);
    Json call_instance(const std::string& id, const std::string& service,
                       const std::string& method, const Json& args = Json::array());
    using Next = std::function<Json()>;
    using Handler = std::function<Json(const Json&, const Next&)>;
    uint64_t on(std::string name, Handler handler, bool prepend = false, bool global = false,
                SourceSite site = RUTIS_HERE);
    void off(uint64_t listener);
    Json dispatch(const std::string& name, const std::string& mode,
                  const Json& args = Json::array());
    // Opt in to persisting row edits from rutis/loader.
    void enable_config_edits(bool enabled);
    void load(const std::filesystem::path& file, const Names& refresh = {});
    // Called after validation, while previous generations can still be
    // restored. Throw to abort. Do not re-enter the host from this callback.
    void load_transactional(const std::filesystem::path& file, const Names& refresh,
                            Cleanup before_commit);
    // Schedule owner-thread work after the current protocol frame. A queued
    // edit never re-enters a configuration transaction or survives shutdown.
    void defer(Cleanup action);
    void poll(std::chrono::milliseconds timeout);
    Json call(const std::string& service, const std::string& method,
              const Json& args = Json::array());
    std::shared_ptr<const Core::Call> call_async(const std::string& service, const std::string& method,
                                                 const Json& args = Json::array());
    Json status() const;
    Json inspect() const;
    // A scoped callback cannot be invoked after use returns. Both actions
    // run on the owner thread. The token cannot be made from JSON.
    using Callback=std::function<Json(const Json&)>;
    Json with_callback(Callback callback,Callback use);
    Json observability_snapshot() const;
    // Host-only. Never included in status, wire events or plugin services.
    Json observability_sites() const;
    // Safe on a producer thread. Wakes cooperative native work and aborts
    // outstanding wire waits. The owner still drains shutdown().
    void request_stop();
    // Same stop operation, with explicit cleanup, timeout and forced-exit results.
    Json shutdown_report(std::chrono::milliseconds budget = std::chrono::seconds(10));
    void shutdown(std::chrono::milliseconds budget = std::chrono::seconds(10));

private:
    friend struct detail::TestDriver;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace rutis
