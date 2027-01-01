// Windows x64. All buffers remain on the suspended fiber until completion.
// Use event-based overlapped I/O so sockets never change completion ports.
extern "C" void __ftl_rutis_pin();
extern "C" unsigned __ftl_rutis_wait(void*,unsigned);
// Keep both runtime bodies in FTLC's lazy library image. The IR pass
// introduces these references after source-level reachability analysis.
extern "C" __attribute__((used)) void rutis_pin_entry() { __ftl_rutis_pin(); }
extern "C" __attribute__((used)) unsigned rutis_wait_entry(void* h,unsigned ms) { return __ftl_rutis_wait(h,ms); }
extern "C" void __ftl_rutis_install(int(*)(int,void*,void*,int),int(*)(int,void*,void*,int,long));
#define IO_API(dll,api) extern "C" __attribute__((import_module(dll),import_name(#api)))
IO_API("kernel32.dll",GetCurrentThreadId) unsigned io_tid();
IO_API("ntdll.dll",NtQueryObject) int io_query(void*,unsigned,void*,unsigned,unsigned*);
IO_API("kernel32.dll",RegisterWaitForSingleObject) int io_watch(void**,void*,void*,void*,unsigned,unsigned);
IO_API("kernel32.dll",UnregisterWaitEx) int io_unwatch(void*,void*);
IO_API("kernel32.dll",CreateEventW) void* io_event(void*,int,int,void*);
IO_API("kernel32.dll",CloseHandle) int io_close(void*);
IO_API("kernel32.dll",CancelIoEx) int io_cancel(void*,void*);
IO_API("kernel32.dll",ReOpenFile) void* io_reopen(void*,unsigned,unsigned,unsigned);
IO_API("kernel32.dll",ReadFile) int io_read(void*,void*,unsigned,unsigned*,void*);
IO_API("kernel32.dll",WriteFile) int io_write(void*,void*,unsigned,unsigned*,void*);
IO_API("kernel32.dll",GetOverlappedResult) int io_file_result(void*,void*,unsigned*,int);
IO_API("kernel32.dll",GetLastError) unsigned io_get_error();
IO_API("kernel32.dll",SetLastError) void io_error(unsigned);
IO_API("ws2_32.dll",WSARecv) int io_recv(void*,void*,unsigned,unsigned*,unsigned*,void*,void*);
IO_API("ws2_32.dll",WSASend) int io_send(void*,void*,unsigned,unsigned*,unsigned,void*,void*);
IO_API("ws2_32.dll",WSAGetOverlappedResult) int io_result(void*,void*,unsigned*,int,unsigned*);
IO_API("ws2_32.dll",WSAGetLastError) int io_last_error();
IO_API("ws2_32.dll",WSASetLastError) void io_set_error(int);
IO_API("ws2_32.dll",getsockopt) int io_option(void*,int,int,char*,int*);
#undef IO_API
namespace rutis::detail {
namespace {
std::atomic_uint64_t io_epoch{1},io_sleepers{0};
struct Ticket {
    std::atomic_bool done{false};
    bool expired=false;
    void* registration=nullptr;
};
struct Overlap {
    uint64_t internal=0,high=0,offset=0;
    void* event=nullptr;
};
struct Buffer {unsigned length; void* data;};
static_assert(sizeof(Overlap)==32 && sizeof(Buffer)==16);
std::atomic_uint64_t waits{0},submissions{0},pending_io{0},cancelled_io{0};

bool object_type(void* handle,const char* name,int n) {
    // A thread-pool wait must never acquire a mutex on a plugin's behalf.
    struct ObjectType { unsigned short size,capacity; unsigned short* name; char extra[768]; };
    ObjectType info{};
    unsigned used=0;
    if (io_query(handle,2,&info,sizeof(info),&used)<0 || info.size!=2*n || !info.name) return false;
    for (int i=0;i<n;++i) if (info.name[i]!=name[i]) return false;
    return true;
}
bool subscribe(Ticket& t,void* handle,unsigned ms) {
    static auto entry=export_address(module_handle(nullptr),"rutis_io_ready");
    return entry && io_watch(&t.registration,handle,entry,&t,ms,8); // WT_EXECUTEONLYONCE
}
void park_io(Ticket& t,bool cancellable,Clock::time_point until=Clock::time_point::max()) {
    auto* f=current;
    ++io_sleepers;
    f->timeout=until;
    f->io=&t.done;
    f->interruptible=cancellable;
    if (!f->ready()) suspend();
    f->io=nullptr;
    f->interruptible=false;
    f->timeout=Clock::time_point::max();
    --io_sleepers;
}
int event_wait(void* handle,unsigned ms) {
    if (!object_type(handle,"Event",5)) return -2;
    Ticket t;
    if (!subscribe(t,handle,ms)) return -2;
    ++waits;
    park_io(t,true);
    // Only cancellation needs to drain a callback which has not published.
    bool abort=!t.done.load();
    io_unwatch(t.registration,abort ? reinterpret_cast<void*>(-1LL) : nullptr);
    if (!t.done.load()) { io_error(995); return -1; }
    return t.expired ? 258 : 0;
}
// A separate handle keeps the synchronous descriptor's shared file
// position intact. The sequential adapter owns its cached handle.
std::atomic_uint64_t disk_pending{0},disk_waits{0};
#ifdef RUTIS_FTLC_ADAPTIVE
std::atomic_uint64_t queued_jobs{0},quick_completions{0},event_reuses{0};
bool peer_ready() {
    // Amortize a switch over a short burst, but service arrivals well
    // before the normal CPU quantum. Never extend a smaller configured slice.
    auto now=Clock::now();
    return now>=current->deadline || (queued_jobs.load() &&
           now>=current->deadline-std::chrono::microseconds(RUTIS_QUANTUM_US)+32us);
}
#endif
int positioned(int write,void* original,void* data,int n,long offset,void* cached,void* event=nullptr) {
    if (!current || !current->managed) return -2;
    if (current->cancel && current->cancel->load()) {io_error(995);return -1;}
    auto h=cached ? cached : io_reopen(original,write ? 0x40000000u : 0x80000000u,7,0x40000000u);
    if (h==reinterpret_cast<void*>(-1LL)) return -2;
    Overlap o;
    o.offset=uint64_t(offset);
    o.event=event ? event : io_event(nullptr,1,0,nullptr);
    if (!o.event) {if (!cached) io_close(h); return -2;}
    unsigned bytes=0;
    ++submissions;
    int ok=write ? io_write(h,data,unsigned(n),&bytes,&o) : io_read(h,data,unsigned(n),&bytes,&o);
    unsigned error=ok ? 0 : io_get_error();
    if (error==997 && cached) {
        ++disk_pending;
#ifdef RUTIS_FTLC_ADAPTIVE
        // Check once after a useful scheduling turn, never spin on an idle lane.
        if (*static_cast<volatile uint64_t*>(&o.internal)==259 && queued_jobs.load()) {
            suspend();
            if (*static_cast<volatile uint64_t*>(&o.internal)!=259) ++quick_completions;
        }
#endif
        // Cached I/O frequently completes before a wait can be registered.
        if (io_file_result(h,&o,&bytes,0)) error=0;
        else {
            auto rc=io_get_error();
            if (rc!=996) error=rc; // ERROR_IO_INCOMPLETE
        }
    }
    if (error==997) {
        ++pending_io;
        Ticket t;
        bool subscribed=subscribe(t,o.event,~0u);
        if (subscribed && cached) ++disk_waits;
        if (subscribed) park_io(t,true);
        if (!subscribed || !t.done.load()) {
            ++cancelled_io;
            io_cancel(h,&o);
            if (subscribed) park_io(t,false);
        }
        if (subscribed) io_unwatch(t.registration,nullptr);
        error=io_file_result(h,&o,&bytes,!subscribed) ? 0 : io_get_error();
        --pending_io;
    }
    if (!event) io_close(o.event);
    if (!cached) io_close(h);
    if (error==38 && !write) return 0;
    if (error) {io_error(error);return -1;}
    return int(bytes);
}
int async_position(int write,void* original,void* data,int n,long offset) {
    return positioned(write,original,data,n,offset,nullptr);
}
int async_io(int op,void* handle,void* data,int n) {
    if (!current || !current->managed) return -2; // FTLC's original path
    if (op==2) return event_wait(handle,unsigned(n));
    if (current->cancel && current->cancel->load()) { io_set_error(995); return -1; }
    unsigned ms=0;
    int size=sizeof(ms);
    if (io_option(handle,0xffff,op ? 0x1005 : 0x1006,reinterpret_cast<char*>(&ms),&size)) return -2;
    Overlap o;
    o.event=io_event(nullptr,1,0,nullptr);
    if (!o.event) return -2;
    Buffer b{unsigned(n),data};
    unsigned bytes=0,flags=0;
    ++submissions;
    int rc=op ? io_send(handle,&b,1,&bytes,0,&o,nullptr) : io_recv(handle,&b,1,&bytes,&flags,&o,nullptr);
    int error=rc ? io_last_error() : 0;
    if (error==997) { // WSA_IO_PENDING
        ++pending_io;
        Ticket t;
        bool subscribed=subscribe(t,o.event,~0u);
        auto until=ms ? Clock::now()+std::chrono::milliseconds(ms) : Clock::time_point::max();
        if (subscribed) park_io(t,true,until);
        bool cancel=!subscribed || !t.done.load();
        if (cancel) {
            ++cancelled_io;
            io_cancel(handle,&o);
            // CancelIoEx only requests cancellation. The OVERLAPPED, event
            // and buffer must remain live through the final notification.
            if (subscribed) park_io(t,false);
        }
        if (subscribed) io_unwatch(t.registration,nullptr);
        error=io_result(handle,&o,&bytes,!subscribed,&flags) ? 0 : io_last_error();
        if (error==995 && ms && Clock::now()>=until) error=10060;
        --pending_io;
    }
    io_close(o.event);
    if (error) { io_set_error(error); return -1; }
    return int(bytes);
}
} // namespace
void fiber_io_wake() {
    ++io_epoch;
    if (!io_sleepers.load()) return;
    auto& b=bell();
    std::lock_guard lock(b.mutex);
    ++b.version;
    b.changed.notify_all();
}
} // namespace rutis::detail

extern "C" __attribute__((export_name("rutis_io_ready"))) void rutis_io_ready(void* ptr,unsigned expired) {
    auto* t=static_cast<rutis::detail::Ticket*>(ptr);
    // Win32 BOOLEAN occupies the low byte. The rest of the register is unspecified.
    t->expired=(expired & 255u)!=0;
    t->done=true; // last access to the ticket, including on immediate completion
    rutis::detail::fiber_io_wake();
}
extern "C" __attribute__((noinline)) unsigned rutis_debug_lane() { return io_tid(); }
extern "C" uint64_t rutis_io_submitted() { return rutis::detail::submissions.load(); }
extern "C" uint64_t rutis_io_waits() { return rutis::detail::waits.load(); }
extern "C" uint64_t rutis_io_pending() { return rutis::detail::pending_io.load(); }
extern "C" uint64_t rutis_io_cancelled() { return rutis::detail::cancelled_io.load(); }
