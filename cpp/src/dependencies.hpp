#pragma once
#include <rutis/core.hpp>

namespace rutis::detail {
inline void valid(const std::string& name) {
    if (name.empty() || name.find('\0') != std::string::npos)
        throw std::invalid_argument("empty name or embedded NUL");
}
inline std::string scoped(const std::string& name, const std::map<std::string,std::string>& labels) {
    auto it = labels.find(name);
    return it == labels.end() ? name : name + '\0' + it->second;
}
inline std::string key(const Plugin& spec, const std::string& name) {
    return scoped(name, spec.isolate);
}
void validate(const Plugin& spec);
void validate_methods(const Json& methods);

// The static planner feeds declarations into this index. The live scheduler
// feeds service publications into the same reverse edges.
class Dependencies {
    std::map<std::string, Names> users_;
public:
    void attach(const Plugin& p) {
        for (auto& name : p.inject) users_[key(p,name)].insert(p.id);
    }
    void detach(const Plugin& p) {
        for (auto& name : p.inject) {
            auto it = users_.find(key(p,name));
            if (it == users_.end()) continue;
            it->second.erase(p.id);
            if (it->second.empty()) users_.erase(it);
        }
    }
    const Names& users(const std::string& service) const {
        static const Names empty;
        auto it = users_.find(service);
        return it == users_.end() ? empty : it->second;
    }
};
struct Diagnosis {
    Names missing, blocked, dynamic;
};
std::map<std::string, Diagnosis> analyze(const std::vector<Plugin>& plugins);
} // namespace rutis::detail
