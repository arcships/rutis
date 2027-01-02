#pragma once
#include <rutis/host.hpp>
#include "service.hpp"

namespace rutis::resident {
// One owner thread watches the two source files next to the selected config.
class SourceWatch {
public:
    SourceWatch() = default;
    SourceWatch(const SourceWatch&) = delete;
    SourceWatch& operator=(const SourceWatch&) = delete;
    ~SourceWatch();
    Plugin plugin() { return slot.plugin(); }
    void attach(Host&, const std::filesystem::path& config, bool stdio);
    void poll(Host&);
private:
    struct File {
        const char* name;
        std::string seen;
        std::string error;
        bool present = false;
    };
    File compute{"transform.cpp"}, message{"unavailable.cpp"};
    std::filesystem::path directory;
    void* notification = nullptr;
    bool first = true, retry = false, stdio = false;
    std::chrono::steady_clock::time_point rescan;
    void update(Host&, File&);
    Slot slot;
    std::shared_ptr<Transform> diagnostic;
    Compiler compiler;
    unsigned long long revision = 0;
};
} // namespace rutis::resident
