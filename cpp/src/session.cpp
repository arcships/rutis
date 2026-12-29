#include "session.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <utility>

namespace rutis {
using namespace std::chrono_literals;
namespace {
using Clock = std::chrono::steady_clock;
thread_local std::vector<std::string> chain;
struct Incoming {
    Session& session;
    std::string id;
    Incoming* parent;
};
thread_local Incoming* inbound=nullptr;
thread_local auto budget=Clock::time_point::max();
thread_local bool detached=false, synchronous=false;
struct Path {
    std::vector<std::string> saved;
    bool was_detached=detached, was_sync=synchronous;
    Path(const Json& frame, const std::string& tag, const std::string& id) {
        auto& path=frame.at("path");
        auto next = path.get<std::vector<std::string>>();
        if (next.size() >= 128) throw std::runtime_error("call chain too deep");
        for (auto& item : next) if (item.find('/') == std::string::npos) item = tag + item;
        next.push_back(tag + id);
        saved = std::exchange(chain, std::move(next));
        detached=!frame.value("awaited",true);
        synchronous=!detached && frame.value("sync",false);
    }
    ~Path() { chain = std::move(saved); detached=was_detached; synchronous=was_sync; }
};
std::string text(const Json& frame, const char* field) {
    return frame.at(field).get<std::string>();
}
} // namespace

Session::Session(Transport& channel, std::string far_id, std::string local, unsigned index, References& refs, Dispatch dispatch, std::function<void(Millis)> pump,const Json& greeting)
    : endpoint(std::move(far_id)), refs_(refs), channel_(channel), dispatch_(std::move(dispatch)),
      pump_(std::move(pump)), tag_("s" + std::to_string(index) + "/"), local_(std::move(local)) {
    if (auto text=std::getenv("RUTIS_MAX_TRANSFER")) {
        auto end=text+std::char_traits<char>::length(text);
        auto result=std::from_chars(text,end,max_transfer_);
        if (result.ec!=std::errc{} || result.ptr!=end || !max_transfer_)
            throw std::invalid_argument("RUTIS_MAX_TRANSFER: expected a positive number of bytes");
    }
    remote=!greeting.is_null();
    auto far=greeting;
    if (!remote) {
        channel_.send_line(hello(local_));
        std::string line;
        if (!channel_.read_line(line, 5s)) throw std::runtime_error(endpoint + " handshake timed out");
        far=Json::parse(line);
    }
    if (far.at("op")!="hello" || far.at("version")!=5)
        throw std::runtime_error((remote ? std::string("incompatible") : endpoint)+": incompatible session, expected protocol 5");
    if (far.at("endpoint")!=endpoint || endpoint.empty() || endpoint==local_ ||
        endpoint.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=endpoint.npos)
        throw std::runtime_error("auth-rejected: endpoint mismatch");
    caps_=far.at("capabilities").get<Names>();
    if (!remote && !supports("runtime")) throw std::runtime_error(endpoint + " did not declare runtime");
}
std::string Session::hello(const std::string& local) {
    Json hello = {{"op","hello"}, {"endpoint",local}, {"version",5},
                  {"implementation", {{"name","rutis-cpp"}, {"version","0.26.0-experimental"}}},
                  {"capabilities", {"node","reentrant-sync","sync-stack","chunked","value-instant","value-date",
                   "value-time","value-datetime","value-uuid","value-decimal","value-bigint","value-bytes"}}};
    return hello.dump();
}
void Session::notify(const std::string& method,const Json& args) {
    if (!fault.empty()) throw std::runtime_error(fault);
    if (emissions_.size()>=4096) throw std::runtime_error("remote notification backlog");
    auto id=local_+":"+std::to_string(++sequence_);
    send({{"op","invoke"},{"id",id},{"target",""},{"method",method},{"args",refs_.encode(*this,args)},
          {"awaited",false},{"path",Json::array()}});
    emissions_.emplace(id,Emission{"",method,0});
}
void Session::mount() {
    auto reply = control("mount", {{"runtime",endpoint}, {"scope",Json::array()}, {"plugins",Json::array()}});
    auto features = reply.at("features").get<Names>();
    for (auto required : {"rows.v2","hosts","scopes"})
        if (!features.contains(required)) throw std::runtime_error(endpoint + " lacks " + required);
    mounted_ = true;
}
void Session::dispose() {
    for (auto& [id,call] : outgoing_) call.deadline=Clock::time_point::min();
    expire_calls();
    if (mounted_ && fault.empty()) {
        mounted_ = false;
        control("dispose");
    }
}
void Session::check_wait(bool awaiting) const {
    if (!fault.empty()) throw std::runtime_error(fault);
    // Only calls on the blocked chain depend on this wait. A reentrant
    // runtime may execute a nested call, but its single event loop cannot
    // drive an awaited future while blocked on that same synchronous stack.
    if (sync_waits_.empty() || detached) return;
    if (!awaiting && (caps_.contains("reentrant-sync") || caps_.contains("sync-stack"))) return;
    for (auto& id : chain) if (sync_waits_.contains(id))
        throw RemoteError({{"name","SyncWaitCycle"},{"message","sync wait cycle through " + endpoint}});
}
Json Session::request(Json frame, Millis timeout) {
    check_wait(frame.at("op")=="await");
    if (timeout_.count()>0) timeout=timeout_;
    auto id = local_ + ":" + std::to_string(++sequence_);
    bool entry=chain.empty() || detached || frame.value("awaited",true)==false;
    bool tracked=entry || synchronous || frame.value("sync",false);
    auto identity=tag_+id;
    try {
        if (pending_.size()>=64) throw std::runtime_error("too many nested requests");
        if (tracked) refs_.waits.add(tag_,identity,chain,caps_.contains("sync-stack"),
                                    caps_.contains("reentrant-sync"),entry);
    } catch (...) {
        if (frame.contains("args")) refs_.revoke(*this,frame.at("args"));
        throw;
    }
    struct Remove {
        WaitGraph& graph;
        const std::string& id;
        bool tracked;
        ~Remove() { if (tracked) graph.remove(id); }
    } remove{refs_.waits,identity,tracked};
    auto path = chain;
    for (auto& origin : path) if (origin.starts_with(tag_)) origin.erase(0,tag_.size());
    frame["path"] = std::move(path);
    frame["id"] = id;
    auto deadline = timeout.count() ? Clock::now() + timeout : Clock::time_point::max();
    pending_.emplace(id,nullptr);
    try { send(frame); }
    catch (...) { pending_.erase(id); throw; }
    return wait_for(id,deadline);
}
Json Session::wait_for(const std::string& id,Clock::time_point deadline) {
    // A nested callback cannot extend its caller's deadline. A cancellation
    // received while pumping must unwind any outstanding downstream wait too.
    deadline=std::min(deadline,budget);
    struct Restore { Clock::time_point previous; ~Restore(){budget=previous;} } restore{budget};
    budget=deadline;
    auto it=pending_.find(id);
    if (it==pending_.end()) throw std::runtime_error("invalid request ticket");
    try {
        while (it->second.is_null()) {
            if (!fault.empty()) throw std::runtime_error(fault);
            auto left = std::chrono::duration_cast<Millis>(deadline - Clock::now());
            bool stopped=refs_.stopping.load();
            for (auto p=inbound;p;p=p->parent) if (p->session.interrupted(p->id)) stopped=true;
            if (stopped || left <= 0ms) {
                if (cancelled_.size()>=4096) throw std::runtime_error(fault="too many unacknowledged cancellations");
                cancelled_.insert(id);
                channel_.send_line(Json{{"op","cancel"},{"id",id}}.dump());
                throw std::runtime_error(endpoint + (stopped ? ": request cancelled" : ": request timed out"));
            }
            pump_(std::min(left, 100ms));
        }
    } catch (...) {
        pending_.erase(it);
        throw;
    }
    auto response = std::move(it->second);
    pending_.erase(it);
    if (response.at("op") == "throw") throw RemoteError(response.at("error"));
    return response.at("value");
}
Json Session::resolve(Json value) {
    for (int i = 0; i < 64; ++i) {
        if (value.at("type") != "reference" || value.at("value").at("kind") != "future")
            return refs_.decode(*this,value);
        auto& ref = value.at("value");
        if (ref.at("home") != false) throw std::runtime_error("unexpected home reference");
        auto id = ref.at("id").get<uint64_t>();
        auto release = [&] {
            channel_.send_line(Json{{"op","release"},{"reference",id},{"count",1}}.dump());
        };
        try { value = request({{"op","await"},{"reference",id}}, 0ms); }
        catch (...) { release(); throw; }
        release();
    }
    throw std::runtime_error("too many nested futures");
}
Json Session::invoke(const std::string& target, const std::string& method, const Json& args, bool sync) {
    check_wait();
    Json frame = {{"op","invoke"}, {"target",target}, {"method",method}, {"args",refs_.encode(*this,args)}};
    if (sync) frame["sync"] = true;
    struct Restore { Clock::time_point previous; ~Restore(){budget=previous;} } restore{budget};
    auto limit=timeout_;
    if (limit==0ms && (method=="dispose" || method=="rows.unload" || (remote && target.empty()))) limit=5s;
    if (limit.count()>0) budget=std::min(budget,Clock::now()+limit);
    return resolve(request(std::move(frame),limit));
}
Json Session::control(const std::string& method, const Json& args) { return invoke("", method, args); }
Json Session::begin_event(const Json& call) {
    check_wait();
    if (call.at("mode")!="parallel")
        return request({{"op","invoke"},{"target",""},{"method","events.call"},
            {"awaited",false},{"args",refs_.encode(*this,Json::array({call}))}},0ms);
    if (pending_.size()>=4096) throw std::runtime_error("too many event listeners");
    auto id=local_+":"+std::to_string(++sequence_);
    auto path=chain;
    for (auto& origin : path) if (origin.starts_with(tag_)) origin.erase(0,tag_.size());
    send({{"op","invoke"},{"id",id},{"path",path},{"target",""},{"method","events.call"},
          {"args",refs_.encode(*this,Json::array({call}))}});
    pending_.emplace(id,nullptr);
    parallel_[id]=timeout_.count() ? Clock::now()+timeout_ : budget;
    return id;
}
void Session::finish_parallel(const Json& ticket) {
    auto id=ticket.text();
    auto until=parallel_.at(id);
    parallel_.erase(id);
    struct Restore { Clock::time_point previous; ~Restore(){budget=previous;} } restore{budget};
    budget=std::min(budget,until);
    resolve(wait_for(id,until));
}
void Session::emit_remote(const Json& call,const std::string& row) {
    notify("events.call",Json::array({call}));
    auto& pending=emissions_.at(local_+":"+std::to_string(sequence_));
    pending.row=row;
    pending.name=call.at("name").text();
}

// Emit starts each listener now, but awaiting its result must never block
// the emitter. The pump reports late failures and releases the future.
void Session::observe_event(const std::string& row,const std::string& name,const Json& value) {
    if (value.at("type")!="reference" || value.at("value").at("kind")!="future") {
        refs_.decode(*this,value);
        return;
    }
    auto& ref=value.at("value");
    if (ref.at("home")!=false) throw std::runtime_error("unexpected home reference");
    auto number=ref.at("id").get<uint64_t>();
    auto id=local_+":"+std::to_string(++sequence_);
    if (emissions_.size()>=4096) {
        send({{"op","release"},{"reference",number},{"count",1}});
        throw std::runtime_error("too many pending event listeners");
    }
    send({{"op","await"},{"reference",number},{"id",id},{"path",Json::array()}});
    emissions_.emplace(id,Emission{row,name,number});
}
void Session::finish_events(const std::string& row) {
    for (auto it=emissions_.begin();it!=emissions_.end();) {
        if (it->second.row!=row) { ++it; continue; }
        if (fault.empty()) {
            cancelled_.insert(it->first);
            send({{"op","cancel"},{"id",it->first}});
            if (it->second.reference) send({{"op","release"},{"reference",it->second.reference},{"count",1}});
        }
        it=emissions_.erase(it);
    }
}
// Root application calls publish a ticket and return to the event loop.
// Nested synchronous calls keep their stack and WaitGraph in request().
void Session::invoke_async(const std::string& target,const std::string& method,
                           const Json& args,bool sync,AsyncSink sink) {
    check_wait();
    Json frame={{"op","invoke"},{"target",target},{"method",method},{"args",refs_.encode(*this,args)}};
    if (sync) frame["sync"]=true;
    begin(std::move(frame),{std::move(sink),timeout_.count()?Clock::now()+timeout_:Clock::time_point::max()});
}
void Session::begin(Json frame,Outgoing state) {
    auto id=local_+":"+std::to_string(++sequence_);
    try {
        if (!fault.empty()) throw std::runtime_error(fault);
        if (outgoing_.size()>=4096) throw std::runtime_error("too many pending calls");
        frame["id"]=id;
        frame["path"]=Json::array();
        outgoing_.emplace(id,std::move(state));
        send(frame);
    } catch (...) {
        outgoing_.erase(id);
        if (frame.contains("args")) refs_.revoke(*this,frame.at("args"));
        throw;
    }
}
void Session::advance(const std::string& id,const Json& frame) {
    auto state=std::move(outgoing_.at(id));
    outgoing_.erase(id);
    try {
        if (state.release) send({{"op","release"},{"reference",state.release},{"count",1}});
        if (frame.at("op")=="throw") throw RemoteError(frame.at("error"));
        const auto& value=frame.at("value");
        if (value.at("type")=="reference" && value.at("value").at("kind")=="future") {
            const auto& ref=value.at("value");
            if (ref.at("home")!=false) throw std::runtime_error("unexpected home reference");
            state.release=ref.at("id").get<uint64_t>();
            try {
                if (++state.depth>=64) throw std::runtime_error("too many nested futures");
                if (!state.sink.cancelled()) {
                    begin({{"op","await"},{"reference",state.release}},state);
                    return;
                }
            } catch (...) {
                send({{"op","release"},{"reference",state.release},{"count",1}});
                throw;
            }
            send({{"op","release"},{"reference",state.release},{"count",1}});
            return;
        }
        state.sink.finish(refs_.decode(*this,value),{});
    } catch (...) {state.sink.finish(nullptr,std::current_exception());}
}
Millis Session::wait_limit(Millis requested) const {
    auto now=Clock::now();
    for (auto& [id,state] : outgoing_) {
        if (state.sink.cancelled() || refs_.stopping.load()) return 0ms;
        if (state.deadline!=Clock::time_point::max())
            requested=std::min(requested,std::max(0ms,std::chrono::duration_cast<Millis>(state.deadline-now)));
    }
    return requested;
}
void Session::expire_calls() {
    for (auto it=outgoing_.begin();it!=outgoing_.end();) {
        auto& state=it->second;
        bool cancelled=refs_.stopping.load() || state.sink.cancelled();
        if (!cancelled && fault.empty() && Clock::now()<state.deadline) {++it;continue;}
        if (fault.empty()) {
            try {
                if (cancelled_.size()>=4096) throw std::runtime_error("too many unacknowledged cancellations");
                cancelled_.insert(it->first);
                send({{"op","cancel"},{"id",it->first}});
                if (state.release) send({{"op","release"},{"reference",state.release},{"count",1}});
            } catch (const std::exception& e) {fault=e.what();}
        }
        auto why=fault.empty()?endpoint+(cancelled?": request cancelled":": request timed out"):fault;
        state.sink.finish(nullptr,std::make_exception_ptr(std::runtime_error(why)));
        it=outgoing_.erase(it);
    }
}
void Session::receive() {
    expire_calls();
    if (!fault.empty()) return;
    try {
        std::string line;
        if (channel_.read_line(line, 0ms)) accept(std::move(line));
    } catch (const std::exception& e) {
        fault = endpoint + ": " + e.what();
        expire_calls();
    }
}
void Session::consume(const Json& frame) {
    auto op = text(frame, "op");
    if (op == "release") {
        refs_.release(*this, frame.at("reference").get<uint64_t>(), frame.at("count").get<uint64_t>());
        return;
    }
    auto id = text(frame, "id");
    if (op == "return" || op == "throw" || op == "ack") {
        if (outgoing_.contains(id)) {
            if (op=="ack") throw std::runtime_error("unexpected acknowledgement");
            advance(id,frame);
            return;
        }
        if (cancelled_.erase(id)) {
            if (op=="return") refs_.decode(*this,frame.at("value"));
            return;
        }
        if (auto it=emissions_.find(id); it!=emissions_.end()) {
            auto event=it->second;
            emissions_.erase(it);
            if (event.reference) send({{"op","release"},{"reference",event.reference},{"count",1}});
            if (op=="throw")
                std::cerr << "rutis: listener of " << event.name << " in row " << event.row
                          << " failed: " << frame.at("error").at("message").text() << '\n';
            else if (op=="return") observe_event(event.row,event.name,frame.at("value"));
            else throw std::runtime_error("unexpected event acknowledgement");
            return;
        }
        auto pending = pending_.find(id);
        if (pending == pending_.end() || !pending->second.is_null() || op == "ack")
            throw std::runtime_error("response for unknown request");
        refs_.waits.remove(tag_+id);
        pending->second = frame;
        return;
    }
    if (op == "cancel") {
        if (active_.erase(id)) channel_.send_line(Json{{"op","ack"},{"id",id}}.dump());
        return;
    }
    if ((op != "invoke" && op != "call" && op != "get" && op != "await") || !id.starts_with(endpoint + ":"))
        throw std::runtime_error("invalid invocation");
    uint64_t number = 0;
    auto end = id.data()+id.size();
    auto parsed = std::from_chars(id.data()+endpoint.size()+1, end, number);
    if (parsed.ec != std::errc{} || parsed.ptr != end || number <= received_)
        throw std::runtime_error("invalid invocation identity");
    received_ = number;
    active_.insert(id);
    if (frame.value("sync",false) && frame.value("awaited",true)) sync_waits_.insert(tag_+id);
    Json reply;
    try {
        Path path(frame,tag_,id);
        auto parent=inbound;
        // An unrelated incoming root is not a child of a request merely
        // because it was received by that request's pump.
        if (detached || chain.size()==1) parent=nullptr;
        Incoming call{*this,id,parent};
        struct Restore { Incoming* old; ~Restore(){inbound=old;} } restore{inbound};
        inbound=&call;
        auto result = op=="invoke"
            ? dispatch_(text(frame,"target"), text(frame,"method"), refs_.decode(*this,frame.at("args")))
            : refs_.forward(*this,frame);
        reply = {{"op","return"}, {"id",id}, {"value",refs_.encode(*this,result)}};
    } catch (const RemoteError& e) {
        reply = {{"op","throw"}, {"id",id}, {"error",e.error}};
    } catch (const std::exception& e) {
        reply = {{"op","throw"}, {"id",id}, {"error",{{"name","BindingError"},{"message",e.what()}}}};
    }
    sync_waits_.erase(tag_+id);
    if (active_.erase(id)) send(reply);
    else if (reply.contains("value")) refs_.revoke(*this,reply.at("value"));
}
} // namespace rutis
