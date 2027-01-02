#pragma once
#include <rutis/command.hpp>
#include <rutis/core.hpp>
#include <functional>
#include <map>

namespace rutis {
// Native modules and process-backed adapters use the same loader plan.
// A module's closure owns its code until its last generation is cleaned up.
struct NativeModule {
    Json schema;
    std::function<void(Context,const Json&)> apply;
    uint64_t state_version=1;
    std::string backend="native";
};
struct RuntimePlan {
    std::string entry;
    std::vector<RuntimeCommand> candidates;
    std::vector<std::filesystem::path> sources;
    std::function<NativeModule()> instantiate = {};
    // Only the candidates of one prepare pass can share a new executor.
    // Keys are local to the adapter prefix. Active generations are never reused.
    std::string execution_group = {};
    std::function<NativeModule(std::shared_ptr<Executor>&)> instantiate_grouped = {};
};
class RuntimeRegistry {
public:
    using Adapter = std::function<RuntimePlan(const std::string& entry, const Value& settings,
                                              const std::filesystem::path& base)>;
    RuntimeRegistry();
    using Validator = std::function<void(const Value& settings)>;
    void add(std::string prefix, Adapter adapter, Validator validator = {});
    void validate(const std::string& prefix,const Value& settings) const;
    bool contains(const std::string& prefix) const { return adapters_.contains(prefix); }
    const Adapter& at(const std::string& prefix) const;
    const Json& extensions() const {return extensions_;}
private:
    friend class HostBuilder;
    Json extensions_=Json::object();
    std::map<std::string, Adapter> adapters_;
    std::map<std::string, Validator> validators_;
};
} // namespace rutis
