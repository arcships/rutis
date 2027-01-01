#pragma once
#include "common.hpp"
#include <optional>

namespace rutis::ffi {
enum class Read { data,empty,end };
struct Pipe : Resource {
    std::mutex reader,writer;
    std::optional<std::string> saved;
    void close() override {end("done",{});}
    virtual void end(const std::string& kind,const std::string& reason)=0;
    virtual bool send(const std::string& message,Clock::time_point deadline)=0;
    virtual Read read(std::string& message,Clock::time_point deadline)=0;
    Read take(std::string& message,Clock::time_point deadline);
    void write(const std::string& message);
};
using Endpoint=std::shared_ptr<Pipe>;
using Ends=std::pair<Endpoint,Endpoint>;
Ends memory_pair();
Ends shared_pair(size_t capacity);
Json shared_create(size_t capacity);
Endpoint shared_attach(const Json& params);
size_t ring_capacity(const Json&);
Endpoint channel_end(std::shared_ptr<Channel> channel);
} // namespace rutis::ffi
