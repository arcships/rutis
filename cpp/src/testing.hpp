#pragma once
#include <rutis/host.hpp>
#include <atomic>

namespace rutis::detail {
struct TestDriver {
    static void run(Host&, const std::vector<std::string>&, const std::atomic_bool&);
};
}
