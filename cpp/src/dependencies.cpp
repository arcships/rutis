#include "dependencies.hpp"
#include <deque>

namespace rutis::detail {
void validate_methods(const Json& methods) {
    if (!methods.is_object()) throw std::invalid_argument("expected service methods");
    for (auto& [method, kind] : methods.items()) {
        valid(method);
        if (kind != "sync" && kind != "async") throw std::invalid_argument("invalid method kind");
    }
}
void validate(const Plugin& p) {
    valid(p.id);
#ifdef RUTIS_FTLC_FIBERS
    if (p.native_cpu_percent>100) throw std::invalid_argument("invalid native CPU percentage");
#endif
    if (!p.apply) throw std::invalid_argument("no apply for " + p.id);
    for (auto& [name,label] : p.isolate) { valid(name); valid(label); }
    for (auto& name : p.inject) valid(name);
    for (auto& name : p.optional) valid(name);
    if (p.host_adapter && p.validate_config) p.validate_config(p.config);
    if (p.provides.is_null()) return;
    if (!p.provides.is_object()) throw std::invalid_argument("expected service declarations for " + p.id);
    for (auto& [name, methods] : p.provides.items()) {
        valid(name);
        validate_methods(methods);
        if (p.inject.contains(name)) throw std::invalid_argument("row imports its own export: " + name);
    }
}

std::map<std::string, Diagnosis> analyze(const std::vector<Plugin>& plugins) {
    Dependencies edges;
    std::map<std::string, const Plugin*> by_id;
    std::map<std::string, std::string> owners;
    std::map<std::string, size_t> pending;
    std::deque<const Plugin*> ready;
    for (auto& p : plugins) {
        validate(p);
        if (!by_id.emplace(p.id,&p).second) throw std::invalid_argument("duplicate row: " + p.id);
        edges.attach(p);
        pending[p.id] = p.inject.size();
        if (p.inject.empty()) ready.push_back(&p);
        for (auto& [name, methods] : p.provides.items()) {
            auto [it,ok] = owners.emplace(key(p,name),p.id);
            if (!ok) throw std::runtime_error(p.id + ": " + name + " is already provided by " + it->second);
        }
    }
    std::vector<const Plugin*> dynamic;
    while (!ready.empty()) {
        auto p = ready.front();
        ready.pop_front();
        if (p->provides.is_null() || p->announces) dynamic.push_back(p);
        for (auto& [name, methods] : p->provides.items())
            for (auto& id : edges.users(key(*p,name)))
                if (--pending.at(id) == 0) ready.push_back(by_id.at(id));
    }
    std::map<std::string, Diagnosis> result;
    for (auto& p : plugins) {
        auto& diag = result[p.id];
        for (auto& name : p.inject) {
            auto k = key(p,name);
            if (auto it=owners.find(k); it!=owners.end()) {
                if (pending.at(it->second)) diag.blocked.insert(it->second);
                continue;
            }
            bool possible = false;
            for (auto* source : dynamic)
                if (key(*source,name)==k) { possible=true; break; }
            (possible ? diag.dynamic : diag.missing).insert(name);
        }
    }
    return result;
}
} // namespace rutis::detail
