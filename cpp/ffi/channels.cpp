#include "pipe.hpp"

namespace rutis::ffi {
namespace {
struct Queues {
    std::mutex lock;
    std::condition_variable wake;
    std::deque<std::string> data[2];
    size_t used[2]{};
    std::string kind,reason;
};
struct Memory final : Pipe {
    std::shared_ptr<Queues> queues;
    unsigned side;
    Memory(std::shared_ptr<Queues> q,unsigned index):queues(std::move(q)),side(index) {}
    ~Memory() override {close();}
    void end(const std::string& kind,const std::string& reason) override {
        std::lock_guard guard(queues->lock);
        if (!queues->kind.empty()) return;
        queues->kind=kind;
        queues->reason=reason;
        queues->wake.notify_all();
    }
    bool send(const std::string& message,Clock::time_point deadline) override {
        constexpr size_t budget=256ull*1024*1024;
        if (message.size()>budget) invalid("message exceeds memory channel capacity");
        std::unique_lock guard(queues->lock);
        auto& queue=queues->data[1-side];
        auto& size=queues->used[1-side];
        auto available=[&]{return !queues->kind.empty() || (queue.size()<4096 && size<=budget-message.size());};
        if (!available() && !queues->wake.wait_until(guard,deadline,available)) return false;
        if (!queues->kind.empty()) throw Fault(4001,"channel closed");
        queue.push_back(message);
        size+=message.size();
        queues->wake.notify_all();
        return true;
    }
    Read read(std::string& out,Clock::time_point deadline) override {
        std::unique_lock guard(queues->lock);
        auto& queue=queues->data[side];
        auto ready=[&]{return !queues->kind.empty() || !queue.empty();};
        if (!ready() && !queues->wake.wait_until(guard,deadline,ready)) return Read::empty;
        if (queue.empty()) {
            if (queues->kind=="rejected") throw Fault(4002,"channel rejected: "+queues->reason);
            if (queues->kind=="replaced") throw Fault(4001,"channel replaced");
            return Read::end;
        }
        out=std::move(queue.front());
        queues->used[side]-=out.size();
        queue.pop_front();
        queues->wake.notify_all();
        return Read::data;
    }
};
struct HostEnd final : Pipe {
    std::shared_ptr<Channel> channel;
    explicit HostEnd(std::shared_ptr<Channel> item):channel(std::move(item)) {}
    ~HostEnd() override {close();}
    void end(const std::string& kind,const std::string& reason) override {channel->end(kind,reason);}
    bool send(const std::string& msg,Clock::time_point deadline) override {
        do {
            if (channel->receive(msg,remaining(deadline))) return true;
            if (!channel->closed().empty()) throw Fault(4001,"channel closed");
        } while (Clock::now()<deadline);
        return false;
    }
    Read read(std::string& out,Clock::time_point deadline) override {
        do {
            if (channel->take(out,remaining(deadline))) return Read::data;
            auto kind=channel->closed();
            if (kind=="rejected") throw Fault(4002,"channel rejected: "+channel->reason());
            if (kind=="replaced") throw Fault(4001,"channel replaced");
            if (!kind.empty()) return Read::end;
        } while (Clock::now()<deadline);
        return Read::empty;
    }
    static Delay remaining(Clock::time_point deadline) {
        return std::clamp(std::chrono::ceil<Delay>(deadline-Clock::now()),0ms,1000ms);
    }
};
void write_length(std::string& data,size_t size) {
    for (unsigned i=0;i<4;++i) data+=char(size>>(8*i));
}
size_t read_length(const uint8_t* ptr) {
    size_t n=0;
    for (unsigned i=0;i<4;++i) n|=size_t(ptr[i])<<(8*i);
    return n;
}
int batch(uint64_t id,uint64_t timeout,size_t frames,size_t budget,RutisBytes* out,bool attempt) {
    if (!out) invalid("missing batch result");
    *out={};
    auto p=find<Pipe>(id);
    std::lock_guard guard(p->reader);
    std::string message,packed;
    auto state=p->take(message,until(timeout));
    if (state==Read::end) return 1;
    if (state==Read::empty && !attempt) throw Fault(4005,"receive timeout");
    for (size_t count=0;state==Read::data;) {
        write_length(packed,message.size());
        packed+=message;
        if (++count>=frames || packed.size()>=budget) break;
        try {state=p->take(message,Clock::now());}
        catch(const Fault& e) {if (e.code==4001 || e.code==4002) break; throw;}
    }
    *out=owned_bytes(packed);
    return 0;
}
}
void Pipe::write(const std::string& message) {
    if (!send(message,Clock::now()+30s)) throw Fault(4005,"send timeout");
}
Read Pipe::take(std::string& message,Clock::time_point deadline) {
    if (!saved) return read(message,deadline);
    message=std::move(*saved); saved.reset();
    return Read::data;
}
Endpoint channel_end(std::shared_ptr<Channel> channel){return std::make_shared<HostEnd>(std::move(channel));}
Ends memory_pair(){
    auto queues=std::make_shared<Queues>();
    return {std::make_shared<Memory>(queues,0),std::make_shared<Memory>(queues,1)};
}
size_t ring_capacity(const Json& params) {
    auto cap=option(params,"ringCapacity",1024*1024);
    if (cap<64 || cap>256ull*1024*1024 || (cap & (cap-1))) invalid("ringCapacity must be a power of two between 64 and 268435456");
    return cap;
}
Json channels(uint64_t id,const std::string& op,const Json& p) {
    if (op=="channel.close") {
        auto kind=p.value("kind","done");
        if (kind!="done" && kind!="replaced" && kind!="rejected") invalid("invalid channel close kind");
        auto why=p.contains("reason") && !p.at("reason").is_null()?p.at("reason").text():"";
        if (kind=="rejected" && why.empty()) invalid("missing rejection reason");
        find<Pipe>(id)->end(kind,why);
        return {{"closed",true}};
    }
    if (id) throw Fault(1003,"expected the global handle");
    if (op=="channel.shmCreate") return shared_create(ring_capacity(p));
    if (op=="channel.shmAttach") return {{"channel",std::to_string(add(shared_attach(p)))}};
    if (op!="channel.memoryPair" && op!="channel.shmPair") throw Fault(1001,"unknown operation "+op);
    auto pair=op=="channel.shmPair"?shared_pair(ring_capacity(p)):memory_pair();
    auto left=add(pair.first);
    try {return {{"left",std::to_string(left)},{"right",std::to_string(add(pair.second))}};}
    catch (...) {drop(left);throw;}
}
} // namespace rutis::ffi

using namespace rutis::ffi;
extern "C" {
int32_t rutis_channel_send(uint64_t id,const uint8_t* ptr,size_t len,RutisError** error) {
    return protect(error,-1,[&]{
        auto p=find<Pipe>(id);
        std::lock_guard guard(p->writer);
        p->write(bytes(ptr,len));
        return 0;
    });
}
int32_t rutis_channel_send_batch(uint64_t id,const uint8_t* ptr,size_t len,size_t* count,RutisError** error) {
    return protect(error,-1,[&]{
        if ((!ptr && len) || !count) invalid("invalid packed batch");
        *count=0;
        auto p=find<Pipe>(id);
        for (size_t pos=0;pos<len;) {
            if (len-pos<4 || read_length(ptr+pos)>len-pos-4) invalid("truncated packed frame");
            pos+=4+read_length(ptr+pos);
        }
        std::lock_guard guard(p->writer);
        for (size_t pos=0;pos<len;) {
            auto n=read_length(ptr+pos);
            p->write(bytes(ptr+pos+4,n));
            ++*count;
            pos+=n+4;
        }
        return 0;
    });
}
int32_t rutis_channel_recv(uint64_t id,uint64_t timeout,RutisBytes* out,RutisError** error) {
    return protect(error,-1,[&]{
        if (!out) invalid("missing frame result");
        *out={};
        auto p=find<Pipe>(id);
        std::lock_guard guard(p->reader);
        std::string data;
        auto state=p->take(data,until(timeout));
        if (state==Read::end) return 1;
        if (state==Read::empty) throw Fault(4005,"receive timeout");
        *out=owned_bytes(data);
        return 0;
    });
}
int32_t rutis_channel_recv_into(uint64_t id,uint64_t timeout,uint8_t* dst,size_t cap,size_t* len,RutisError** error) {
    return protect(error,-1,[&]{
        if (!len || (!dst && cap)) invalid("invalid receive buffer");
        *len=0;
        auto p=find<Pipe>(id);
        std::lock_guard guard(p->reader);
        std::string data;
        auto state=p->take(data,until(timeout));
        if (state==Read::end) return 1;
        if (state==Read::empty) throw Fault(4005,"receive timeout");
        try {copy_result(data,dst,cap,len);}
        catch (...) {p->saved=std::move(data);throw;}
        return 0;
    });
}
int32_t rutis_channel_recv_batch(uint64_t id,uint64_t timeout,size_t n,size_t bytes,RutisBytes* out,RutisError** error) {
    return protect(error,-1,[&]{return batch(id,timeout,n,bytes,out,false);});
}
int32_t rutis_channel_try_recv_batch(uint64_t id,size_t n,size_t bytes,RutisBytes* out,RutisError** error) {
    return protect(error,-1,[&]{return batch(id,0,n,bytes,out,true);});
}
}
