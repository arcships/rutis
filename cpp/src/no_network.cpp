#include "network.hpp"
#include <stdexcept>

namespace rutis::net {
namespace {
[[noreturn]] void disabled() {
    throw std::runtime_error("node transport disabled (RUTIS_NODES=OFF)");
}
}
void validate(const std::string&,bool,bool) { disabled(); }
std::shared_ptr<Listener> listen(const std::string&,const std::string&,const std::string&) { disabled(); }
std::unique_ptr<Attempt> dial(const std::string&,const std::string&,const std::string&,const std::string&) { disabled(); }
} // namespace rutis::net
