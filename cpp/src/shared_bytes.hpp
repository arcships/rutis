#pragma once
#include <rutis/value.hpp>
#include <memory>

namespace rutis::detail {
struct BufferConsumer {
    virtual void request_gc() noexcept=0;
    virtual ~BufferConsumer()=default;
};
struct BufferOrigin {
    virtual void watch(const std::weak_ptr<BufferConsumer>& consumer)=0;
    virtual ~BufferOrigin()=default;
};
// Internal adapters only. The lease must keep this fixed address valid for
// the entire lifetime of every view, including after the provider retires.
struct BufferAccess {
    static Value wrap(std::shared_ptr<void> lease,uint8_t* address,size_t length,
                      std::shared_ptr<BufferOrigin> origin={});
    static void watch(const Value& view,const std::weak_ptr<BufferConsumer>& consumer);
};
}
