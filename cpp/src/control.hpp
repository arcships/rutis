#pragma once
#include <rutis/host.hpp>

namespace rutis::control {
// Only the CLI owns local discovery. Embedded hosts have their own API.
class Server {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    Server(const std::filesystem::path& file,bool dev);
    ~Server();
    bool step(Host& host);
};
int query(const std::vector<std::string>& args);
}
