#pragma once
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace rutis {
using Millis = std::chrono::milliseconds;

class Transport {
public:
    virtual ~Transport() = default;
    virtual void send_line(const std::string& line) = 0;
    virtual bool read_line(std::string& line, Millis timeout) = 0;
    virtual bool ready() const = 0;
    virtual void close_session(unsigned) noexcept {}
    virtual intptr_t socket_handle() const { return -1; }
};
void wait_transports(const std::vector<Transport*>& channels, Millis timeout);
} // namespace rutis
