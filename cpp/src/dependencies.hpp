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
// A declared provider or explicit isolate is a boundary. An undeclared
// name may first appear in a descendant after its parent has started.
inline std::string instance_label(const Json& scope) {
    return "\3"+scope.at("id").text();
}
inline std::string publication_key(const Plugin& spec,const std::string& name) {
    if (spec.scope.empty() || spec.isolate.contains(name)) return key(spec,name);
    return name+'\0'+instance_label(spec.scope.at(spec.scope.size()-1));
}
inline std::vector<std::string> binding_keys(const Plugin& spec,const std::string& name) {
    std::vector<std::string> result;
    auto selected=spec.isolate.find(name);
    if (selected==spec.isolate.end() || selected->second.starts_with('\3')) {
        for (auto n=spec.scope.size();n>0;--n) {
            auto label=instance_label(spec.scope.at(n-1));
            if (selected!=spec.isolate.end() && selected->second==label) break;
            result.push_back(name+'\0'+label);
        }
    }
    result.push_back(key(spec,name));
    return result;
}
void validate(const Plugin& spec);
void validate_methods(const Json& methods);

// The static planner feeds declarations into this index. The live scheduler
// feeds service publications into the same reverse edges.
class Dependencies {
    std::map<std::string, Names> users_;
    bool live_;
    template<class F> void visit(const Plugin& p,F action) {
        for (auto& name : p.inject) {
            if (live_ && !p.scope.empty()) {
                for (auto& k : binding_keys(p,name)) action(k);
            } else action(key(p,name));
        }
    }
public:
    explicit Dependencies(bool live=false):live_(live){}
    void attach(const Plugin& p) {
        visit(p,[&](const auto& name){users_[name].insert(p.id);});
    }
    void detach(const Plugin& p) {
        visit(p,[&](const auto& name) {
            auto it = users_.find(name);
            if (it == users_.end()) return;
            it->second.erase(p.id);
            if (it->second.empty()) users_.erase(it);
        });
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
