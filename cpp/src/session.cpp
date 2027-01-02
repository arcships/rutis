#include "session.hpp"
#include "transition.hpp"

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
    std::string label;
    const Json* frame;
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

Session::Session(Transport& channel, std::string far_id, std::string local, unsigned index, References& refs, Dispatch dispatch, std::function<void(Millis)> pump,const Json& greeting,Clock::time_point deadline)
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
        for (;;) {
            if (refs_.stopping.load()) throw std::runtime_error(endpoint+" startup cancelled");
            if (Clock::now()>=deadline) throw std::runtime_error(endpoint + " greeting timed out");
            auto remaining=std::chrono::duration_cast<Millis>(deadline-Clock::now());
            if (channel_.read_line(line,std::min(50ms,remaining))) break;
        }
        far=Json::parse(line);
    }
    if (!far.is_object() || !far.contains("op") || far.at("op")!="hello" || !far.contains("version") || far.at("version")!=5) {
        auto version=far.is_object() && far.contains("version") && far.at("version").is_number_integer()
            ? far.at("version").dump() : "unknown";
        throw std::runtime_error((remote ? std::string("incompatible") : endpoint)+
            ": incompatible session, expected protocol 5, peer protocol "+version+
            (version=="unknown" || far.at("version").get<double>()<5 ? ", upgrade the peer SDK and rebuild the plugin" :
                                                                    ", upgrade rutis-host"));
    }
    if (far.at("endpoint")!=endpoint || endpoint.empty() || endpoint==local_ ||
        endpoint.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=endpoint.npos)
        throw std::runtime_error("auth-rejected: endpoint mismatch");
    caps_=far.at("capabilities").get<Names>();
    if (!remote && !supports("runtime")) throw std::runtime_error(endpoint + " did not declare runtime");
}
Session::~Session() {
    for (auto& [id,event] : emissions_) if (event.reading)
        event.reading->end(fault.empty()?detail::Outcome::cancelled:detail::Outcome::error);
}
std::string Session::hello(const std::string& local) {
    Json hello = {{"op","hello"}, {"endpoint",local}, {"version",5},
                  {"implementation", {{"name","rutis-cpp"}, {"version","0.26.0-experimental"}}},
                  {"capabilities", {"node","plugins","reentrant-sync","sync-stack","chunked","settled-invoke","value-instant","value-date",
                   "value-time","value-datetime","value-uuid","value-decimal","value-bigint","value-bytes","value-map","value-set"}}};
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
    default_scope_=features.contains("rows.default-scope");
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
void Session::describe_call(const std::string& service,const std::string& method) {
    if (inbound && &inbound->session==this)
        inbound->label=endpoint+" -> "+service+"."+method;
}
void Session::check_wait(bool awaiting) const {
    if (!fault.empty()) throw std::runtime_error(fault);
    // Only calls on the blocked chain depend on this wait. A reentrant
    // runtime may execute a nested call, but its single event loop cannot
    // drive an awaited future while blocked on that same synchronous stack.
    if (sync_waits_.empty() || detached) return;
    if (!awaiting && (caps_.contains("reentrant-sync") || caps_.contains("sync-stack"))) return;
    for (auto& id : chain) if (sync_waits_.contains(id)) {
        // Describe the failure where it originates. SDKs may transport an
        // exception graph whose root takes precedence over a relay's text.
        std::string path="sync wait cycle through "+endpoint;
        for (auto* frame=inbound;frame;frame=frame->parent) {
            if (!frame->label.empty() && path.size()<4096) path=frame->label+" -> "+path;
            if (frame->session.tag_+frame->id==id) break;
        }
        throw RemoteError({{"name","SyncWaitCycle"},{"message",path}});
    }
}
Json Session::request(Json frame, Millis timeout) {
    if (timeout_.count()>0) timeout=timeout_;
    auto id = local_ + ":" + std::to_string(++sequence_);
    bool entry=chain.empty() || detached || frame.value("awaited",true)==false;
    bool tracked=entry || synchronous || frame.value("sync",false);
    auto identity=tag_+id;
    try {
        if (Clock::now()>=shutdown_) throw std::runtime_error(endpoint+": shutdown deadline reached");
        check_wait(frame.at("op")=="await");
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
    deadline=std::min({deadline,budget,shutdown_});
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
    if (shutdown_!=Clock::time_point::max()) budget=std::min(budget,shutdown_);
    else if (limit==0ms && (method=="dispose" || method=="rows.unload")) limit=5s;
    if (limit.count()>0) budget=std::min(budget,Clock::now()+limit);
    return resolve(request(std::move(frame),limit));
}
Json Session::control(const std::string& method, const Json& args) { return invoke("", method, args); }
bool Session::synchronous_caller() const {
    return inbound && &inbound->session==this && synchronous;
}
// Cordis waits synchronously for its own waterfall. A future returned to
// that very caller is a value: it can start only once the caller resumes.
Json Session::own_waterfall(Json call) {
    check_wait();
    call["sync"]=true;
    Json frame={{"op","invoke"},{"target",""},{"method","events.call"},{"sync",true},
                {"args",refs_.encode(*this,Json::array({call}))}};
    return refs_.decode(*this,request(std::move(frame),timeout_));
}
Json Session::begin_event(const Json& call) {
    check_wait();
    if (pending_.size()>=4096) throw std::runtime_error("too many event listeners");
    auto id=local_+":"+std::to_string(++sequence_);
    auto path=chain;
    for (auto& origin : path) if (origin.starts_with(tag_)) origin.erase(0,tag_.size());
    Json frame={{"op","invoke"},{"id",id},{"path",path},{"target",""},{"method","events.call"},
                {"args",refs_.encode(*this,Json::array({call}))}};
    // SESS-92: attach cancellation to the running listener itself. Otherwise
    // it can arrive between receiving the future and starting its await.
    if (supports("settled-invoke")) frame["settled"]=true;
    send(frame);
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
void Session::emit_event(const Json& call,const std::string& row,const std::string& display,Clock::time_point start_by,detail::Reading reading) {
    if (!fault.empty()) throw std::runtime_error(fault);
    if (emissions_.size()>=4096) throw std::runtime_error("too many pending event listeners");
    auto id=local_+":"+std::to_string(++sequence_);
    auto path=chain;
    for (auto& origin : path) if (origin.starts_with(tag_)) origin.erase(0,tag_.size());
    send({{"op","invoke"},{"id",id},{"path",path},{"target",""},{"method","events.call"},
          {"awaited",false},{"args",refs_.encode(*this,Json::array({call}))}});
    emissions_.emplace(id,Emission{row,call.at("name").text(),0,std::move(reading),display});
    // A local peer acknowledges entry before returning a future. Preserve
    // that start order without waiting for the future or an unresponsive peer.
    start_by=std::min({start_by,budget,shutdown_});
    if (timeout_.count()) start_by=std::min(start_by,Clock::now()+timeout_);
    while (!remote && emissions_.contains(id) && fault.empty() && !refs_.stopping.load() && Clock::now()<start_by)
        pump_(std::min(10ms,std::chrono::ceil<Millis>(start_by-Clock::now())));
}

// Emit starts each listener now, but awaiting its result must never block
// the emitter. The pump reports late failures and releases the future.
void Session::observe_event(const std::string& row,const std::string& display,const std::string& name,const Json& value,detail::Reading reading) {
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
    emissions_.emplace(id,Emission{row,name,number,std::move(reading),display});
}
void Session::finish_events(const std::string& row) {
    for (auto it=emissions_.begin();it!=emissions_.end();) {
        if (it->second.row!=row) { ++it; continue; }
        if (fault.empty()) {
            if (cancelled_.size()>=4096) throw std::runtime_error(fault="too many unacknowledged cancellations");
            cancelled_.insert(it->first);
            cancelling_events_.emplace(it->first,row);
            send({{"op","cancel"},{"id",it->first}});
            if (it->second.reference) send({{"op","release"},{"reference",it->second.reference},{"count",1}});
        }
        auto event=std::move(it->second);
        it=emissions_.erase(it);
        finish_emission(std::move(event));
    }
}
void Session::finish_emission(Emission event) {
    if (!fault.empty() && !event.row.empty() && !refs_.stopping.load()) {
        auto line="listener of "+event.name+" failed: BindingError: "+fault;
        if (refs_.report) refs_.report(this,event.row,line);
        std::cerr<<event.display<<": "<<line<<'\n';
    }
    if (event.reading) event.reading->end(fault.empty()?detail::Outcome::cancelled:detail::Outcome::error);
}
// On receipt of rows.ended only revoke and send cancellations. Waiting from
// inside the receive frame can deadlock the same peer. The owner joins at
// unload, using one deadline for all listeners of the retiring generation.
void Session::join_events(const std::string& row) {
    auto until=std::min({shutdown_,budget,Clock::now()+(timeout_.count()?timeout_:Millis(5000))});
    auto pending=[&](auto& entry){return entry.second==row;};
    while (fault.empty() && std::any_of(cancelling_events_.begin(),cancelling_events_.end(),pending)) {
        if (Clock::now()>=until || refs_.stopping.load()) {
            std::erase_if(cancelling_events_,pending);
            throw std::runtime_error(endpoint+": event cancellation timed out for "+row);
        }
        pump_(std::min(10ms,std::chrono::duration_cast<Millis>(until-Clock::now())));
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
    } catch (...) {
        if (frame.contains("args")) refs_.revoke(*this,frame.at("args"));
        throw;
    }
    // send owns rollback once it sees the frame, including a preflight
    // size rejection. A second revoke can take an older grant with it.
    try {send(frame);} catch (...) {outgoing_.erase(id); throw;}
}
void Session::advance(const std::string& id,const Json& frame) {
    auto state=std::move(outgoing_.at(id));
    outgoing_.erase(id);
    Json result;
    std::exception_ptr error;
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
            throw std::runtime_error(endpoint+": request cancelled");
        }
        result=refs_.decode(*this,value);
    } catch (...) {error=std::current_exception();}
    // A completion may throw or re-enter the host. It has already observed
    // this terminal result, so never feed its exception to the same sink.
    state.sink.finish(std::move(result),error);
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
        bool cancelled=refs_.stopping.load() || (fault.empty() && it->second.sink.cancelled());
        if (!cancelled && fault.empty() && Clock::now()<it->second.deadline) {++it;continue;}
        // A transport can re-enter receive() before send returns. Detach
        // before exposing a tombstone, exactly as for a normal completion.
        auto id=it->first;
        auto state=std::move(it->second);
        outgoing_.erase(it);
        if (fault.empty()) {
            try {
                if (cancelled_.size()>=4096) throw std::runtime_error("too many unacknowledged cancellations");
                cancelled_.insert(id);
                send({{"op","cancel"},{"id",id}});
                if (state.release) send({{"op","release"},{"reference",state.release},{"count",1}});
            } catch (const std::exception& e) {fault=e.what();}
        }
        auto why=fault.empty()?endpoint+(cancelled?": request cancelled":": request timed out"):fault;
        auto finish=std::move(state.sink.finish);
        try { finish(nullptr,std::make_exception_ptr(std::runtime_error(why))); }
        catch (const std::exception& e) { if (fault.empty()) fault=endpoint+": "+e.what(); }
        catch (...) { if (fault.empty()) fault=endpoint+": completion failed"; }
        it=outgoing_.upper_bound(id);
    }
}
void Session::defer_call(std::shared_ptr<const Core::Call> ticket,Context caller,const Json& args) {
    struct Pending {
        std::shared_ptr<const Core::Call> ticket;
        std::shared_ptr<Json> arguments;
        ~Pending(){if (!ticket->done.load()) ticket->cancelled->store(true);}
    };
    auto pending=std::make_shared<Pending>();
    pending->ticket=std::move(ticket);
    pending->arguments=refs_.hold_arguments(args);
    if (!inbound || &inbound->session!=this) throw std::runtime_error("no active caller");
    defer_reply(inbound->frame->at("args").dump().size(),[pending,caller] {
        if (!caller.active()) throw std::runtime_error("calling instance has ended");
        return pending->ticket->done.load();
    },[pending]{return pending->ticket->get();});
}
// Asynchronous configuration requests can arrive while the owner is
// pumping a previous transaction. Cancellation removes the only strong
// reference before execution. Don't run a transaction from resume_replies,
// since it can recursively pump the same session.
Cleanup Session::deferred_work(size_t bytes,std::function<Json()> action) {
    struct Work {
        std::function<Json()> action;
        Json result;
        std::exception_ptr failure;
        bool done=false;
    };
    auto work=std::make_shared<Work>();
    work->action=std::move(action);
    defer_reply(bytes,[work]{return work->done;},[work] {
        if (work->failure) std::rethrow_exception(work->failure);
        return std::move(work->result);
    });
    return [weak=std::weak_ptr<Work>(work)] {
        auto job=weak.lock();
        if (!job || job->done) return;
        try {job->result=job->action();}
        catch (...) {job->failure=std::current_exception();}
        job->action={};
        job->done=true;
    };
}
void Session::defer_reply(size_t bytes,std::function<bool()> ready,std::function<Json()> result) {
    if (!inbound || &inbound->session!=this || interrupted(inbound->id) || synchronous)
        throw std::runtime_error("channel receive would block");
    constexpr size_t cap=32*1024*1024;
    if (bytes>cap || deferred_.size()>=64) throw std::runtime_error("channel receive backlog");
    size_t total=bytes;
    for (auto& [id,item] : deferred_) total+=item.bytes;
    if (total>cap) throw std::runtime_error("channel receive backlog");
    deferred_.emplace(inbound->id,Deferred{bytes,std::move(ready),std::move(result)});
}
void Session::resume_replies() {
    for (auto it=deferred_.begin();it!=deferred_.end();) {
        Json reply;
        auto& id=it->first;
        try {
            if (refs_.stopping.load() || Clock::now()>=shutdown_) throw std::runtime_error("channel ended");
            if (!it->second.ready()) {++it;continue;}
            auto value=it->second.result ? it->second.result() : Json(nullptr);
            reply={{"op","return"},{"id",id},{"value",refs_.encode(*this,value)}};
        } catch (const RemoteError& e) {
            reply={{"op","throw"},{"id",id},{"error",e.error}};
        } catch (const std::exception& e) {
            reply={{"op","throw"},{"id",id},{"error",{{"name","BindingError"},{"message",e.what()}}}};
        }
        active_.erase(id);
        it=deferred_.erase(it);
        send(reply);
    }
}
void Session::receive() {
    expire_calls();
    if (fault.empty()) {
        try {
            std::string line;
            if (channel_.read_line(line, 0ms)) accept(std::move(line));
            if (fault.empty()) resume_replies();
        } catch (const std::exception& e) { fault=endpoint+": "+e.what(); }
        catch (...) { fault=endpoint+": completion failed"; }
    }
    if (!fault.empty()) {
        // The channel can no longer acknowledge a cancel. Retire deferred
        // calls and pins now. Active wait_for frames own their pending slots
        // until they unwind and must keep their iterators valid.
        cancelled_.clear();
        cancelling_events_.clear();
        active_.clear();
        sync_waits_.clear();
        deferred_.clear();
        queued_emits_.clear();
        queued_bytes_=0;
        auto dropped=std::move(emissions_);
        emissions_.clear();
        for (auto& [id,event]:dropped) finish_emission(std::move(event));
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
        if (transition::deliver(fault.empty(),outgoing_.contains(id))) {
            if (op=="ack") throw std::runtime_error("unexpected acknowledgement");
            advance(id,frame);
            return;
        }
        if (transition::late(fault.empty(),cancelled_.contains(id))) {
            cancelled_.erase(id);
            cancelling_events_.erase(id);
            if (op=="return") {
                const auto& value=frame.at("value");
                if (value.at("type")=="reference" && value.at("value").at("kind")=="future" &&
                    value.at("value").at("home")==false)
                    send({{"op","release"},{"reference",value.at("value").at("id")},{"count",1}});
                else refs_.decode(*this,value);
            }
            return;
        }
        if (auto it=emissions_.find(id); it!=emissions_.end()) {
            auto event=it->second;
            emissions_.erase(it);
            if (event.reference) send({{"op","release"},{"reference",event.reference},{"count",1}});
            if (op=="throw" && event.reading) event.reading->end(detail::Outcome::error);
            if (op=="throw") {
                auto error=RemoteError(frame.at("error"));
                if (event.row.empty()) std::cerr<<"rutis: "<<endpoint<<" refused "<<event.name<<": "<<error.what()<<'\n';
                else {
                    auto message="listener of "+event.name+" failed: "+error.what();
                    if (refs_.report) refs_.report(this,event.row,message);
                    std::cerr<<event.display<<": "<<message<<'\n';
                }
            }
            else if (op=="return") observe_event(event.row,event.display,event.name,frame.at("value"),std::move(event.reading));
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
        deferred_.erase(id);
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
    invoke_incoming(frame,id);
    // Filters and listener entry acknowledgements can re-enter receive().
    // Finish starting this session's emit before starting the next one.
    while (!starting_emit_ && !queued_emits_.empty() && fault.empty()) {
        auto next=std::move(queued_emits_.front());
        queued_emits_.pop_front();
        queued_bytes_-=next.bytes;
        auto key=text(next.frame,"id");
        if (active_.contains(key)) invoke_incoming(next.frame,key,&next.args);
    }
}
void Session::invoke_incoming(const Json& frame,const std::string& id,const Json* decoded) {
    if (frame.value("sync",false) && frame.value("awaited",true)) sync_waits_.insert(tag_+id);
    Json reply;
    try {
        Path path(frame,tag_,id);
        auto parent=inbound;
        // An unrelated incoming root is not a child of a request merely
        // because it was received by that request's pump.
        if (detached || chain.size()==1) parent=nullptr;
        Incoming call{*this,id,parent,{},&frame};
        struct Restore { Incoming* old; ~Restore(){inbound=old;} } restore{inbound};
        inbound=&call;
        bool invoke=frame.at("op")=="invoke";
        // Host dispatch and forwarded calls already resolve async results.
        if (frame.contains("settled") && (!supports("settled-invoke") ||
            (!invoke && frame.at("op")!="call") || !frame.at("settled").is_bool() || synchronous))
            throw std::runtime_error("invalid settled request");
        bool event=invoke && frame.at("target")=="" && frame.at("method")=="events.dispatch";
        Json result;
        if (invoke) {
            Json local;
            if (!decoded) {
                local=refs_.decode(*this,frame.at("args"));
                decoded=&local;
            }
            // Never hold an awaited callback or a control frame behind the
            // dispatch that needs its reply. Retain imports until delivery.
            bool emit=event && detached && decoded->at(0).at("mode")=="emit";
            if (emit && starting_emit_) {
                size_t bytes=frame.dump().size();
                if (queued_emits_.size()>=4096 || bytes>32u*1024*1024-queued_bytes_)
                    throw std::runtime_error("event dispatch backlog");
                queued_emits_.push_back({frame,std::move(local),bytes});
                queued_bytes_+=bytes;
                return;
            }
            struct Reset { bool& flag; bool old; ~Reset(){flag=old;} } reset{starting_emit_,starting_emit_};
            if (emit) starting_emit_=true;
            result=dispatch_(text(frame,"target"),text(frame,"method"),*decoded);
        } else result=refs_.forward(*this,frame);
        if (deferred_.contains(id)) return;
        bool none=result.is_null() && event;
        reply = {{"op","return"}, {"id",id}, {"value",none ? Json{{"type","undefined"}} : refs_.encode(*this,result)}};
    } catch (const RemoteError& e) {
        reply = {{"op","throw"}, {"id",id}, {"error",e.error}};
    } catch (const std::exception& e) {
        reply = {{"op","throw"}, {"id",id}, {"error",{{"name","BindingError"},{"message",e.what()}}}};
    }
    sync_waits_.erase(tag_+id);
    deferred_.erase(id);
    if (active_.erase(id)) {
        try {send(reply);} catch (const std::exception& e) {
            if (!fault.empty() || !reply.contains("value")) throw;
            send({{"op","throw"},{"id",id},{"error",{{"name","BindingError"},{"message",e.what()}}}});
        }
    } else if (reply.contains("value")) refs_.revoke(*this,reply.at("value"));
}
} // namespace rutis
