#pragma once
#include <chrono>
#include <string_view>
#include <cstdint>
#include <string>
#include <vector>

namespace rutis {
using Millis = std::chrono::milliseconds;

struct Transfer {
    std::string bytes,id;
    size_t slice=0,offset=0;
    std::string next();
};
class Transport {
public:
    virtual ~Transport() = default;
    virtual size_t max_message() const { return 16*1024*1024; }
    virtual void send_chunks(Transfer transfer) {
        while (transfer.offset<transfer.bytes.size()) send_line(transfer.next());
    }
    virtual void send_line(const std::string& line) = 0;
    virtual bool read_line(std::string& line, Millis timeout) = 0;
    virtual bool ready() const = 0;
    virtual void close_session(unsigned) noexcept {}
    virtual intptr_t socket_handle() const { return -1; }
};
void wait_transports(const std::vector<Transport*>& channels, Millis timeout);
} // namespace rutis
