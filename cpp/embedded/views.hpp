#pragma once
#include "engine.hpp"
#include "live.hpp"
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <mutex>

namespace rutis::embedded {
// Optional immutable read-ahead. A frozen window never owns a VM handle.
struct ReadWindow {
    uint64_t ticket=0,version=0;
    std::vector<int32_t> integers;
    Value fields;
    // A JS receiver can poll a private shared flag without an N-API call.
    // The flag is cleared before any owner-side mutation or return to user code.
    mutable std::mutex mutex;
    mutable std::atomic_bool revoked=false;
    mutable std::shared_ptr<void> flag;
    void revoke() const {
        std::lock_guard lock(mutex);
        revoked=true;
        flag.reset();
    }
};
struct PortValue final : detail::LivePayload {
    enum Kind { Record, Array, Latin1, Utf16, JsText };
    explicit PortValue(Kind);
    Kind kind;
    uint64_t id;
    Engine* owner{};
    void* native{};
    void* chars{};
    size_t length{};
    std::atomic_uint64_t version=0;
    std::atomic<std::shared_ptr<const ReadWindow>> window;
    void revoke() {
        if (auto w=window.exchange({})) w->revoke();
    }
    std::shared_ptr<void> lifetime;
    std::function<Value(const std::string&,const Value&,const Value&)> operation;
    bool string() const {return kind==Latin1 || kind==Utf16;}
};
using NodePtr=std::shared_ptr<PortValue>;
struct ReadScope {
    std::vector<NodePtr> nodes;
    void publish(const NodePtr& n,std::shared_ptr<ReadWindow> seed) {
        seed->ticket=n->owner->waiting.load()+1;
        seed->version=n->version.load();
        nodes.push_back(n);
        n->revoke();
        n->window.store(std::move(seed));
    }
    ~ReadScope() {for (auto& n:nodes) n->revoke();}
};
using Nodes=std::unordered_map<uint64_t,std::weak_ptr<PortValue>>;
NodePtr nodeOf(const Value&);
Value access(const Value&,const std::string&,const Value& key={},const Value& value={});
struct Proxy {
    Value value;
    Engine *from,*to;
    PortValue* native; // retained by value
    Value page;
    uint64_t epoch=0,invocation=0,version=0,base=0,next=0;
    unsigned run=0;
    std::shared_ptr<const ReadWindow> local;
    const ReadWindow* window() {
        if (!to || !from->adaptiveReply) return nullptr;
        auto tick=to->waiting.load();
        if (!(tick&1)) return nullptr;
        if (!local || local->ticket!=tick || local->revoked) local=native->window.load();
        return local && !local->revoked && local->ticket==tick && local->version==native->version.load() &&
            to->waiting.load()==tick ? local.get() : nullptr;
    }
    const Value* cached(uint64_t index);
    Value invoke(const std::string&,const Value&,const Value&);
    Proxy(const Value&,Engine*);
    ~Proxy();
    const Value& handle() const {
        return value;
    }
    Proxy(const Proxy&)=delete;
};
}
