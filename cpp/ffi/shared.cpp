#include "pipe.hpp"
#include "local.hpp"
#include <new>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace rutis::ffi {
namespace {
[[noreturn]] void failed(const char* what) {throw Fault(4004,what);}
#ifdef _WIN32
using Handle=HANDLE;
constexpr Handle none=nullptr;
uint64_t number_of(Handle h) {return reinterpret_cast<uintptr_t>(h);}
Handle handle(uint64_t n) {return reinterpret_cast<Handle>(uintptr_t(n));}
void release(Handle h) {if (h) CloseHandle(h);}
Handle duplicate(Handle source) {
    Handle out{};
    auto me=GetCurrentProcess();
    if (!DuplicateHandle(me,source,me,&out,0,FALSE,DUPLICATE_SAME_ACCESS)) failed("cannot duplicate mapping handle");
    return out;
}
#else
using Handle=int;
constexpr Handle none=-1;
uint64_t number_of(Handle h) {return uint64_t(h);}
Handle handle(uint64_t n) {
    if (n>INT32_MAX) failed("invalid descriptor");
    return static_cast<int>(n);
}
void release(Handle h) {if (h>=0) ::close(h);}
Handle duplicate(Handle source) {
    auto fd=fcntl(source,F_DUPFD_CLOEXEC,3);
    if (fd<0) failed("cannot duplicate shared channel descriptor");
    return fd;
}
#endif
struct Handles {
    Handle region=none,send=none,recv=none;
    Handles()=default;
    Handles(const Handles&)=delete;
    ~Handles() {release(region);release(send);release(recv);}
    void detach() {region=send=recv=none;}
    void signal() const {
#ifdef _WIN32
        SetEvent(send);
#else
        char byte=1;
        int flags=MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
        flags|=MSG_NOSIGNAL;
#endif
        (void)::send(send,&byte,1,flags);
#endif
    }
    bool wait(Clock::time_point deadline) const {
        auto t=std::clamp(std::chrono::ceil<Delay>(deadline-Clock::now()),0ms,25ms).count();
#ifdef _WIN32
        if (WaitForSingleObject(recv,static_cast<DWORD>(t))==WAIT_FAILED) failed("invalid wake event");
#else
        pollfd fd{recv,POLLIN,0};
        int result=poll(&fd,1,static_cast<int>(t));
        if (result<0 && errno!=EINTR) failed("shared wake failed");
        if (result>0) {
            char buf[256];
            auto n=::recv(recv,buf,sizeof(buf),MSG_DONTWAIT);
            if (!n || (fd.revents&(POLLHUP|POLLERR|POLLNVAL))) return false;
        }
#endif
        return true;
    }
};
// The protocol is internal to this binding. A creator hands the three owned
// descriptors to exactly one peer. Both rings have one writer and one reader.
// Process-local mutexes serialize calls, release/acquire publishes the bytes.
static_assert(std::atomic<uint32_t>::is_always_lock_free);
struct alignas(64) Ring {
    std::atomic<uint32_t> head{0},tail{0};
};
constexpr uint32_t magic=0x43545231;
struct Header {
    uint32_t signature=magic,capacity=0;
    std::atomic<uint32_t> claimed{0},terminal{0};
    char reason[1024]{};
    Ring ring[2];
};
struct Mapping {
    Header* header=nullptr;
    size_t size=0;
    ~Mapping(){reset();}
    void reset() {
        if (!header) return;
#ifdef _WIN32
        UnmapViewOfFile(header);
#else
        munmap(header,size);
#endif
        header=nullptr;
    }
    void view(Handle fd,size_t bytes) {
        reset();
#ifdef _WIN32
        auto ptr=MapViewOfFile(fd,FILE_MAP_ALL_ACCESS,0,0,bytes);
        if (!ptr) failed("cannot map shared rings");
#else
        struct stat info{};
        if (fstat(fd,&info)<0 || info.st_size<0 || size_t(info.st_size)<bytes)
            failed("truncated shared channel");
        auto ptr=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        if (ptr==MAP_FAILED) failed("cannot map shared rings");
#endif
        header=static_cast<Header*>(ptr);
        size=bytes;
    }
};
struct Shared final : Pipe {
    Handles handles;
    Mapping mapping;
    unsigned side=0;
    uint32_t capacity=0;
    bool connected=false;
    ~Shared() override {if (connected) close();}
    void create(size_t n,Handles& peer) {
        capacity=uint32_t(n);
        size_t length=sizeof(Header)+2*n;
#ifdef _WIN32
        handles.region=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,DWORD(length),nullptr);
        handles.send=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        handles.recv=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!handles.region || !handles.send || !handles.recv) failed("cannot create shared channel");
        peer.recv=duplicate(handles.send);
        peer.send=duplicate(handles.recv);
#else
        auto name="/rt-"+local_image_id().substr(0,20);
        handles.region=shm_open(name.c_str(),O_RDWR|O_CREAT|O_EXCL,0600);
        if (handles.region<0) failed("cannot create shared channel");
        if (shm_unlink(name.c_str())<0 || ftruncate(handles.region,off_t(length))<0)
            failed("cannot size shared rings");
        int sockets[2];
        if (socketpair(AF_UNIX,SOCK_STREAM,0,sockets)<0) failed("cannot create shared wake pair");
        handles.send=sockets[0];
        peer.send=sockets[1];
        for (auto h : {handles.region,handles.send,peer.send}) {
            if (fcntl(h,F_SETFD,FD_CLOEXEC)<0) failed("cannot protect shared descriptor");
        }
#ifdef SO_NOSIGPIPE
        int enabled=1;
        for (auto h : sockets) setsockopt(h,SOL_SOCKET,SO_NOSIGPIPE,&enabled,sizeof(enabled));
#endif
        handles.recv=duplicate(handles.send);
        peer.recv=duplicate(peer.send);
#endif
        peer.region=duplicate(handles.region);
        mapping.view(handles.region,length);
        new (mapping.header) Header();
        mapping.header->capacity=capacity;
        connected=true;
    }
    void attach(Handle region,Handle send,Handle recv) {
        if (region==none || send==none || recv==none || region==send || region==recv || send==recv)
            failed("invalid shared channel descriptors");
        // Validate before assuming ownership. Duplicate and close the imported
        // descriptors on success so they cannot leak into a child process.
        handles.region=duplicate(region);
        handles.send=duplicate(send);
        handles.recv=duplicate(recv);
        mapping.view(handles.region,sizeof(Header));
        capacity=mapping.header->capacity;
        if (mapping.header->signature!=magic || capacity<64 || capacity>256u*1024*1024 ||
            (capacity & (capacity-1))) failed("invalid shared channel header");
        mapping.view(handles.region,sizeof(Header)+2*capacity);
        uint32_t unused=0;
        if (!mapping.header->claimed.compare_exchange_strong(unused,1)) failed("shared peer already attached");
        side=1;
        connected=true;
        release(region);release(send);release(recv);
    }
    void end(const std::string& kind,const std::string& reason) override {
        auto& h=*mapping.header;
        uint32_t open=0;
        if (!h.terminal.compare_exchange_strong(open,1)) return;
        auto n=std::min(reason.size(),sizeof(h.reason)-1);
        std::memcpy(h.reason,reason.data(),n);
        h.reason[n]=0;
        h.terminal.store(kind=="done"?2:kind=="replaced"?3:4,std::memory_order_release);
        handles.signal();
    }
    void copy(unsigned idx,uint32_t offset,void* data,size_t size,bool writing) {
        if (!size) return;
        auto base=reinterpret_cast<char*>(mapping.header+1)+idx*capacity;
        offset&=capacity-1;
        auto first=std::min(size,size_t(capacity-offset));
        auto bytes=static_cast<char*>(data);
        if (writing) {
            std::memcpy(base+offset,bytes,first);
            std::memcpy(base,bytes+first,size-first);
        } else {
            std::memcpy(bytes,base+offset,first);
            std::memcpy(bytes+first,base,size-first);
        }
    }
    bool send(const std::string& data,Clock::time_point deadline) override {
        if (data.size()>capacity-4) throw Fault(4004,"message exceeds shared ring capacity");
        auto& h=*mapping.header;
        auto& q=h.ring[side];
        uint32_t size=uint32_t(data.size());
        for (;;) {
            if (h.terminal.load(std::memory_order_acquire)) throw Fault(4001,"channel closed");
            auto pos=q.tail.load(std::memory_order_relaxed);
            auto used=pos-q.head.load(std::memory_order_acquire);
            if (used>capacity) failed("corrupt shared ring position");
            if (size+4<=capacity-used) {
                copy(side,pos,&size,4,true);
                copy(side,pos+4,const_cast<char*>(data.data()),data.size(),true);
                q.tail.store(pos+size+4,std::memory_order_release);
                handles.signal();
                return true;
            }
            if (Clock::now()>=deadline) return false;
            if (!handles.wait(deadline)) throw Fault(4001,"channel closed");
        }
    }
    Read read(std::string& out,Clock::time_point deadline) override {
        auto& h=*mapping.header;
        auto& q=h.ring[1-side];
        for (;;) {
            auto pos=q.head.load(std::memory_order_relaxed);
            auto used=q.tail.load(std::memory_order_acquire)-pos;
            if (used) {
                if (used>capacity || used<4) failed("corrupt shared ring position");
                uint32_t size=0;
                copy(1-side,pos,&size,4,false);
                if (size>used-4) failed("corrupt shared frame");
                out.resize(size);
                copy(1-side,pos+4,out.data(),size,false);
                q.head.store(pos+size+4,std::memory_order_release);
                handles.signal();
                return Read::data;
            }
            auto closed=h.terminal.load(std::memory_order_acquire);
            if (closed==4) throw Fault(4002,"channel rejected: "+std::string(h.reason,std::find(h.reason,h.reason+sizeof(h.reason),0)));
            if (closed==3) throw Fault(4001,"channel replaced");
            if (closed==2) return Read::end;
            if (Clock::now()>=deadline) return Read::empty;
            if (!handles.wait(deadline) && !h.terminal.load()) return Read::end;
        }
    }
};
} // namespace
Ends shared_pair(size_t size) {
    Handles peer;
    auto left=std::make_shared<Shared>(),right=std::make_shared<Shared>();
    left->create(size,peer);
    right->attach(peer.region,peer.send,peer.recv);
    peer.detach();
    return {left,right};
}
Json shared_create(size_t size) {
    Handles peer;
    auto host=std::make_shared<Shared>();
    host->create(size,peer);
    auto handle=add(host);
    try {
        Json result={{"hostChannel",std::to_string(handle)},{"shmFd",number_of(peer.region)},
                     {"peerSendWakeFd",number_of(peer.send)},{"peerRecvWakeFd",number_of(peer.recv)}};
        peer.detach();
        return result;
    } catch (...) {drop(handle);throw;}
}
Endpoint shared_attach(const Json& params) {
    auto peer=std::make_shared<Shared>();
    peer->attach(handle(number(params.at("shmFd"))),handle(number(params.at("sendWakeFd"))),
                 handle(number(params.at("recvWakeFd"))));
    return peer;
}
} // namespace rutis::ffi
