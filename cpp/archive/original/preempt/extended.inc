// Extended FTLC Windows backend. The runtime hook is installed only on
// scheduler lanes. An ordinary caller retains the original Win32 behavior.
#include <cstring>
#include <mutex>
extern "C" void __ftl_rutis_extend(long(*)(int,void*,void*,long,long));
extern "C" int __ftl_rutis_gate(int);
extern "C" int __ftl_rutis_sleep(long);
#define EXT(dll,api) extern "C" __attribute__((import_module(dll),import_name(#api)))
EXT("kernel32.dll",SetFilePointerEx) int ext_seek(void*,long,long*,unsigned);
EXT("kernel32.dll",MultiByteToWideChar) int ext_wide(unsigned,unsigned,const char*,int,unsigned short*,int);
EXT("kernel32.dll",WaitForSingleObject) unsigned ext_wait(void*,unsigned);
EXT("kernel32.dll",ReleaseMutex) int ext_release_mutex(void*);
EXT("kernel32.dll",TryAcquireSRWLockExclusive) unsigned ext_try_ex(void*);
EXT("kernel32.dll",TryAcquireSRWLockShared) unsigned ext_try_sh(void*);
EXT("kernel32.dll",AcquireSRWLockExclusive) void ext_ex(void*);
EXT("kernel32.dll",AcquireSRWLockShared) void ext_sh(void*);
EXT("kernel32.dll",ReleaseSRWLockExclusive) void ext_rel_ex(void*);
EXT("kernel32.dll",ReleaseSRWLockShared) void ext_rel_sh(void*);
EXT("kernel32.dll",TryEnterCriticalSection) int ext_try_cs(void*);
EXT("kernel32.dll",EnterCriticalSection) void ext_cs(void*);
EXT("kernel32.dll",LeaveCriticalSection) void ext_leave(void*);
EXT("kernel32.dll",TrySubmitThreadpoolCallback) int ext_submit(void*,void*,void*);
EXT("ws2_32.dll",GetAddrInfoExW) int ext_dns(const unsigned short*,const unsigned short*,unsigned,void*,void*,void*,void*,void*,void*,void**);
EXT("ws2_32.dll",GetAddrInfoExOverlappedResult) int ext_dns_result(void*);
EXT("ws2_32.dll",GetAddrInfoExCancel) int ext_cancel_dns(void**);
EXT("ws2_32.dll",FreeAddrInfoExW) void ext_free_dns(void*);
EXT("ws2_32.dll",WSAEventSelect) int ext_select(void*,void*,int);
EXT("ws2_32.dll",WSAEnumNetworkEvents) int ext_events(void*,void*,void*);
EXT("ws2_32.dll",ioctlsocket) int ext_ioctl(void*,unsigned,unsigned*);
EXT("ws2_32.dll",connect) int ext_connect(void*,const void*,int);
EXT("ws2_32.dll",accept) long ext_accept(void*,void*,int*);
EXT("winsqlite3.dll",sqlite3_exec) int ext_exec(void*,const char*,void*,void*,void*);
EXT("winsqlite3.dll",sqlite3_step) int ext_step(void*);
#undef EXT

#ifdef RUTIS_FTLC_ADAPTIVE
#define PF(name) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#name)))
PF(GetFileSizeEx) int pf_size(void*,long*);
PF(CreateFileMappingW) void* pf_map(void*,void*,unsigned,unsigned,unsigned,void*);
PF(MapViewOfFile) void* pf_view(void*,unsigned,unsigned,unsigned,size_t);
PF(UnmapViewOfFile) int pf_unmap(void*);
PF(GetCurrentProcess) void* pf_process();
#undef PF
extern "C" __attribute__((import_module("kernelbase.dll"),import_name("PrefetchVirtualMemory")))
int pf_hint(void*,size_t,void*,unsigned);
namespace rutis::detail {
namespace {
std::atomic_bool prefetching{false};
std::atomic_uint64_t hints_sent{0};
constexpr long read_window=4*1024*1024;
struct ReadHint {void* handle;long offset;Ticket finished;};
void read_ahead(void* h,long pos,long bytes) {
    struct Stream {void* handle=nullptr;long expected=0,limit=0;};
    static thread_local Stream stream;
    if (stream.handle!=h || stream.expected!=pos || bytes<16384) {
        stream.handle=h;
        stream.expected=pos+bytes;
        stream.limit=0;
        return;
    }
    stream.expected=pos+bytes;
    if (pos<stream.limit) return;
    static auto entry=export_address(module_handle(nullptr),"rutis_read_hint");
    if (!entry || prefetching.exchange(true)) return;
    ReadHint hint{h,pos & ~65535L};
    stream.limit=hint.offset+read_window;
    if (ext_submit(entry,&hint,nullptr)) park_io(hint.finished,false);
    prefetching=false;
}
}
}
extern "C" __attribute__((export_name("rutis_read_hint"))) void rutis_read_hint(void*,void* arg) {
    using namespace rutis::detail;
    auto* hint=static_cast<ReadHint*>(arg);
    long size=0;
    if (pf_size(hint->handle,&size) && size-hint->offset>=524288) {
        auto mapping=pf_map(hint->handle,nullptr,2,0,0,nullptr);
        if (mapping) {
            size_t n=std::min(size-hint->offset,read_window);
            auto view=pf_view(mapping,4,unsigned(hint->offset>>32),unsigned(hint->offset),n);
            if (view) {
                struct Range {void* start;size_t length;} range{view,n};
                if (pf_hint(pf_process(),1,&range,0)) ++hints_sent;
                pf_unmap(view);
            }
            io_close(mapping);
        }
    }
    hint->finished.done=true;
    fiber_io_wake();
}
#endif
namespace rutis::detail {
namespace {
std::atomic_uint64_t ext_count[14]{};
enum {PipeRead,PipeWrite,FileRead,FileWrite,FileSeek,Resolve,Connect,Accept,Append,
      NativeLock,Foreign,Deferred,Queued,Failed};
bool managed_job() {return current && current->managed;}
bool stopping_io() {return current->cancel && current->cancel->load();}

// Use a wait registration only for operations that actually went pending.
// Never release the stack or a native handle while its OVERLAPPED is live.
bool await_completion(void* event) {
#ifdef RUTIS_FTLC_ADAPTIVE
    if (ext_wait(event,0)==0) {++quick_completions;return true;}
    if (queued_jobs.load()) {
        suspend();
        if (ext_wait(event,0)==0) {++quick_completions;return true;}
    }
#endif
    Ticket ticket;
    if (!subscribe(ticket,event,~0u)) return false;
    ++ext_count[Deferred];
    ++pending_io;
    park_io(ticket,true);
    bool ready=ticket.done.load();
    io_unwatch(ticket.registration,ready ? nullptr : reinterpret_cast<void*>(-1LL));
    --pending_io;
    return ready;
}
void drain_event(void* event) {
    Ticket done;
    if (subscribe(done,event,~0u)) {
        park_io(done,false);
        io_unwatch(done.registration,nullptr);
    } else ext_wait(event,~0u);
}
long pipe_io(int op,void* handle,void* data,unsigned n) {
    Overlap o;
    o.event=io_event(nullptr,1,0,nullptr);
    if (!o.event) return -1;
    unsigned bytes=0;
    ++submissions;
    int ok=op==PipeRead ? io_read(handle,data,n,&bytes,&o) : io_write(handle,data,n,&bytes,&o);
    unsigned error=ok ? 0 : io_get_error();
    if (error==997) {
        if (!await_completion(o.event)) {
            ++cancelled_io;
            io_cancel(handle,&o);
            drain_event(o.event);
        }
        error=io_file_result(handle,&o,&bytes,0) ? 0 : io_get_error();
    }
    io_close(o.event);
    if (error) {io_error(error);return -1;}
    return bytes;
}
// dup and fcntl aliases share the same native file pointer. Serialize
// fetch/submit/commit, including explicit seeks. Hash collisions serialize
// unrelated handles but do not transfer the position between handles.
int synchronous_file(bool,void*,void*,unsigned,unsigned*,void* overlap=nullptr);
long sequential(int op,void* h,void* data,long n,long mode) {
    static std::mutex cursor[127];
    long position=0,result=-1;
    unsigned error=0;
    {
        std::lock_guard lock(cursor[(reinterpret_cast<uint64_t>(h)>>2)%127]);
        if (op==FileSeek) {
            if (ext_seek(h,n,&position,unsigned(mode))) return position;
            error=io_get_error();
        } else if (ext_seek(h,0,&position,1)) {
            auto* state=reinterpret_cast<long*>(mode);
            auto** slot=reinterpret_cast<void**>(state[0]);
            if (!*slot) {
                unsigned access=state[1]==2 ? 0xc0000000u : state[1] ? 0x40000000u : 0x80000000u;
                unsigned flags=0x40000000u;
#ifdef RUTIS_FTLC_ADAPTIVE
                if (!state[1]) flags|=0x08000000u; // FILE_FLAG_SEQUENTIAL_SCAN
#endif
                void* opened=io_reopen(h,access,7,flags);
                if (opened!=reinterpret_cast<void*>(-1LL)) *slot=opened;
            }
            void* event=nullptr;
#ifdef RUTIS_FTLC_ADAPTIVE
            // The cursor guard permits only one live request per handle.
            if (op==FileRead && state[1]==0) read_ahead(h,position,n);
            auto** ready=reinterpret_cast<void**>(state[2]);
            if (!*ready) *ready=io_event(nullptr,1,0,nullptr);
            else ++event_reuses;
            event=*ready;
#endif
            int got=*slot ? positioned(op!=FileRead,h,data,int(n),op==Append ? -1 : position,*slot,event) : -2;
            if (got==-2) {
                unsigned transferred=0;
                // Preserve append semantics even when ReOpenFile is denied.
                Overlap append;
                append.offset=~uint64_t(0);
                got=synchronous_file(op!=FileRead,h,data,unsigned(n),&transferred,
                                    op==Append ? &append : nullptr) ? int(transferred) : -1;
            }
            if (got<0) error=io_get_error();
            else if (op==FileRead && !got) return 0;
            else if (!ext_seek(h,op==Append ? 0 : position+got,nullptr,op==Append ? 2 : 0))
                error=io_get_error();
            else result=got;
        } else return -2;
    }
    // Service arrivals even when every transfer completes immediately.
#ifdef RUTIS_FTLC_ADAPTIVE
    if (result>0 && peer_ready()) suspend();
#else
    static thread_local unsigned burst=0;
    if (op!=FileSeek && result>0 && !(++burst%4)) suspend();
#endif
    if (error) io_error(error);
    return result;
}

struct Resolved {
    int flags=0,family=0,type=1,protocol=0;
    size_t size=0;
    void *canon=nullptr,*address=nullptr,*blob=nullptr;
    size_t blob_size=0;
    void* provider=nullptr;
    Resolved* next=nullptr;
};
static_assert(sizeof(Resolved)==72);
int lookup(const char* name,int family,Resolved** list) {
    unsigned short wide[1024]{};
    if (!ext_wide(65001,8,name,-1,wide,1024)) return 11001;
    Overlap o;
    o.event=io_event(nullptr,1,0,nullptr);
    if (!o.event) return 11002;
    Resolved hints{};
    hints.family=family;
    void* token=nullptr;
    int error=ext_dns(wide,nullptr,0,nullptr,&hints,list,nullptr,&o,nullptr,&token);
    if (error==997) {
        if (!await_completion(o.event)) {
            ++cancelled_io;
            if (token) ext_cancel_dns(&token);
            drain_event(o.event);
        }
        error=ext_dns_result(&o);
    }
    io_close(o.event);
    return error;
}
std::atomic_uint64_t cache_hits{0};
#if RUTIS_DNS_CACHE_MS > 0
struct Answer {
    char key[256]{};
    int family=0,count=0;
    int families[16]{};
    unsigned char data[16][16]{};
    Clock::time_point expiry{};
};
thread_local Answer recent;
#endif
long resolve(const char* name,long* args,int family) {
#if RUTIS_DNS_CACHE_MS > 0
    // Only cache complete, positive address sets, including their order
    // and family. Do not keep resolver storage or cache errors.
    if (recent.count && recent.family==family && recent.count<=args[2] &&
        !std::strcmp(name,recent.key) && Clock::now()<recent.expiry) {
        int count=recent.count;
        std::memcpy(reinterpret_cast<void*>(args[0]),recent.data,count*16);
        std::memcpy(reinterpret_cast<void*>(args[1]),recent.families,count*sizeof(int));
        ++cache_hits;
        if (peer_ready()) suspend();
        return count;
    }
#endif
    Resolved* list=nullptr;
    int error=lookup(name,family,&list);
    int n=0;
    auto* dst=reinterpret_cast<unsigned char*>(args[0]);
    auto* families=reinterpret_cast<int*>(args[1]);
    for (auto* p=error ? nullptr : list;p && n<args[2];p=p->next) {
        bool v6=p->family==23;
        if ((!v6 && p->family!=2) || !p->address || p->size<(v6 ? 24u : 8u)) continue;
        families[n]=v6 ? 10 : 2;
        std::memcpy(dst+16*n,static_cast<unsigned char*>(p->address)+(v6 ? 8 : 4),v6 ? 16 : 4);
        ++n;
    }
#if RUTIS_DNS_CACHE_MS > 0
    if (n>0 && n<args[2] && n<=16 && std::strlen(name)<sizeof(recent.key)) {
        std::strcpy(recent.key,name);
        recent.family=family;
        recent.count=n;
        for (int i=0;i<n;++i) {
            recent.families[i]=families[i];
            std::memset(recent.data[i],0,16);
            std::memcpy(recent.data[i],dst+i*16,families[i]==2 ? 4 : 16);
        }
        recent.expiry=Clock::now()+std::chrono::milliseconds(RUTIS_DNS_CACHE_MS);
    }
#endif
    if (list) ext_free_dns(list);
    return n;
}
// FTLC owns these blocking sockets. WSAEventSelect enables nonblocking
// mode. Remove the subscription before restoring the descriptor's mode.
long endpoint_operation(int op,void* socket,void* addr,long arg) {
    bool dial=op==Connect;
    int mask=dial ? 16 : 8;
    void* event=io_event(nullptr,1,0,nullptr);
    if (!event) return -1;
    if (ext_select(socket,event,mask)) {
        int error=io_last_error();
        io_close(event);
        io_set_error(error);
        return -1;
    }
    long result=-1;
    int error=0;
    for (;;) {
        result=dial ? long(ext_connect(socket,addr,int(arg))) : ext_accept(socket,addr,reinterpret_cast<int*>(arg));
        if (result!=-1) break;
        error=io_last_error();
        if (error!=10035) break;
        if (!await_completion(event)) {error=995;break;}
        int network[11]{};
        if (ext_events(socket,event,network)) {error=io_last_error();break;}
        error=network[dial ? 5 : 4];
        if (error) break;
        if (dial) {
            if (network[0]&mask) result=0;
            else error=10022;
            break;
        }
    }
    unsigned off=0;
    ext_select(socket,nullptr,0);
    ext_ioctl(socket,0x8004667e,&off);
    if (!dial && result!=-1) {
        // Accepted sockets inherit event associations and nonblocking mode.
        ext_select(reinterpret_cast<void*>(result),nullptr,0);
        ext_ioctl(reinterpret_cast<void*>(result),0x8004667e,&off);
    }
    io_close(event);
    if (result==-1) io_set_error(error);
    return result;
}
// WSAEventSelect allows one event association per socket. Queue calls by
// native socket, including dup aliases, without holding a mutex across I/O.
struct SocketTurn {
    void* socket;
    Ticket ready;
    SocketTurn* next=nullptr;
};
long endpoint(int op,void* socket,void* addr,long arg) {
    static std::mutex gate;
    static SocketTurn* head=nullptr;
    SocketTurn turn{socket};
    {
        std::lock_guard lock(gate);
        auto** link=&head;
        bool first=true;
        while (*link) {
            if ((*link)->socket==socket) first=false;
            link=&(*link)->next;
        }
        *link=&turn;
        turn.ready.done=first;
    }
    if (!turn.ready.done.load()) park_io(turn.ready,true);
    long result=-1;
    int error=995;
    if (!stopping_io()) {
        result=endpoint_operation(op,socket,addr,arg);
        if (result==-1) error=io_last_error();
    }
    bool wake=false;
    {
        std::lock_guard lock(gate);
        auto** link=&head;
        while (*link!=&turn) link=&(*link)->next;
        *link=turn.next;
        if (turn.ready.done.load())
            for (auto* p=turn.next;p;p=p->next) if (p->socket==socket) {
                p->ready.done=true;
                wake=true;
                break;
            }
    }
    if (wake) fiber_io_wake();
    if (result==-1) io_set_error(error);
#ifdef RUTIS_FTLC_ADAPTIVE
    else if (peer_ready()) suspend();
#else
    else suspend();
#endif
    return result;
}
// An inherited synchronous pipe cannot be upgraded to OVERLAPPED in
// place. Reserve foreign execution only for this compatibility path.
int synchronous_file(bool write,void* h,void* data,unsigned n,unsigned* out,void* overlap) {
    int ok=0;
    unsigned error=0;
    try {
        rutis::blocking([&]{
            ok=write ? io_write(h,data,n,out,overlap) : io_read(h,data,n,out,overlap);
            if (!ok) error=io_get_error();
        });
    } catch (...) {error=stopping_io() ? 995 : 8;}
    if (!ok) io_error(error);
    return ok;
}
long extended_io(int op,void* h,void* buf,long n,long aux) {
    if (!managed_job()) return -2;
    if (op<=Append) ++ext_count[op];
    if (stopping_io()) {
        if (op==Resolve) return 0;
        if (op==Connect || op==Accept) io_set_error(995);
        else io_error(995);
        return -1;
    }
    if (op==15 || op==16) {
        unsigned got=0;
        return synchronous_file(op==16,h,buf,unsigned(n),&got) ? long(got) : -1;
    }
    if (op<=PipeWrite) return pipe_io(op,h,buf,unsigned(n));
    if (op==Resolve) return resolve(static_cast<const char*>(h),static_cast<long*>(buf),int(n));
    if (op==Connect || op==Accept) return endpoint(op,h,buf,n);
    return sequential(op,h,buf,n,aux);
}
} // namespace
} // namespace rutis::detail
extern "C" uint64_t rutis_extended_count(int k) {
#ifdef RUTIS_FTLC_ADAPTIVE
    if (k==16) return rutis::detail::quick_completions.load();
    if (k==17) return rutis::detail::event_reuses.load();
    if (k==18) return rutis::detail::hints_sent.load();
    if (k==19) return rutis::detail::cache_hits.load();
#endif
    if (k==15) return rutis::detail::disk_waits.load();
    if (k==14) return rutis::detail::disk_pending.load();
    return k>=0 && k<14 ? rutis::detail::ext_count[k].load() : 0;
}

namespace rutis::detail {
namespace {
// Win32 critical sections are recursive by thread. Another fiber on this
// thread must not be mistaken for the holder during a recursive acquisition.
struct Held {
    void* address;
    Fiber* holder;
    unsigned depth;
    Held* next;
};
thread_local Held* held=nullptr;
bool try_critical(void* address) {
    for (Held* p=held;p;p=p->next) if (p->address==address) {
        if (p->holder!=current || !ext_try_cs(address)) return false;
        ++p->depth;
        return true;
    }
    if (!ext_try_cs(address)) return false;
    held=new Held{address,current,1,held};
    return true;
}
struct LockWait {
    void* address;
    Ticket ticket;
    LockWait* next=nullptr;
};
struct LockQueue {
    std::mutex mutex;
    LockWait* head=nullptr;
};
LockQueue& lock_queue() {
    static auto* queue=new LockQueue;
    return *queue;
}
void notify_release(void* address) {
    auto& q=lock_queue();
    bool wake=false;
    {
        std::lock_guard lock(q.mutex);
        for (auto* w=q.head;w;w=w->next) if (w->address==address) {
            w->ticket.done=true;
            wake=true;
        }
    }
    if (wake) fiber_io_wake();
}
bool try_lock(void* address,int kind) {
    if (kind==2) return try_critical(address);
    return (kind ? ext_try_sh(address) : ext_try_ex(address))&255;
}
void acquire_lock(void* address,int kind) {
    if (try_lock(address,kind)) return;
    auto& q=lock_queue();
    while (true) {
        LockWait w{address};
        {
            std::lock_guard lock(q.mutex);
            // Recheck under the same mutex used by the release path.
            if (try_lock(address,kind)) return;
            w.next=q.head;
            q.head=&w;
        }
        ++ext_count[NativeLock];
        // Uninstrumented native code can also release a lock. Retry on a
        // deadline in that case. Void APIs must never return without owning it.
        park_io(w.ticket,false,Clock::now()+std::chrono::milliseconds(12));
        {
            std::lock_guard lock(q.mutex);
            auto** link=&q.head;
            while (*link!=&w) link=&(*link)->next;
            *link=w.next;
        }
        if (try_lock(address,kind)) return;
    }
}
thread_local Held* owned_mutex=nullptr;
unsigned try_mutex(void* address) {
    for (Held* p=owned_mutex;p;p=p->next) if (p->address==address) {
        if (p->holder!=current) return 258;
        auto rc=ext_wait(address,0);
        if (rc==0 || rc==128) ++p->depth;
        return rc;
    }
    auto rc=ext_wait(address,0);
    if (rc==0 || rc==128) owned_mutex=new Held{address,current,1,owned_mutex};
    return rc;
}
unsigned wait_mutex(void* address,unsigned ms) {
    const auto deadline=ms==~0u ? Clock::time_point::max() : Clock::now()+std::chrono::milliseconds(ms);
    auto& q=lock_queue();
    for (;;) {
        LockWait w{address};
        {
            std::lock_guard lock(q.mutex);
            unsigned rc=try_mutex(address);
            if (rc!=258 || Clock::now()>=deadline) return rc;
            w.next=q.head;
            q.head=&w;
        }
        ++ext_count[NativeLock];
        park_io(w.ticket,true,std::min(deadline,Clock::now()+std::chrono::milliseconds(12)));
        {
            std::lock_guard lock(q.mutex);
            auto** link=&q.head;
            while (*link!=&w) link=&(*link)->next;
            *link=w.next;
        }
        if (stopping_io()) {io_error(995);return ~0u;}
    }
}
struct ForeignJob {
    Cleanup call;
    std::exception_ptr error;
    Ticket completion;
    ForeignJob* next=nullptr;
#ifdef RUTIS_FTLC_LEARN
    bool burst=false;
#endif
};
struct ForeignQueue {
    std::mutex mutex;
    ForeignJob *head=nullptr,*tail=nullptr;
    unsigned running=0;
#ifdef RUTIS_FTLC_LEARN
    // 0 closed, 1 accepting a single handoff, otherwise a live job pointer.
    std::atomic_uint64_t offer{0};
#endif
};
ForeignQueue& foreign_queue() {
    static auto* q=new ForeignQueue;
    return *q;
}
// The limit is shared by plugin generations. Never fall back to running
// the job on a scheduler worker when saturated.
#ifdef RUTIS_FTLC_LEARN
std::atomic_uint64_t handoffs{0},handoff_parks{0};
bool try_handoff(ForeignQueue& q,ForeignJob& job) {
    unsigned long open=1;
    if (!q.offer.compare_exchange_strong(open,reinterpret_cast<unsigned long>(&job))) return false;
    ++ext_count[Foreign];
    ++handoffs;
    // Wait briefly for a hot result. A slow call keeps the same stack and
    // transitions to an ordinary completion wait without a second execution.
    auto end=Clock::now()+2us;
    while (!job.completion.done.load()) {
        if (queued_jobs.load() || Clock::now()>=end) {
            ++handoff_parks;
            park_io(job.completion,false);
            break;
        }
    }
    if (job.error) std::rethrow_exception(job.error);
    return true;
}
#endif
void dispatch_foreign(Cleanup work,bool withdrawable=true,bool burst=false) {
    if (!managed_job()) {work();return;}
    auto& q=foreign_queue();
    ForeignJob job;
    job.call=std::move(work);
#ifdef RUTIS_FTLC_LEARN
    job.burst=burst && !withdrawable;
    if (job.burst && try_handoff(q,job)) return;
#endif
    bool queued=false;
    {
        std::lock_guard lock(q.mutex);
        if (q.running<2) {
            static auto entry=export_address(module_handle(nullptr),"rutis_foreign_entry");
            if (!entry || !ext_submit(entry,&job,nullptr)) {
                ++ext_count[Failed];
                throw std::runtime_error("foreign dispatch unavailable");
            }
            ++q.running;
        } else {
            if (q.tail) q.tail->next=&job;
            else q.head=&job;
            q.tail=&job;
            queued=true;
            ++ext_count[Queued];
        }
        ++ext_count[Foreign];
    }
    // Only a queued job can be withdrawn. After dequeue, the library may
    // own pointers into this stack until it returns, even after disposal.
    park_io(job.completion,queued && withdrawable);
    if (!job.completion.done.load()) {
        {
            std::lock_guard lock(q.mutex);
            ForeignJob* previous=nullptr;
            for (auto* p=q.head;p;p=p->next) {
                if (p==&job) {
                    if (previous) previous->next=job.next;
                    else q.head=job.next;
                    if (q.tail==&job) q.tail=previous;
                    throw std::runtime_error("plugin cancelled");
                }
                previous=p;
            }
        }
        park_io(job.completion,false);
    }
    if (job.error) std::rethrow_exception(job.error);
}
} // namespace
} // namespace rutis::detail
extern "C" __attribute__((export_name("rutis_foreign_entry"))) void rutis_foreign_entry(void*,void* data) {
    using namespace rutis::detail;
    auto& q=foreign_queue();
    auto* job=static_cast<ForeignJob*>(data);
    while (job) {
        try { job->call(); }
        catch (...) { job->error=std::current_exception(); }
        ForeignJob* next;
#ifdef RUTIS_FTLC_LEARN
        // Keep the callback within the existing two-slot budget. Only
        // advertise when no older queued task needs our slot.
        bool offer=false;
        if (job->burst) {
            std::lock_guard lock(q.mutex);
            unsigned long closed=0;
            offer=!q.head && q.offer.compare_exchange_strong(closed,1);
        }
        if (offer) {
            job->completion.done=true; // last access to this caller's stack
            fiber_io_wake();
            auto until=Clock::now()+24us;
            while (q.offer.load()==1 && Clock::now()<until) {}
            auto claimed=q.offer.exchange(0);
            if (claimed!=1) {
                job=reinterpret_cast<ForeignJob*>(claimed);
                continue;
            }
            // Timed out. Return our slot or drain an arrival from the FIFO.
            job=nullptr;
        }
#endif
        {
            std::lock_guard lock(q.mutex);
            next=q.head;
            if (next) {
                q.head=next->next;
                if (!q.head) q.tail=nullptr;
            } else --q.running;
        }
        if (job) {
            job->completion.done=true;
            fiber_io_wake();
        }
        job=next;
    }
}
namespace rutis {
void blocking(Cleanup work) { detail::dispatch_foreign(std::move(work)); }
}
#define ADAPTER extern "C" __attribute__((used))
ADAPTER int rutis_read_file(void* h,void* data,unsigned n,unsigned* got,void* overlap) {
    using namespace rutis::detail;
    if (overlap || !managed_job()) return io_read(h,data,n,got,overlap);
    return synchronous_file(false,h,data,n,got);
}
ADAPTER int rutis_write_file(void* h,void* data,unsigned n,unsigned* got,void* overlap) {
    using namespace rutis::detail;
    if (overlap || !managed_job()) return io_write(h,data,n,got,overlap);
    return synchronous_file(true,h,data,n,got);
}
ADAPTER unsigned rutis_handle_wait(void* h,unsigned ms) {
    using namespace rutis::detail;
    if (managed_job() && object_type(h,"Mutant",6)) return wait_mutex(h,ms);
    return __ftl_rutis_wait(h,ms);
}
ADAPTER int rutis_release_mutex(void* h) {
    using namespace rutis::detail;
    if (managed_job()) {
        for (Held** link=&owned_mutex;*link;link=&(*link)->next) {
            auto* p=*link;
            if (p->address!=h) continue;
            if (p->holder!=current) {io_error(288);return 0;}
            if (!--p->depth) {*link=p->next;delete p;}
            break;
        }
    }
    int rc=ext_release_mutex(h);
    if (rc) notify_release(h);
    return rc;
}
ADAPTER void rutis_lock_ex(void* lock) {
    if (!rutis::detail::managed_job()) {ext_ex(lock);return;}
    rutis::detail::acquire_lock(lock,0);
}
ADAPTER void rutis_lock_sh(void* lock) {
    if (!rutis::detail::managed_job()) {ext_sh(lock);return;}
    rutis::detail::acquire_lock(lock,1);
}
ADAPTER void rutis_release_ex(void* lock) {
    ext_rel_ex(lock);
    rutis::detail::notify_release(lock);
}
ADAPTER void rutis_release_sh(void* lock) {
    ext_rel_sh(lock);
    rutis::detail::notify_release(lock);
}
ADAPTER void rutis_enter_cs(void* lock) {
    if (!rutis::detail::managed_job()) {ext_cs(lock);return;}
    rutis::detail::acquire_lock(lock,2);
}
ADAPTER int rutis_try_cs(void* lock) {
    if (!rutis::detail::managed_job()) return ext_try_cs(lock);
    return rutis::detail::try_critical(lock);
}
ADAPTER void rutis_leave_cs(void* lock) {
    using namespace rutis::detail;
    if (managed_job()) {
        for (Held** link=&held;*link;link=&(*link)->next) {
            auto* p=*link;
            if (p->address!=lock) continue;
            if (!--p->depth) { *link=p->next; delete p; }
            break;
        }
    }
    ext_leave(lock);
    notify_release(lock);
}
ADAPTER int rutis_sql_exec(void* db,const char* sql,void* cb,void* data,void* error) {
    if (cb || !rutis::detail::managed_job()) return ext_exec(db,sql,cb,data,error);
    int result=1;
    try {rutis::blocking([&]{result=ext_exec(db,sql,nullptr,data,error);});}
    catch (...) {return 9;} // SQLITE_INTERRUPT
    return result;
}
ADAPTER int rutis_sql_step(void* statement) {
    if (!rutis::detail::managed_job()) return ext_step(statement);
    int result=1;
    try {rutis::blocking([&]{result=ext_step(statement);});}
    catch (...) {return 9;}
    return result;
}
#undef ADAPTER

#ifdef RUTIS_FTLC_ADAPTIVE
extern "C" __attribute__((import_module("*"))) uint64_t call_adapter(void*,const void*);
static std::atomic_uint64_t isolated_calls{0};
extern "C" uint64_t rutis_isolated_calls() {return isolated_calls.load();}
#ifdef RUTIS_FTLC_LEARN
#include "learn.inc"
#endif
// Keep the bridge reachable when the PE writer adds calls after optimization.
// A generic foreign operation cannot manufacture a result on cancellation.
extern "C" __attribute__((noinline,used,export_name("rutis_win64_bridge"))) uint64_t rutis_import_call(void* adapter,const void* args,unsigned site) {
    using namespace rutis::detail;
    if (!managed_job()) return call_adapter(adapter,args);
#ifdef RUTIS_FTLC_LEARN
    return learned_import(adapter,args,site);
#else
    auto input=io_get_error();
    unsigned output=0;
    uint64_t result=0;
    bool entered=false;
    try {
        dispatch_foreign([&]{
            entered=true;
            auto saved=io_get_error();
            io_error(input);
            result=call_adapter(adapter,args);
            output=io_get_error();
            io_error(saved);
        },false);
        ++isolated_calls;
    } catch (...) {
        if (entered) std::terminate(); // Never replay a partially executed foreign call.
        // A failed queue submission hasn't entered the DLL. Preserve the
        // native ABI and behavior on this exceptional resource failure.
        io_error(input);
        return call_adapter(adapter,args);
    }
    io_error(output);
    return result;
#endif
}
#endif
