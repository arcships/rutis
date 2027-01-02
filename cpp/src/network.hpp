#pragma once
#include "transport.hpp"
#include <map>
#include <memory>

namespace rutis::net {
// The connection worker owns the transport through both handshakes. Only a
// completed channel may be handed to the owner of a Host.
using Routes = std::map<std::string,std::string>; // row -> bearer
struct Result {
    std::string row, hello, error;
    std::unique_ptr<Transport> stream;
};
struct Attempt {
    virtual ~Attempt() = default;
    virtual bool finished() const = 0;
    virtual Result take() = 0;
};
struct Listener {
    std::string bound;
    virtual ~Listener() = default;
    virtual std::unique_ptr<Attempt> accept(const Routes&,const std::string& hello) = 0;
};
void validate(const std::string& address,bool listener,bool tls=false);
std::shared_ptr<Listener> listen(const std::string& address,const std::string& cert,const std::string& key);
std::unique_ptr<Attempt> dial(const std::string& row,const std::string& address,
                              const std::string& token,const std::string& hello);
} // namespace rutis::net
