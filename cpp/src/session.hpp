#pragma once

#include <rutis/core.hpp>
#include <deque>
#include <functional>
#include <memory>
#include <atomic>
#include <stdexcept>
#include <utility>
#include "transport.hpp"
#include "telemetry.hpp"

namespace rutis {
class Session;
std::string message_base64(std::string_view bytes);
std::string message_bytes(const std::string& encoded,size_t limit);
size_t message_slice(const std::string& id,size_t limit);
// Each host has one wait graph. Call IDs are qualified with the session
// tag because two simultaneous generations may share an endpoint name.
class WaitGraph {
    struct Hop {
        std::string destination, id;
        std::vector<std::string> path;
        bool stacked, reentrant, entry;
    };
    std::vector<Hop> hops_;
public:
    size_t size() const {return hops_.size();}
    size_t capacity() const {return hops_.capacity();}
    void add(const std::string& tag,const std::string& id,
             const std::vector<std::string>& path,bool stacked,bool reentrant,bool entry);
    void remove(const std::string& id);
};
// Live references stay private to the bridge. The core passes them through
// as opaque values, which cannot collide with an ordinary JSON object.
class References {
public:
    WaitGraph waits;
    std::function<void(Session*,const std::string&,const std::string&)> report;
    size_t size() const {return entries_.size();}
    size_t held() const {return held_.size();}
    std::atomic_bool stopping{false};
    Json decode(Session&, const Json&, unsigned depth = 0);
    Json encode(Session&, const Json&, unsigned depth = 0);
    void revoke(Session&, const Json& wire);
    void release(Session&, uint64_t id, uint64_t count);
    void sweep(Session* leaving = nullptr);
    Json callback(std::function<Json(const Json&)> fn);
    Json peer_callback(std::function<Json(Session&,const Json&)> fn);
    void expire(const Json& token);
    Json call(const Json& token, const Json& args);
    void method_async(const Json&,const std::string&,const Json&,bool,AsyncSink);
    Json method(const Json& target,const std::string& name,const Json& args,bool sync);
    std::shared_ptr<Json> hold(const Json&);
    std::shared_ptr<Json> hold_arguments(const Json&);
    Json forward(Session&, const Json& frame);
private:
    struct Entry {
        Session* source;
        Json original;
        std::map<Session*,uint64_t> grants;
        std::function<Json(const Json&)> fn;
        std::function<Json(Session&,const Json&)> peer = {};
    };
    uint64_t serial_ = 0;
    std::map<uint64_t,size_t> held_;
    std::map<uint64_t,Entry> entries_;
    static uint64_t number(const Json&);
    Json insert(Entry);
    Json decode_part(Session&,const Json&,unsigned);
    Json encode_part(Session&, const Json&, unsigned, std::vector<uint64_t>&);
    Json relay(const Entry&, Json frame, const Json& args);
};
struct RemoteError : std::runtime_error {
    Json error;
    explicit RemoteError(Json e)
        : std::runtime_error(e.at("name").get<std::string>() + ": " + e.at("message").get<std::string>()),
          error(std::move(e)) {}
};

// All sessions of one Host share the pump. Nested calls must keep dispatching
// frames, including replies for an outer call on a different session.
class Session {
public:
    using Dispatch = std::function<Json(const std::string&, const std::string&, const Json&)>;
    Session(Transport& channel, std::string remote, std::string local, unsigned index, References& refs, Dispatch dispatch, std::function<void(Millis)> pump, const Json& greeting = nullptr,
            std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30));
    ~Session();
    static std::string hello(const std::string& local);
    bool supports(const std::string& cap) const { return caps_.contains(cap); }
    bool has_default_scope() const { return default_scope_; }
    bool remote = false;
    void notify(const std::string& method, const Json& args);
    bool interrupted(const std::string& id) const { return !fault.empty() || !active_.contains(id); }
    void mount();
    Json invoke(const std::string& target, const std::string& method, const Json& args, bool sync = false);
    Json control(const std::string& method, const Json& args = Json::array());
    bool synchronous_caller() const;
    Json own_waterfall(Json call);
    Json begin_event(const Json& call);
    void finish_parallel(const Json& ticket);
    void emit_event(const Json& call,const std::string& row,const std::string& display,std::chrono::steady_clock::time_point start_by,detail::Reading reading);
    void observe_event(const std::string& row,const std::string& display,const std::string& name,const Json& value,detail::Reading reading);
    void finish_events(const std::string& row);
    void join_events(const std::string& row);
    Json resolve(Json value);
    void dispose();
    void check_wait(bool awaiting = false) const;
    void describe_call(const std::string& service,const std::string& method);
    void stop_by(std::chrono::steady_clock::time_point end) { shutdown_=end; }
    void set_timeout(Millis limit) { timeout_ = limit; }
    void invoke_async(const std::string&,const std::string&,const Json&,bool,AsyncSink);
    void receive();
    // A saturated async channel acknowledges its current call when the
    // owner has room. Continue reading control, cancellation and other rows.
    void defer_call(std::shared_ptr<const Core::Call>,Context,const Json&);
    Cleanup deferred_work(size_t bytes,std::function<Json()> action);
    void defer_reply(size_t bytes,std::function<bool()> ready,std::function<Json()> result={});
    size_t in_flight() const {return outgoing_.size();}
    size_t pending() const {return emissions_.size()+pending_.size()+active_.size()+cancelled_.size();}
    Millis wait_limit(Millis requested) const;
    Transport& channel() { return channel_; }
    const std::string endpoint;
    std::string fault;

private:
    friend class References;
    References& refs_;
    Names caps_;
    Transport& channel_;
    Dispatch dispatch_;
    std::function<void(Millis)> pump_;
    std::map<std::string, Json> pending_;
    std::set<std::string> cancelled_;
    std::set<std::string> active_;
    struct Deferred {size_t bytes;std::function<bool()> ready;std::function<Json()> result;};
    std::map<std::string,Deferred> deferred_;
    void resume_replies();
    std::string tag_;
    std::string local_;
    uint64_t sequence_ = 0, received_ = 0;
    bool mounted_ = false, default_scope_ = false;
    std::chrono::steady_clock::time_point shutdown_=std::chrono::steady_clock::time_point::max();
    Millis timeout_{0};
    Names sync_waits_;
    struct Emission { std::string row,name; uint64_t reference; detail::Reading reading={}; std::string display={}; };
    void finish_emission(Emission event);
    std::map<std::string,Emission> emissions_;
    std::map<std::string,std::string> cancelling_events_;
    struct Outgoing {
        AsyncSink sink;
        std::chrono::steady_clock::time_point deadline;
        unsigned depth=0;
        uint64_t release=0;
    };
    std::map<std::string,Outgoing> outgoing_;
    void begin(Json frame,Outgoing state);
    void advance(const std::string& id,const Json& frame);
    void expire_calls();
    Json request(Json frame, Millis timeout);
    Json wait_for(const std::string& id,std::chrono::steady_clock::time_point deadline);
    std::map<std::string,std::chrono::steady_clock::time_point> parallel_;
    void consume(const Json& frame);
    void invoke_incoming(const Json& frame,const std::string& id,const Json* decoded=nullptr);
    struct QueuedEmit { Json frame,args; size_t bytes; };
    std::deque<QueuedEmit> queued_emits_;
    size_t queued_bytes_=0;
    bool starting_emit_=false;
    void send(const Json& frame);
    void accept(std::string line);
    uint64_t max_transfer_=256*1024*1024, transfers_=0, chunk_index_=0;
    std::string transfer_, bytes_;
};
} // namespace rutis
