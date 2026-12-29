#pragma once

#include <rutis/core.hpp>
#include <rutis/runtime.hpp>
#include <chrono>
#include <filesystem>

namespace rutis {
struct RuntimeEnded : std::runtime_error { using std::runtime_error::runtime_error; };
// Embedding API for an application that adds local plugins to native services.
// All methods are called on the owner thread. poll() services runtime traffic.
class Host {
public:
    explicit Host(std::vector<Plugin> native = {}, RuntimeRegistry registry = {}, std::shared_ptr<Executor> executor = {});
    std::map<std::filesystem::path, Names> sources() const;
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;
    Json check(const std::filesystem::path& file);
    // Load immutable row layers below an editable rutis.json. Relative
    // module paths resolve against the editable project's directory.
    void load_layers(const std::vector<std::filesystem::path>& layers,
                     const std::filesystem::path& editable);
    // Zero means no implicit deadline on application calls.
    void set_call_timeout(std::chrono::milliseconds limit);
    void local_service(std::string name);
    void create_instance(std::string group, std::string id, std::string parent = {});
    void close_instance(const std::string& id);
    Json call_instance(const std::string& id, const std::string& service,
                       const std::string& method, const Json& args = Json::array());
    using Next = std::function<Json()>;
    using Handler = std::function<Json(const Json&, const Next&)>;
    uint64_t on(std::string name, Handler handler, bool prepend = false, bool global = false);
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
    void poll(std::chrono::milliseconds timeout);
    Json call(const std::string& service, const std::string& method,
              const Json& args = Json::array());
    std::shared_ptr<const Core::Call> call_async(const std::string& service, const std::string& method,
                                                 const Json& args = Json::array());
    Json status() const;
    Json inspect() const;
#ifdef RUTIS_RESIDENT
    void set_unavailable_suffix(std::function<std::string(const char*)> format);
#endif
    // Safe on a producer thread. Wakes cooperative native work and aborts
    // outstanding wire waits. The owner still drains shutdown().
    void request_stop();
    void shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace rutis
