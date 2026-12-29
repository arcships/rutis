#pragma once
#include <rutis/command.hpp>
#include <memory>

namespace rutis {
class ChildProcess {
public:
    ChildProcess(const RuntimeCommand&, const std::string& address, const std::string& token, const std::string& image_id = {});
    ~ChildProcess();
    bool exited();
    unsigned long pid() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace rutis
