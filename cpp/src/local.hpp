#pragma once
#include "process.hpp"
#include "transport.hpp"

namespace rutis {
// Reverse destruction order closes the stream before waiting for the child.
struct LocalConnection {
    std::unique_ptr<ChildProcess> process;
    std::unique_ptr<Transport> channel;
};
std::string local_image_id();
LocalConnection start_local(const RuntimeCommand& command);
} // namespace rutis
