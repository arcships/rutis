#pragma once
#include "process.hpp"
#include <atomic>
#include "transport.hpp"

namespace rutis {
// Reverse destruction order closes the stream before waiting for the child.
struct LocalConnection {
    std::unique_ptr<ChildProcess> process;
    std::unique_ptr<Transport> channel;
};
std::string local_image_id();
LocalConnection given_local(const std::string& address,size_t max_message);
LocalConnection start_local(const RuntimeCommand& command,std::chrono::steady_clock::time_point deadline,
                            const std::atomic_bool& stopping,size_t max_message);
} // namespace rutis
