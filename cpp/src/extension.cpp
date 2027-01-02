#include <rutis/extension.hpp>

namespace rutis {
HostBuilder& HostBuilder::executor(std::shared_ptr<Executor> executor) {
    executor_=std::move(executor);
    return *this;
}

HostBuilder& HostBuilder::add(Extension extension) {
    auto& id=extension.name;
    if (extension.api!=extension_api)
        throw std::invalid_argument("unsupported extension API: "+id);
    if (id.empty() || extension.version.empty() ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-./")!=id.npos)
        throw std::invalid_argument("invalid extension: "+id);
    if (registry_.extensions_.contains(id)) throw std::invalid_argument("duplicate extension: "+id);
    auto next=registry_;
    Names seen,plugins,prefixes,events;
    for (auto& other : extensions_) for (auto& plugin : other.plugins) seen.insert(plugin.id);
    for (auto& plugin : extension.plugins) {
        if (!plugin.apply || plugin.host_adapter || plugin.id.empty() || plugin.id.front()=='\1')
            throw std::invalid_argument("invalid extension plugin: "+plugin.id);
        if (!seen.insert(plugin.id).second) throw std::invalid_argument("duplicate extension plugin: "+plugin.id);
        plugins.insert(plugin.id);
    }
    for (auto& service : extension.local_services)
        if (service.empty()) throw std::invalid_argument("empty local service: "+id);
    for (auto& listener : extension.listeners) {
        if (!listener.handler || listener.event.empty() || listener.event.starts_with("internal/"))
            throw std::invalid_argument("invalid extension listener: "+id);
        events.insert(listener.event);
    }
    for (auto& [prefix,adapter] : extension.runtimes) {
        next.add(prefix,adapter);
        prefixes.insert(prefix);
    }
    next.extensions_[id]={{"api",extension.api},{"version",extension.version},
                          {"plugins",plugins},{"runtimes",prefixes},{"events",events},
                          {"local_services",extension.local_services}};
    extensions_.push_back(std::move(extension));
    registry_=std::move(next);
    return *this;
}

std::unique_ptr<Host> HostBuilder::build() const {
    std::vector<Plugin> plugins;
    for (auto& ext : extensions_) for (auto& plugin : ext.plugins) plugins.push_back(plugin);
    auto host=std::make_unique<Host>(std::move(plugins),registry_,executor_);
    for (auto& ext : extensions_) {
        for (auto& service : ext.local_services) host->local_service(service);
        for (auto& l : ext.listeners) host->on(l.event,l.handler,l.prepend,l.global);
    }
    return host;
}
} // namespace rutis
