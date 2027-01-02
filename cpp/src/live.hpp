#pragma once
#include <rutis/value.hpp>
#include <memory>

namespace rutis::detail {
// This capability has no wire representation. Copies retain the same owner.
struct LivePayload {
    virtual ~LivePayload()=default;
};
struct LiveAccess {
    static void requestAdaptiveReply(Value& args) {args.adaptive_reply_=true;}
    static bool adaptiveReply(const Value& args) {return args.adaptive_reply_;}
    static Value wrap(std::shared_ptr<LivePayload>);
    static std::shared_ptr<LivePayload> get(const Value&);
};
}
