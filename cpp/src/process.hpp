#pragma once
#include <rutis/command.hpp>
#include <memory>
#include <chrono>

namespace rutis {
class ChildProcess {
public:
    ChildProcess(const RuntimeCommand&, const std::string& address, const std::string& token, const std::string& image_id = {});
    ~ChildProcess();
    // Read a bounded stdout manifest from a trusted, SDK-marked executable.
    static std::string manifest(const RuntimeCommand&,std::chrono::milliseconds timeout);
    void stop_by(std::chrono::steady_clock::time_point);
    // Reap after closing the channel. False means the host had to force exit.
    bool finish();
    bool exited();
    unsigned long pid() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace rutis
