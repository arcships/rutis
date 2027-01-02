#pragma once
#include <chrono>
#include <memory>
#include <string>

namespace rutis {
namespace detail { struct ChannelState; }

// Application side of a message channel. Thread-safe. Poll the Host on its
// owner thread. One receive/take transfers one complete binary message.
// False means the queue is full/empty (timeout), or the channel has ended.
class Channel {
public:
    ~Channel();
    Channel(const Channel&)=delete;
    Channel& operator=(const Channel&)=delete;
    bool receive(const std::string& message,std::chrono::milliseconds wait = {}) const;
    bool take(std::string& message,std::chrono::milliseconds wait = {}) const;
    void end(std::string kind = "done",std::string reason = {}) const;
    std::string closed() const;
    std::string reason() const;
private:
    friend class Host;
    explicit Channel(std::shared_ptr<detail::ChannelState> state);
    std::shared_ptr<detail::ChannelState> state_;
};
} // namespace rutis
