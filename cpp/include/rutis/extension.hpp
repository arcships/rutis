#pragma once
#include <rutis/host.hpp>

namespace rutis {
// Source-level extension API. Link the embedding application and its
// extensions against the same build of rutis::rutis.
inline constexpr unsigned extension_api = 1;
struct Extension {
    struct Listener {
        std::string event;
        Host::Handler handler;
        bool prepend=false;
        bool global=false;
    };
    std::string name;
    unsigned api=extension_api;
    std::string version="1.0.0";
    std::map<std::string,RuntimeRegistry::Adapter> runtimes;
    std::vector<Plugin> plugins;
    std::vector<Listener> listeners;
    Names local_services;
};

class HostBuilder {
public:
    // A rejected extension leaves the builder unchanged. Plugin apply and
    // cleanup are always controlled by Core, including for built-in services.
    HostBuilder& add(Extension extension);
    HostBuilder& executor(std::shared_ptr<Executor> executor);
    std::unique_ptr<Host> build() const;
private:
    std::vector<Extension> extensions_;
    RuntimeRegistry registry_;
    std::shared_ptr<Executor> executor_;
};
} // namespace rutis
