#include "loader.hpp"
#include <algorithm>
#include <condition_variable>
#include <mutex>

namespace rutis {
namespace detail {
// Only the two bounded mailboxes cross threads. Neither carries a Host,
// Session, callback or a pointer into a plugin generation.
struct ChannelState {
    mutable std::mutex lock;
    std::condition_variable signal;
    std::deque<std::string> inbound;
    std::deque<Transfer> outbound;
    size_t incoming=0,outgoing=0;
    static constexpr size_t queue_bytes=256ull*1024*1024;
    const size_t limit;
    std::string kind,reason;
    ChannelState(const std::string& local,size_t maximum)
        :limit(maximum ? maximum : queue_bytes) {
        auto hello=Session::hello(local);
        if (hello.size()>limit) throw std::invalid_argument("bad-argument: maxMessage cannot fit hello");
        message_slice(local+"18446744073709551615",limit);
        send({std::move(hello),{}});
    }
    bool push(const std::string& data,Millis timeout) {
        if (data.size()>limit || data.size()>queue_bytes) {
            close("rejected","frame-too-large");
            throw std::length_error("message exceeds maxMessage");
        }
        std::unique_lock guard(lock);
        auto space=[&]{return !kind.empty() || (inbound.size()<64 && incoming<=queue_bytes-data.size());};
        if (!space() && (timeout.count()<=0 || !signal.wait_for(guard,timeout,space))) return false;
        if (!kind.empty()) return false;
        inbound.push_back(data);
        incoming+=data.size();
        return true;
    }
    bool ready() const {
        std::lock_guard guard(lock);
        return !inbound.empty() || !kind.empty();
    }
    bool read(std::string& out) {
        std::lock_guard guard(lock);
        if (!kind.empty()) throw std::runtime_error("channel ended: "+kind);
        if (inbound.empty()) return false;
        out=std::move(inbound.front());
        inbound.pop_front();
        incoming-=out.size();
        signal.notify_all();
        return true;
    }
    void send(Transfer data) {
        std::lock_guard guard(lock);
        if (!kind.empty()) throw std::runtime_error("channel ended: "+kind);
        if (!data.slice && data.bytes.size()>limit) throw std::length_error("message exceeds maxMessage");
        if (outbound.size()>=4096 || data.bytes.size()>queue_bytes-outgoing)
            throw std::runtime_error("channel send backlog");
        outbound.push_back(std::move(data));
        outgoing+=outbound.back().bytes.size();
        signal.notify_all();
    }
    bool take(std::string& out,Millis timeout) {
        std::unique_lock guard(lock);
        auto available=[&]{return !kind.empty() || !outbound.empty();};
        if (!available() && (timeout.count()<=0 || !signal.wait_for(guard,timeout,available))) return false;
        if (outbound.empty()) return false;
        auto& next=outbound.front();
        auto size=next.bytes.size();
        out=next.next();
        if (next.offset>=size) {
            outgoing-=size;
            outbound.pop_front();
        }
        return true;
    }
    void close(const std::string& why,const std::string& text={}) {
        std::lock_guard guard(lock);
        if (!kind.empty()) return;
        reason=text;
        kind=why;
        inbound.clear(); outbound.clear(); incoming=outgoing=0;
        signal.notify_all();
    }
    std::string closed() const {
        std::lock_guard guard(lock);
        return kind;
    }
    std::string error() const {
        std::lock_guard guard(lock);
        return reason;
    }
};
struct CustomLink {
    std::shared_ptr<ChannelState> state;
    std::string route;
    Key owner{};
    std::shared_ptr<Json> far;
    std::weak_ptr<std::string> deferred;
    bool attached=false,sending=false,notified=false;
    Clock::time_point deadline=Clock::now()+30s;
};
class ChannelTransport final : public Transport {
    std::shared_ptr<ChannelState> state;
public:
    explicit ChannelTransport(std::shared_ptr<ChannelState> s):state(std::move(s)) {}
    size_t max_message() const override {return state->limit;}
    void send_line(const std::string& line) override {state->send({line,{}});}
    void send_chunks(Transfer data) override {state->send(std::move(data));}
    bool read_line(std::string& out,Millis) override {return state->read(out);}
    bool ready() const override {return state->ready();}
    void close_session(unsigned status) noexcept override {
        try {state->close(status==4002?"replaced":status==1000?"done":"rejected");}
        catch (...) {}
    }
};
} // namespace detail

Channel::Channel(std::shared_ptr<ChannelState> state):state_(std::move(state)) {}
Channel::~Channel() {try {end();} catch (...) {}}
bool Channel::receive(const std::string& data,Millis wait) const {return state_->push(data,wait);}
bool Channel::take(std::string& data,Millis wait) const {return state_->take(data,wait);}
std::string Channel::closed() const {return state_->closed();}
std::string Channel::reason() const {return state_->error();}
namespace {
void end_channel(ChannelState& state,const std::string& kind,const std::string& reason) {
    if (kind!="done" && kind!="replaced" && kind!="rejected")
        throw std::invalid_argument("bad-argument: invalid close kind");
    if (kind=="rejected" && reason.empty()) throw std::invalid_argument("bad-argument: rejection requires a reason");
    state.close(kind,reason);
}
}
void Channel::end(std::string kind,std::string reason) const {end_channel(*state_,kind,reason);}

void Host::channel_route(std::string route) {
    auto& current=impl_->project_state.current;
    if (impl_->nodes.reserved.contains(route)) return;
    if (route.empty() || route.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=route.npos ||
        current.routes.contains(route) || current.placements.contains(route) || impl_->registry.contains(route))
        throw std::invalid_argument("invalid or duplicate channel route: "+route);
    impl_->nodes.reserved.insert(route);
    if (!current.file.empty()) current.routes[route].custom=true;
}
std::shared_ptr<Channel> Host::open_channel(const std::string& route,size_t maximum) {
    auto& project=impl_->project_state.current;
    if (project.file.empty()) throw std::logic_error("load a project before opening a channel");
    if (impl_->nodes.channels.size()>=256) throw std::runtime_error("too many channels");
    auto link=std::make_shared<CustomLink>();
    link->route=route;
    link->state=std::make_shared<ChannelState>(project.document.value("id","host"),maximum);
    channel_route(route);
    auto client=std::shared_ptr<Channel>(new Channel(link->state));
    impl_->nodes.channels.emplace(++impl_->serial,link);
    return client;
}

Json Host::Impl::open_channel(Session& source,const Lease& lease,const Json& args) {
    auto& plan=project_state.staging ? *project_state.staging : project_state.current;
    auto route=lease.ctx.id();
    if (!lease.ctx.active() || !lease.ctx.has(lease.name) || !plan.routes.contains(route) ||
        !plan.routes.at(route).custom || nodes.reserved.contains(route) ||
        wire_state.live.at({&source,lease.row}).ending)
        throw std::runtime_error("declare rutis/sessions in inject");
    if (nodes.channels.size()>=256) throw std::runtime_error("too many channels");
    if (args.empty() || args.size()>2) throw std::invalid_argument("bad-argument: expected far and optional options");
    size_t limit=0;
    if (args.size()==2 && !args.at(1).is_null()) {
        auto& opts=args.at(1);
        if (!opts.is_object()) throw std::invalid_argument("bad-argument: expected options");
        if (opts.contains("maxMessage")) {
            const auto& v=opts.at("maxMessage");
            if (!v.is_number_integer() || v.get<double>()<=0 || v.get<double>()>9007199254740991.)
                throw std::invalid_argument("bad-argument: maxMessage must be a positive integer");
            limit=v.get<uint64_t>();
        }
    }
    auto far=args.at(0);
    if (far.is_object()) {
        if (!far.contains("send") || !far.contains("close"))
            throw std::invalid_argument("bad-argument: far needs send and close");
        far=Json{{"send",far.at("send")},{"close",far.at("close")}};
    }
    auto link=std::make_shared<CustomLink>();
    link->route=route;
    link->owner={&source,lease.row};
    link->state=std::make_shared<ChannelState>(plan.document.value("id","host"),limit);
    auto& refs=wire_state.refs;
    link->far=refs.hold(far);
    std::weak_ptr<ChannelState> weak=link->state;
    std::weak_ptr<CustomLink> owner=link;
    auto receive=refs.peer_callback([this,weak,owner](Session& peer,const Json& values) -> Json {
        auto state=weak.lock();
        if (!state || !state->closed().empty()) throw std::runtime_error("channel ended");
        const auto& value=values.at(0);
        if (value.type_tag()!="bytes") throw std::invalid_argument("bad-argument: receive expects bytes");
        auto data=message_bytes(value.payload().text(),state->limit);
        auto item=owner.lock();
        if (!item || wire_state.refs.stopping || bus.closing) throw std::runtime_error("channel ended");
        if (!item->deferred.expired()) throw std::runtime_error("await the pending channel receive");
        if (!state->push(data,0ms)) {
            // Attachment runs after the pending transaction. Queueing an
            // acknowledgement it must await would deadlock that transaction.
            if (!item->attached && project_state.changing)
                throw std::runtime_error("channel capacity exceeded before attach");
            auto pending=std::make_shared<std::string>(std::move(data));
            item->deferred=pending;
            peer.defer_reply(pending->size(),[weak,pending] {
                auto target=weak.lock();
                if (!target || !target->closed().empty()) throw std::runtime_error("channel ended");
                return target->push(*pending,0ms);
            });
        }
        return nullptr;
    });
    auto end=refs.callback([weak](const Json& values) -> Json {
        if (auto state=weak.lock()) {
            const auto& why=values.at(0);
            end_channel(*state,why.at("kind").text(),why.value("reason",""));
        }
        return nullptr;
    });
    nodes.channels.emplace(++serial,link);
    return {{"receive",receive},{"end",end}};
}

// A send callback can itself deliver a message or end the channel. One
// outstanding send per link preserves ordering without blocking the pump.
void Host::Impl::flush_channels() {
    for (auto it=nodes.channels.begin();it!=nodes.channels.end();) {
        auto link=it->second;
        auto state=link->state;
        auto kind=state->closed();
        if (kind.empty() && !link->attached && Clock::now()>=link->deadline) {
            state->close("rejected","hello timed out");
            kind="rejected";
        }
        if (!kind.empty()) {
            it=nodes.channels.erase(it);
            if (link->far && !link->notified) {
                link->notified=true;
                Json why={{"kind",kind}};
                if (kind=="rejected") why["reason"]=state->error();
                try {
                    wire_state.refs.method_async(*link->far,"close",Json::array({why}),false,
                        {[]{return false;},[](Json,std::exception_ptr){}});
                } catch (const std::exception&) {}
            }
            continue;
        }
        ++it;
        if (!link->far || link->sending) continue;
        std::string message;
        if (!state->take(message,0ms)) continue;
        link->sending=true;
        std::weak_ptr<CustomLink> target=link;
        try {
            Json bytes=Json::typed("bytes",message_base64(message));
            wire_state.refs.method_async(*link->far,"send",Json::array({bytes}),false,
                {[target]{return target.expired();},[target](Json,std::exception_ptr error) {
                    if (auto item=target.lock()) {
                        item->sending=false;
                        if (error) item->state->close("rejected","far.send failed");
                    }
                }});
        } catch (const std::exception&) {state->close("rejected","far.send failed");}
    }
}
void Host::Impl::accept_channels() {
    // Mounting a leaf can pump other sessions, including a concurrent end.
    std::vector<std::shared_ptr<CustomLink>> ready;
    for (auto& [id,link] : nodes.channels)
        if (!link->attached && link->state->ready()) ready.push_back(link);
    for (auto& link : ready) {
        auto& state=link->state;
        if (link->attached || !state->closed().empty()) continue;
        try {
            std::string hello;
            if (!state->read(hello)) continue;
            link->attached=true;
            attach({link->route,std::move(hello),{},std::make_unique<ChannelTransport>(state)});
        } catch (const std::exception& e) {state->close("rejected",e.what());}
    }
    flush_channels();
}
void Host::Impl::close_channels(Session* session,const std::string& row) {
    for (auto& [id,link] : nodes.channels)
        if (!session || link->owner==Key{session,row}) link->state->close("done");
    flush_channels();
}
} // namespace rutis
